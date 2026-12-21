/* SPDX-License-Identifier: Apache-2.0 */
/*
 * A serial, streaming alternative for a parameterized unique int4 lookup.
 * Each outer row is consumed once. Switch only BETWEEN probes, so no
 * prefix has to be replayed and a failed build can resume at the index.
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/table.h"
#include "access/tableam.h"
#include "varatt.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_opclass_d.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include "gp_core_api.h"
#include "vexec.h"
#include "exec/exec.h"
#include "motion/motion.h"
#include "plan/plan.h"

typedef struct Lookup
{
	int32		key;
	MinimalTuple tuple;
} Lookup;

typedef struct AdaptiveState
{
	CustomScanState css;
	int			param;
	int			outer_att;
	int			inner_att;
	int			threshold;
	int		   *columns;
	int			ncols;
	uint64		searches;
	uint64		hits;
	Size		budget;
	MemoryContext storage;
	HTAB	   *table;
	TupleTableSlot *match;
	bool		attempted;
} AdaptiveState;

/* A full scan may evaluate the dimension filter on additional rows.
 * Admit only a bare column and a constant under a total built-in test. */
static bool
safe_filters(Plan *p)
{
	foreach_node(TargetEntry, t, p->targetlist)
		if (!IsA(t->expr, Var) || ((Var *) t->expr)->varattno <= 0)
			return false;
	foreach_ptr(Node, n, p->qual)
	{
		OpExpr	   *op;
		Node	   *v;
		Const	   *arg;

		if (!IsA(n, OpExpr))
			return false;
		op = (OpExpr *) n;
		if (list_length(op->args) != 2 || !IsA(lsecond(op->args), Const))
			return false;
		v = linitial(op->args);
		if (IsA(v, RelabelType))
			v = (Node *) ((RelabelType *) v)->arg;
		arg = lsecond_node(Const, op->args);
		if (!IsA(v, Var) || ((Var *) v)->varattno <= 0 || arg->constisnull)
			return false;
		switch (get_opcode(op->opno))
		{
			case F_INT4EQ: case F_INT4GT: case F_INT4GE:
			case F_INT4LT: case F_INT4LE:
				break;
			case F_TEXTEQ:
				if (!get_collation_isdeterministic(op->inputcollid))
					return false;
				break;
			case F_TEXTLIKE:
				{
					text	   *pat = DatumGetTextPP(arg->constvalue);

					if (!get_collation_isdeterministic(op->inputcollid) ||
						memchr(VARDATA_ANY(pat), '\\', VARSIZE_ANY_EXHDR(pat)))
						return false;
					break;
				}
			default:
				return false;
		}
	}
	return true;
}

/* Match the selected path after setrefs. Retain its parameter, child
 * expressions, ordering, permission checks and index dependency. */
static Plan *
adapt_loop(Plan *p, PlannedStmt *stmt)
{
	NestLoop   *loop;
	NestLoopParam *param;
	IndexScan  *scan;
	OpExpr	   *op;
	Relation	idx;
	Relation	rel;
	int			key;
	int			threshold;
	CustomScan *c;
	Oid			oid;
	bool		safe;

	if (!IsA(p, NestLoop) || !IsA(innerPlan(p), IndexScan) || p->qual ||
		p->initPlan || p->extParam || !p->targetlist)
		return p;
	loop = (NestLoop *) p;
	if (loop->join.jointype != JOIN_INNER || loop->join.joinqual ||
		list_length(loop->nestParams) != 1)
		return p;
	param = linitial_node(NestLoopParam, loop->nestParams);
	if (!IsA(param->paramval, Var) || param->paramval->varno != OUTER_VAR ||
		param->paramval->varattno <= 0 || param->paramval->vartype != INT4OID)
		return p;
	scan = (IndexScan *) innerPlan(p);
	if (scan->indexorderby || innerPlan(p)->initPlan ||
		list_length(scan->indexqual) != 1 || !IsA(linitial(scan->indexqual), OpExpr) ||
		!safe_filters(innerPlan(p)))
		return p;
	op = linitial_node(OpExpr, scan->indexqual);
	if (get_opcode(op->opno) != F_INT4EQ || list_length(op->args) != 2 ||
		!IsA(linitial(op->args), Var) || linitial_node(Var, op->args)->varno != INDEX_VAR ||
		linitial_node(Var, op->args)->varattno != 1 || !IsA(lsecond(op->args), Param) ||
		lsecond_node(Param, op->args)->paramkind != PARAM_EXEC ||
		lsecond_node(Param, op->args)->paramid != param->paramno)
		return p;
	foreach_node(TargetEntry, t, p->targetlist)
	{
		Var		   *v = (Var *) t->expr;

		if (!IsA(v, Var) || (v->varno != OUTER_VAR && v->varno != INNER_VAR) ||
			v->varattno <= 0)
			return p;
	}
	oid = rt_fetch(scan->scan.scanrelid, stmt->rtable)->relid;
	if (get_rel_relam(oid) != HEAP_TABLE_AM_OID)
		return p;
	idx = index_open(scan->indexid, NoLock);
	key = idx->rd_index->indkey.values[0];
	safe = idx->rd_rel->relam == BTREE_AM_OID && idx->rd_index->indisunique &&
		idx->rd_index->indimmediate && idx->rd_index->indisvalid && key > 0 &&
		idx->rd_index->indnkeyatts == 1 &&
		get_index_column_opclass(scan->indexid, 1) == INT4_BTREE_OPS_OID &&
		RelationGetIndexPredicate(idx) == NIL;
	index_close(idx, NoLock);
	if (!safe)
		return p;
	rel = table_open(oid, NoLock);
	safe = !rel->rd_rel->relrowsecurity && rel->rd_rel->relkind == RELKIND_RELATION &&
		TupleDescAttr(RelationGetDescr(rel), key - 1)->atttypid == INT4OID;
	threshold = (int) Min(131072.0, Max(2048.0, rel->rd_rel->reltuples / 32.0));
	table_close(rel, NoLock);
	if (!safe)
		return p;
	c = makeNode(CustomScan);
	c->scan.plan = *p;
	NodeSetTag(c, T_CustomScan);
	c->methods = vexec_adaptive_methods();
	c->custom_private = list_make4_int(param->paramno, param->paramval->varattno,
									   key, threshold);
	c->custom_scan_tlist = p->targetlist;
	c->scan.plan.targetlist = NIL;
	foreach_node(TargetEntry, t, p->targetlist)
	{
		TargetEntry *out = copyObject(t);

		out->expr = (Expr *) makeVarFromTargetEntry(INDEX_VAR, t);
		c->scan.plan.targetlist = lappend(c->scan.plan.targetlist, out);
	}
	return &c->scan.plan;
}

void
vexec_adaptive_finish_plan(Query *parse, PlannedStmt *stmt)
{
	const GpCoreApi *core = vexec_gp_core();
	Plan	  **link = &stmt->planTree;

	if (parse->commandType != CMD_SELECT || !parse->hasAggs ||
		parse->hasRowSecurity || parse->rowMarks || parse->hasModifyingCTE ||
		parse->hasSubLinks || parse->cteList || parse->limitCount ||
		stmt->parallelModeNeeded || stmt->subplans || stmt->paramExecTypes == NIL ||
		(core && !core->is_single_node()))
		return;
	/* Only the unparameterized driving spine. Never enter a rescan side. */
	while (*link && (IsA(*link, Agg) || IsA(*link, Result) || IsA(*link, Sort) ||
					 IsA(*link, NestLoop)))
	{
		*link = adapt_loop(*link, stmt);
		link = &(*link)->lefttree;
	}
}

static void
adaptive_begin(CustomScanState *css, EState *estate, int flags)
{
	AdaptiveState *s = (AdaptiveState *) css;
	CustomScan *c = (CustomScan *) css->ss.ps.plan;

	outerPlanState(css) = ExecInitNode(outerPlan(c), estate, flags);
	innerPlanState(css) = ExecInitNode(innerPlan(c), estate, flags & ~EXEC_FLAG_REWIND);
	s->param = linitial_int(c->custom_private);
	s->outer_att = lsecond_int(c->custom_private);
	s->inner_att = lthird_int(c->custom_private);
	s->threshold = lfourth_int(c->custom_private);
	s->columns = palloc_array(int, list_length(c->custom_scan_tlist));
	foreach_node(TargetEntry, t, c->custom_scan_tlist)
	{
		Var		   *v = (Var *) t->expr;

		s->columns[s->ncols++] = v->varno == OUTER_VAR ? v->varattno : -v->varattno;
	}
	s->budget = (Size) Min(work_mem, vexec_adaptive_join_memory) * 1024;
	s->match = ExecInitExtraTupleSlot(estate, ExecGetResultType(innerPlanState(css)),
									  &TTSOpsMinimalTuple);
	s->storage = AllocSetContextCreate(estate->es_query_cxt, "Adaptive join", ALLOCSET_SMALL_SIZES);
}

static void
build_dimension(AdaptiveState *s)
{
	PlanState  *ip = innerPlanState(s);
	Relation	rel = ((IndexScanState *) ip)->ss.ss_currentRelation;
	ExprContext *e = ip->ps_ExprContext;
	MemoryContext old;
	TableScanDesc scan;
	TupleTableSlot *slot;
	HASHCTL		ctl = {0};

	s->attempted = true;
	if (s->budget < 65536 || (!ip->qual && rel->rd_rel->reltuples *
							   (ip->plan->plan_width + 64.0) > s->budget))
		return;
	old = MemoryContextSwitchTo(s->storage);
	ctl.keysize = sizeof(int32);
	ctl.entrysize = sizeof(Lookup);
	ctl.hcxt = s->storage;
	s->table = hash_create("Adaptive dimension", 1024, &ctl, HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	slot = table_slot_create(rel, NULL);
	scan = table_beginscan(rel, ip->state->es_snapshot, 0, NULL, 0);
	while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		bool		isnull;
		int32		key;
		Lookup	   *record;

		CHECK_FOR_INTERRUPTS();
		ResetExprContext(e);
		e->ecxt_scantuple = slot;
		if (!ExecQual(ip->qual, e))
			continue;
		key = DatumGetInt32(slot_getattr(slot, s->inner_att, &isnull));
		if (isnull)
			continue;
		record = hash_search(s->table, &key, HASH_ENTER, NULL);
		record->tuple = ExecCopySlotMinimalTuple(ip->ps_ProjInfo ? ExecProject(ip->ps_ProjInfo) : slot);
		if (MemoryContextMemAllocated(s->storage, true) > s->budget)
		{
			s->table = NULL;
			break;
		}
	}
	e->ecxt_scantuple = NULL;
	table_endscan(scan);
	ExecDropSingleTupleTableSlot(slot);
	MemoryContextSwitchTo(old);
	if (!s->table)
		MemoryContextReset(s->storage);
}

static TupleTableSlot *
adaptive_exec(CustomScanState *css)
{
	AdaptiveState *s = (AdaptiveState *) css;
	PlanState  *ip = innerPlanState(css);
	TupleTableSlot *result = css->ss.ps.ps_ResultTupleSlot;

	for (;;)
	{
		TupleTableSlot *outer = ExecProcNode(outerPlanState(css));
		bool		isnull;
		Datum		value;
		TupleTableSlot *inner;

		if (TupIsNull(outer))
			return NULL;
		value = slot_getattr(outer, s->outer_att, &isnull);

		CHECK_FOR_INTERRUPTS();
		if (isnull)
			continue;
		if (!s->attempted && s->searches >= s->threshold)
			build_dimension(s);
		if (s->table)
		{
			int32		key = DatumGetInt32(value);
			Lookup	   *record = hash_search(s->table, &key, HASH_FIND, NULL);

			if (!record)
				continue;
			s->hits++;
			inner = ExecStoreMinimalTuple(record->tuple, s->match, false);
		}
		else
		{
			ParamExecData *prm = &ip->state->es_param_exec_vals[s->param];

			prm->value = value;
			prm->isnull = false;
			ip->chgParam = bms_add_member(ip->chgParam, s->param);
			ExecReScan(ip);
			s->searches++;
			inner = ExecProcNode(ip);
			if (TupIsNull(inner))
				continue;
		}
		ExecClearTuple(result);
		for (int i = 0; i < s->ncols; i++)
		{
			int			att = s->columns[i];

			result->tts_values[i] = slot_getattr(att > 0 ? outer : inner, abs(att),
												 &result->tts_isnull[i]);
		}
		return ExecStoreVirtualTuple(result);
	}
}

static void
adaptive_rescan(CustomScanState *css)
{
	AdaptiveState *s = (AdaptiveState *) css;

	ExecClearTuple(s->match);
	MemoryContextReset(s->storage);
	s->attempted = false;
	s->table = NULL;
	s->searches = 0;
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static void
adaptive_end(CustomScanState *css)
{
	AdaptiveState *s = (AdaptiveState *) css;

	ExecEndNode(outerPlanState(css));
	ExecEndNode(innerPlanState(css));
	ExecClearTuple(s->match);
	MemoryContextDelete(s->storage);
}

static void
adaptive_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	AdaptiveState *s = (AdaptiveState *) css;

	ExplainPropertyInteger("Index Probe Threshold", NULL, s->threshold, es);
	if (es->analyze)
	{
		ExplainPropertyText("Strategy", s->table ? "Hash" : "Index", es);
		ExplainPropertyUInteger("Index Probes", NULL, s->searches, es);
		ExplainPropertyUInteger("Hash Matches", NULL, s->hits, es);
		ExplainPropertyBool("Build Abandoned", s->attempted && !s->table, es);
	}
}

static const CustomExecMethods adaptive_exec_methods = {
	.CustomName = "VecAdaptiveJoin", .BeginCustomScan = adaptive_begin,
	.ExecCustomScan = adaptive_exec, .ReScanCustomScan = adaptive_rescan,
	.EndCustomScan = adaptive_end, .ExplainCustomScan = adaptive_explain
};

static Node *
adaptive_create(CustomScan *scan)
{
	AdaptiveState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &adaptive_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_adaptive_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "VecAdaptiveJoin", .CreateCustomScanState = adaptive_create
	};

	return &methods;
}
