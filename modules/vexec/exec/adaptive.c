/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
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
#include "commands/explain_state.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/ruleutils.h"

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

#define LOOKUP_BATCH_BITS 9
#define LOOKUP_BATCH (1 << LOOKUP_BATCH_BITS)

typedef struct LookupBatch
{
	int32		keys[LOOKUP_BATCH];
	uint16		first[LOOKUP_BATCH];
	Datum		values[LOOKUP_BATCH][8];
	bool		nulls[LOOKUP_BATCH][8];
	bool		missing[LOOKUP_BATCH];
	int			n;
	int			pos;
	bool		done;
	bool		bypass;
} LookupBatch;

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
	LookupBatch *batch;
	uint64		reuses;
} AdaptiveState;

/* A full scan may evaluate the dimension filter on additional rows.
 * Admit only a bare column and a constant or an external integer parameter. */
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
		if (list_length(op->args) != 2)
			return false;
		v = linitial(op->args);
		if (IsA(v, RelabelType))
			v = (Node *) ((RelabelType *) v)->arg;
		if (!IsA(v, Var) || ((Var *) v)->varattno <= 0)
			return false;
		/* Generic plans bind PARAM_EXTERN anew in each EState. Never use
		 * a per-probe PARAM_EXEC filter to build a shared dimension. */
		if (IsA(lsecond(op->args), Param))
		{
			Param	   *param = lsecond_node(Param, op->args);

			if (param->paramkind != PARAM_EXTERN || param->paramtype != INT4OID)
				return false;
			arg = NULL;
		}
		else if (IsA(lsecond(op->args), Const))
			arg = lsecond_node(Const, op->args);
		else
			return false;
		if (arg && arg->constisnull)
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
					text	   *pat;

					if (!arg)
						return false;
					pat = DatumGetTextPP(arg->constvalue);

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
	Var		   *inner_key;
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

	/*
	 * Replacing the NestLoop removes the NestLoopParam that ruleutils
	 * needs to resolve the probe's PARAM_EXEC.  Show the equality at the
	 * join, where the outer Var still resolves through the outer plan.
	 */
	inner_key = makeVar(scan->scan.scanrelid, key, INT4OID, -1, InvalidOid, 0);
	c->custom_exprs = list_make1(make_opclause(op->opno, BOOLOID, false,
											   (Expr *) inner_key, (Expr *) param->paramval,
											   InvalidOid, InvalidOid));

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
		(core && !core->is_single_node()) || contain_volatile_functions((Node *) parse))
		return;
	/* Only the unparameterized driving spine. Never enter a rescan side. */
	while (*link && (IsA(*link, Agg) || IsA(*link, Result) || IsA(*link, Sort) ||
					 IsA(*link, NestLoop)))
	{
		*link = adapt_loop(*link, stmt);
		link = &(*link)->lefttree;
	}
}

/* The outer slot expires on the next pull. Buffer only int4 keys and
 * bound the storage for copied inner tuples independently of data skew. */
static bool
batch_eligible(AdaptiveState *s)
{
	TupleDesc	desc = ExecGetResultType(innerPlanState(s));

	if (s->ncols > lengthof(s->batch->values[0]))
		return false;
	for (int i = 0; i < s->ncols; i++)
	{
		int			att = s->columns[i];

		if (att > 0 ? att != s->outer_att : !TupleDescAttr(desc, -att - 1)->attbyval)
			return false;
	}
	return true;
}

static void
adaptive_begin(CustomScanState *css, EState *estate, int flags)
{
	AdaptiveState *s = (AdaptiveState *) css;
	CustomScan *c = (CustomScan *) css->ss.ps.plan;
	IndexScan  *probe = palloc_object(IndexScan);

	outerPlanState(css) = ExecInitNode(outerPlan(c), estate, flags);

	/*
	 * Let ExecInitIndexScan compile the original runtime key and recheck
	 * before hiding the unbound condition from EXPLAIN.  Only change the
	 * local copy of the plan node, since a generic plan can be reused.
	 */
	*probe = *castNode(IndexScan, innerPlan(c));
	innerPlanState(css) = ExecInitNode(&probe->scan.plan, estate, flags & ~EXEC_FLAG_REWIND);
	probe->indexqualorig = NIL;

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
	if (vexec_enable_batch_lookup && batch_eligible(s))
		s->batch = palloc0_object(LookupBatch);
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
probe_index(AdaptiveState *s, Datum value)
{
	PlanState  *ip = innerPlanState(s);
	ParamExecData *prm = &ip->state->es_param_exec_vals[s->param];

	prm->value = value;
	prm->isnull = false;
	ip->chgParam = bms_add_member(ip->chgParam, s->param);
	ExecReScan(ip);
	s->searches++;
	return ExecProcNode(ip);
}

/* Map each row to the first occurrence of its key. Preserve order and
 * count misses as well as matches. Do not cross the switch boundary. */
static void
fill_batch(AdaptiveState *s)
{
	LookupBatch *b = s->batch;
	uint16		slots[LOOKUP_BATCH * 2] = {0};
	int			limit = LOOKUP_BATCH;
	int			repeats = 0;

	if (!s->attempted)
		limit = Min(limit, s->threshold - (int) s->searches);
	b->pos = b->n = 0;
	while (b->n < limit)
	{
		TupleTableSlot *outer = ExecProcNode(outerPlanState(s));
		bool		isnull;
		int32		key;

		if (TupIsNull(outer))
		{
			b->done = true;
			break;
		}
		key = DatumGetInt32(slot_getattr(outer, s->outer_att, &isnull));
		if (!isnull)
			b->keys[b->n++] = key;
	}
	for (int i = 0; i < b->n; i++)
	{
		uint32		h = ((uint32) b->keys[i] * 2654435769U) >> (31 - LOOKUP_BATCH_BITS);

		while (slots[h] && b->keys[slots[h] - 1] != b->keys[i])
			h = (h + 1) & (lengthof(slots) - 1);
		if (slots[h])
			repeats++;
		else
			slots[h] = i + 1;
		b->first[i] = slots[h] - 1;
	}
	/* Stop buffering distinct streams after one sample. */
	b->bypass = repeats * 16 < b->n;
}

static TupleTableSlot *
adaptive_exec(CustomScanState *css)
{
	AdaptiveState *s = (AdaptiveState *) css;
	LookupBatch *b = s->batch;
	TupleTableSlot *result = css->ss.ps.ps_ResultTupleSlot;

	for (;;)
	{
		TupleTableSlot *outer = NULL;
		TupleTableSlot *inner;
		Datum		value;
		int			row = -1;

		CHECK_FOR_INTERRUPTS();
		if (b && b->pos == b->n && b->done)
			return NULL;
		if (b && b->pos == b->n && !b->bypass && !s->table &&
			(s->attempted || s->searches < s->threshold))
			fill_batch(s);
		if (b && b->pos < b->n)
		{
			int			first;

			row = b->pos++;
			first = b->first[row];

			value = Int32GetDatum(b->keys[row]);
			if (first != row)
			{
				s->reuses++;
				if (b->missing[first])
					continue;
				ExecClearTuple(result);
				memcpy(result->tts_values, b->values[first], s->ncols * sizeof(Datum));
				memcpy(result->tts_isnull, b->nulls[first], s->ncols * sizeof(bool));
				return ExecStoreVirtualTuple(result);
			}
			inner = probe_index(s, value);
			b->missing[row] = TupIsNull(inner);
		}
		else
		{
			bool		isnull;

			if (b && b->done)
				return NULL;
			outer = ExecProcNode(outerPlanState(css));
			if (TupIsNull(outer))
				return NULL;
			value = slot_getattr(outer, s->outer_att, &isnull);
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
				inner = probe_index(s, value);
		}
		if (TupIsNull(inner))
			continue;
		ExecClearTuple(result);
		for (int i = 0; i < s->ncols; i++)
		{
			int			att = s->columns[i];

			if (!outer && att > 0)
			{
				result->tts_values[i] = value;
				result->tts_isnull[i] = false;
			}
			else
				result->tts_values[i] = slot_getattr(att > 0 ? outer : inner, abs(att),
													 &result->tts_isnull[i]);
		}
		if (row >= 0)
		{
			memcpy(b->values[row], result->tts_values, s->ncols * sizeof(Datum));
			memcpy(b->nulls[row], result->tts_isnull, s->ncols * sizeof(bool));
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
	if (s->batch)
	{
		s->batch->pos = s->batch->n = 0;
		s->batch->done = s->batch->bypass = false;
	}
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
	CustomScan *c = (CustomScan *) css->ss.ps.plan;
	List	   *context = set_deparse_context_plan(es->deparse_cxt, &c->scan.plan, ancestors);

	ExplainPropertyText("Index Cond",
						deparse_expression(linitial(c->custom_exprs), context, true, false), es);
	ExplainPropertyInteger("Index Probe Threshold", NULL, s->threshold, es);
	if (es->analyze)
	{
		ExplainPropertyText("Strategy", s->table ? "Hash" : "Index", es);
		ExplainPropertyUInteger("Index Probes", NULL, s->searches, es);
		ExplainPropertyUInteger("Batch Reuses", NULL, s->reuses, es);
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
