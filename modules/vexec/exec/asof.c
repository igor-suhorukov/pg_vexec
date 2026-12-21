/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Opt-in, top-level LEFT JOIN LATERAL ... ORDER BY time DESC LIMIT 1.
 *
 * Keep the finished parameterized NestLoop intact. Its outer VecScan is
 * also our probe input. A second, unparameterized scan of the same unique
 * btree supplies a sorted array of (key, time, value) under the statement
 * snapshot. If that array doesn't fit, the NestLoop can still start at
 * the first probe. No heap row or by-reference Datum escapes its slot.
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/table.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_opclass_d.h"
#include "catalog/pg_type_d.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "plan/plan.h"

typedef struct AsOfQuote
{
	int64		ts;
	Datum		value;
	int32		key;
	bool		isnull;
} AsOfQuote;

/* For compact integer keys the index scan gives one contiguous run per
 * symbol. An absent key has an empty [first, end) range. */
typedef struct AsOfRange
{
	int			first;
	int			end;
	int			next;			/* previous upper bound, in [first, end] */
} AsOfRange;

typedef struct AsOfState
{
	CustomScanState css;
	int			keycol;
	int			timecol;
	int		   *output;			/* outer column index, or -1 for the value */
	bool		built;
	bool		fallback;
	AsOfQuote  *quotes;
	int			capacity;
	int			count;
	AsOfRange  *ranges;
	int32		min_key;
	uint32		span;
	VexecBatch *batch;
	int			next;
	int			match[VEXEC_BATCH_ROWS];
	int64		batches;
	int64		range_probes;
} AsOfState;

static int
quote_limit(void)
{
	return Min((uint64) work_mem * 1024, MaxAllocSize) / sizeof(AsOfQuote);
}

/* Follow the PARAM_EXEC back to the physical output column of the probe. */
static AttrNumber
probe_column(NestLoop *loop, Expr *qual, Index relid, AttrNumber attno,
			 Oid type, Oid function)
{
	OpExpr	   *op;
	Var		   *var;
	Param	   *param;

	if (!IsA(qual, OpExpr))
		return 0;
	op = (OpExpr *) qual;
	if (op->opfuncid != function || list_length(op->args) != 2 ||
		!IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Param))
		return 0;
	var = linitial(op->args);
	param = lsecond(op->args);
	if (var->varno != relid || var->varattno != attno || var->vartype != type ||
		param->paramkind != PARAM_EXEC || param->paramtype != type)
		return 0;
	foreach_node(NestLoopParam, p, loop->nestParams)
	{
		if (p->paramno == param->paramid && IsA(p->paramval, Var) &&
			p->paramval->varno == OUTER_VAR && p->paramval->vartype == type)
			return p->paramval->varattno;
	}
	return 0;
}

static bool
nonnull_column(Relation rel, AttrNumber attno)
{
	TupleDesc	desc = RelationGetDescr(rel);

	return attno > 0 && attno <= desc->natts &&
		TupleDescCompactAttr(desc, attno - 1)->attnullability == ATTNULLABLE_VALID;
}

/* Check the actual index chosen by core, including direction, opclasses
 * and uniqueness. In particular, an implied partial-index predicate need
 * not appear in the finished plan's quals. */
static bool
check_inputs(PlannedStmt *stmt, NestLoop *loop, IndexScan *scan, Var *time,
			 AttrNumber *keycol, AttrNumber *timecol, double *rows)
{
	Scan	   *outer = (Scan *) outerPlan(loop);
	Index		rti = scan->scan.scanrelid;
	Relation	idx = index_open(scan->indexid, NoLock);
	Form_pg_index info = idx->rd_index;
	Relation	left = table_open(rt_fetch(outer->scanrelid, stmt->rtable)->relid, NoLock);
	Relation	right = table_open(rt_fetch(rti, stmt->rtable)->relid, NoLock);
	Oid			ops;
	Oid			le;
	bool		ok = false;

	switch (time->vartype)
	{
		case INT8OID:
			ops = INT8_BTREE_OPS_OID;
			le = F_INT8LE;
			break;
		case TIMESTAMPOID:
			ops = TIMESTAMP_BTREE_OPS_OID;
			le = F_TIMESTAMP_LE;
			break;
		case TIMESTAMPTZOID:
			ops = TIMESTAMPTZ_BTREE_OPS_OID;
			le = F_TIMESTAMPTZ_LE;
			break;
		default:
			goto done;
	}

	*rows = right->rd_rel->reltuples;
	if (left->rd_rel->relam != HEAP_TABLE_AM_OID || right->rd_rel->relam != HEAP_TABLE_AM_OID ||
		left->rd_rel->relkind != RELKIND_RELATION || right->rd_rel->relkind != RELKIND_RELATION ||
		left->rd_rel->relrowsecurity || right->rd_rel->relrowsecurity ||
		*rows < 0 || *rows > quote_limit() || *rows > outer->plan.plan_rows ||
		idx->rd_rel->relam != BTREE_AM_OID || !info->indisunique || !info->indimmediate ||
		!info->indisvalid || info->indnkeyatts != 2 || RelationGetIndexPredicate(idx) ||
		idx->rd_indoption[0] != 0 || idx->rd_indoption[1] != 0 ||
		get_index_column_opclass(scan->indexid, 1) != INT4_BTREE_OPS_OID ||
		get_index_column_opclass(scan->indexid, 2) != ops ||
		!nonnull_column(right, info->indkey.values[0]) ||
		!nonnull_column(right, info->indkey.values[1]) ||
		time->varattno != info->indkey.values[1])
		goto done;

	*keycol = probe_column(loop, linitial(scan->indexqualorig), rti,
						   info->indkey.values[0], INT4OID, F_INT4EQ);
	*timecol = probe_column(loop, lsecond(scan->indexqualorig), rti,
							info->indkey.values[1], time->vartype, le);
	if (*keycol > 0 && *timecol > 0)
	{
		TargetEntry *key = list_nth(outer->plan.targetlist, *keycol - 1);
		TargetEntry *ts = list_nth(outer->plan.targetlist, *timecol - 1);

		ok = nonnull_column(left, ((Var *) key->expr)->varattno) &&
			nonnull_column(left, ((Var *) ts->expr)->varattno);
	}

done:
	table_close(right, NoLock);
	table_close(left, NoLock);
	index_close(idx, NoLock);
	return ok;
}

/* Match after setrefs so all permissions, relation dependencies, original
 * join parameters and the fallback plan are exactly the ones core built. */
void
vexec_asof_finish_plan(PlannerGlobal *glob, Query *parse, PlannedStmt *stmt)
{
	Plan	   *plan = stmt->planTree;
	NestLoop   *loop;
	Limit	   *limit;
	IndexScan  *scan;
	IndexScan  *build;
	CustomScan *join;
	RangeTblEntry *rte;
	Query	   *sub;
	TargetEntry *value;
	TargetEntry *time;
	Var		   *key;
	AttrNumber	keycol;
	AttrNumber	timecol;
	double		rows = 0;

	if (!plan || stmt->commandType != CMD_SELECT || stmt->parallelModeNeeded ||
		stmt->subplans || stmt->rowMarks || parse->hasRowSecurity ||
		parse->cteList || parse->limitCount || parse->limitOffset || needs_fmgr_hook ||
		list_length(parse->rtable) != 3 ||
		!IsA(plan, NestLoop) || plan->qual || plan->initPlan ||
		!IsA(outerPlan(plan), CustomScan) || !IsA(innerPlan(plan), Limit))
		return;
	rte = lsecond_node(RangeTblEntry, parse->rtable);
	sub = rte->subquery;
	if (rte->rtekind != RTE_SUBQUERY || !rte->lateral || !sub || rte->security_barrier ||
		sub->hasRowSecurity || sub->rowMarks || list_length(sub->sortClause) != 1 ||
		!linitial_node(SortGroupClause, sub->sortClause)->reverse_sort)
		return;

	loop = (NestLoop *) plan;
	limit = (Limit *) innerPlan(plan);
	if (loop->join.jointype != JOIN_LEFT || loop->join.joinqual ||
		list_length(loop->nestParams) != 2 ||
		((CustomScan *) outerPlan(plan))->methods != vexec_scan_methods() ||
		outerPlan(plan)->qual || outerPlan(plan)->initPlan ||
		outerPlan(plan)->plan_rows < vexec_min_rows ||
		limit->limitOffset || limit->limitOption != LIMIT_OPTION_COUNT ||
		!limit->limitCount || !IsA(limit->limitCount, Const) ||
		((Const *) limit->limitCount)->consttype != INT8OID ||
		((Const *) limit->limitCount)->constisnull ||
		DatumGetInt64(((Const *) limit->limitCount)->constvalue) != 1 ||
		limit->plan.qual || limit->plan.initPlan || !IsA(outerPlan(limit), IndexScan))
		return;
	scan = (IndexScan *) outerPlan(limit);
	if (scan->indexorderdir != BackwardScanDirection || scan->indexorderby ||
		scan->scan.plan.qual || scan->scan.plan.initPlan ||
		list_length(scan->indexqual) != 2 || list_length(scan->indexqualorig) != 2 ||
		list_length(scan->scan.plan.targetlist) != 2)
		return;
	value = linitial_node(TargetEntry, scan->scan.plan.targetlist);
	time = lsecond_node(TargetEntry, scan->scan.plan.targetlist);
	if (value->resjunk || !time->resjunk || !time->ressortgroupref ||
		!IsA(value->expr, Var) || !IsA(time->expr, Var) ||
		((Var *) value->expr)->varno != scan->scan.scanrelid ||
		((Var *) value->expr)->varattno <= 0 || !get_typbyval(((Var *) value->expr)->vartype) ||
		((Var *) time->expr)->varno != scan->scan.scanrelid)
		return;
	foreach_node(TargetEntry, tle, outerPlan(plan)->targetlist)
	{
		Var		   *v = (Var *) tle->expr;

		if (!IsA(v, Var) || v->varno != ((Scan *) outerPlan(plan))->scanrelid ||
			v->varattno <= 0)
			return;
	}
	foreach_node(TargetEntry, tle, plan->targetlist)
	{
		Var		   *v = (Var *) tle->expr;

		if (!IsA(v, Var) || (v->varno != OUTER_VAR &&
							 !(v->varno == INNER_VAR && v->varattno == 1)))
			return;
	}
	if (!check_inputs(stmt, loop, scan, (Var *) time->expr, &keycol, &timecol, &rows))
		return;

	/* Request (key, time, value) so core can skip projection when that is
	 * also the physical layout. These are plain Vars in either case. */
	build = copyObject(scan);
	key = linitial_node(Var, linitial_node(OpExpr, scan->indexqualorig)->args);
	build->indexqual = build->indexqualorig = NIL;
	build->indexorderdir = ForwardScanDirection;
	build->scan.plan.extParam = build->scan.plan.allParam = NULL;
	build->scan.plan.targetlist = list_make3(
		makeTargetEntry((Expr *) copyObject(key), 1, NULL, false),
		makeTargetEntry(copyObject(time->expr), 2, NULL, false),
		makeTargetEntry(copyObject(value->expr), 3, NULL, false));
	build->scan.plan.plan_node_id = glob->lastPlanNodeId++;
	build->scan.plan.plan_rows = rows;
	build->scan.plan.plan_width += sizeof(int32);

	join = makeNode(CustomScan);
	join->methods = vexec_asof_methods();
	join->scan.plan.plan_node_id = glob->lastPlanNodeId++;
	join->scan.plan.lefttree = plan;
	join->scan.plan.righttree = (Plan *) build;
	join->custom_relids = bms_make_singleton(((Scan *) outerPlan(plan))->scanrelid);
	join->custom_relids = bms_add_member(join->custom_relids, scan->scan.scanrelid);
	join->scan.plan.plan_rows = plan->plan_rows;
	join->scan.plan.plan_width = plan->plan_width;
	/* This opt-in wrapper retains the cost of the indexed alternative. */
	join->scan.plan.startup_cost = plan->startup_cost;
	join->scan.plan.total_cost = plan->total_cost;
	join->custom_private = list_make2_int(keycol, timecol);
	foreach_node(TargetEntry, tle, plan->targetlist)
	{
		TargetEntry *out = copyObject(tle);
		Var		   *v = makeVarFromTargetEntry(OUTER_VAR, tle);

		join->custom_scan_tlist = lappend(join->custom_scan_tlist,
										 makeTargetEntry((Expr *) v, tle->resno, NULL, false));
		out->expr = (Expr *) makeVarFromTargetEntry(INDEX_VAR, tle);
		join->scan.plan.targetlist = lappend(join->scan.plan.targetlist, out);
	}
	stmt->planTree = &join->scan.plan;
}

static void
asof_begin(CustomScanState *css, EState *estate, int flags)
{
	AsOfState  *s = (AsOfState *) css;
	CustomScan *scan = (CustomScan *) css->ss.ps.plan;
	Plan	   *loop = outerPlan(scan);

	outerPlanState(css) = ExecInitNode(loop, estate, flags);
	innerPlanState(css) = ExecInitNode(innerPlan(scan), estate, flags);
	s->keycol = linitial_int(scan->custom_private) - 1;
	s->timecol = lsecond_int(scan->custom_private) - 1;
	s->output = palloc(sizeof(int) * list_length(loop->targetlist));
	foreach_node(TargetEntry, tle, loop->targetlist)
	{
		Var		   *var = (Var *) tle->expr;

		s->output[tle->resno - 1] = var->varno == INNER_VAR ? -1 : var->varattno - 1;
	}
}

/* Use only the budget left after reserving the quote array. Sparse keys or
 * too little room just mean searching the entire array as before. */
static void
build_ranges(AsOfState *s)
{
	int64		span;
	int64		budget = (int64) work_mem * 1024 - (int64) sizeof(AsOfQuote) * s->capacity;

	if (!s->count)
		return;
	s->min_key = s->quotes[0].key;
	span = (int64) s->quotes[s->count - 1].key - s->min_key + 1;
	if (span > s->count || span * (int64) sizeof(AsOfRange) > budget)
		return;

	s->span = (uint32) span;
	s->ranges = MemoryContextAllocZero(s->css.ss.ps.state->es_query_cxt,
									   sizeof(AsOfRange) * s->span);
	for (int i = 0; i < s->count;)
	{
		int32		key = s->quotes[i].key;
		AsOfRange  *r = &s->ranges[key - s->min_key];

		r->first = r->next = i;
		do
		{
			i++;
			if ((i & 0xffff) == 0)
				CHECK_FOR_INTERRUPTS();
		}
		while (i < s->count && s->quotes[i].key == key);
		r->end = i;
	}
}

/* Check work_mem again at execution, including on a cached plan. The
 * estimate is never a bound on the number of visible rows. */
static bool
load_quotes(AsOfState *s)
{
	PlanState  *build = innerPlanState(s);
	int			limit = quote_limit();
	TupleTableSlot *slot;

	if (!vexec_node_batchable((VexecNode *) outerPlanState(outerPlanState(s))) ||
		build->plan->plan_rows > limit)
		return false;
	s->capacity = Min(limit, Max(1024, (int) build->plan->plan_rows));
	s->quotes = MemoryContextAlloc(s->css.ss.ps.state->es_query_cxt,
								   sizeof(AsOfQuote) * s->capacity);
	for (;;)
	{
		AsOfQuote  *q;

		slot = ExecProcNode(build);
		if (TupIsNull(slot))
			break;
		if (s->count == limit)
		{
			pfree(s->quotes);
			s->quotes = NULL;
			s->capacity = 0;
			return false;
		}
		if (s->count == s->capacity)
		{
			s->capacity = Min(limit, 2 * s->capacity);
			s->quotes = repalloc(s->quotes, sizeof(AsOfQuote) * s->capacity);
		}
		q = &s->quotes[s->count++];
		slot_getallattrs(slot);
		q->key = DatumGetInt32(slot->tts_values[0]);
		q->ts = DatumGetInt64(slot->tts_values[1]);
		q->isnull = slot->tts_isnull[2];
		q->value = q->isnull ? (Datum) 0 : slot->tts_values[2];
	}
	build_ranges(s);
	return true;
}

/* Long, random searches benefit from interleaving independent probes.
 * Short runs stay cheap even when the cursor misses. See the ASOF benchmarks
 * in doc/benchmarks/2026-12-21-asof for the crossover experiments. */
#define ASOF_LONG_RUN 512
#define ASOF_MIN_SAMPLE 64

/* The cursor is a hint, even on rescan. Check both sides of its interval
 * before reusing it or advancing one step. Jumps in either direction cost
 * at most a binary search within the symbol, regardless of probe order. */
static inline int
range_match(AsOfState *s, int32 key, int64 ts, int *long_searches)
{
	uint32		idx = (uint32) key - (uint32) s->min_key;
	AsOfRange  *r;
	int			pos;

	/* Unsigned subtraction rejects keys below min_key without overflow. */
	if (idx >= s->span)
		return -1;
	r = &s->ranges[idx];
	pos = r->next;
	if (pos == r->first || s->quotes[pos - 1].ts <= ts)
	{
		if (pos == r->end || s->quotes[pos].ts > ts)
			return pos == r->first ? -1 : pos - 1;
		if (pos + 1 == r->end || s->quotes[pos + 1].ts > ts)
		{
			r->next = pos + 1;
			return pos;
		}
	}

	if (r->end - r->first >= ASOF_LONG_RUN)
		(*long_searches)++;
	pos = r->first;
	for (int width = r->end - r->first; width > 0; width /= 2)
	{
		int			mid = pos + (width + 1) / 2;

		pos = s->quotes[mid - 1].ts <= ts ? mid : pos;
	}
	r->next = pos;
	return pos == r->first ? -1 : pos - 1;
}

/* Advance independent upper-bound searches together. A predecessor from
 * the previous symbol means no match. Comparisons use the original signed
 * values, including timestamp infinities and INT64_MIN/MAX. */
#define ASOF_LANES 16

static void
probe_batch(AsOfState *s)
{
	VexecBatch *b = s->batch;
	const VexecVec *keys = &b->cols[s->keycol];
	const VexecVec *times = &b->cols[s->timecol];
	bool		use_ranges = s->ranges != NULL;
	int			long_searches = 0;
	bool		direct = keys->encoding == VEXEC_FLAT && times->encoding == VEXEC_FLAT &&
		keys->shape.layout == VEXEC_FIXED && times->shape.layout == VEXEC_FIXED &&
		keys->shape.stride == sizeof(int32) && times->shape.stride == sizeof(int64) &&
		!times->shape.arrow_values;

	for (int base = 0; base < b->nrows; base += ASOF_LANES)
	{
		int			n = Min(ASOF_LANES, b->nrows - base);
		int32		decoded_keys[ASOF_LANES];
		int64		decoded_times[ASOF_LANES];
		const int32 *key = decoded_keys;
		const int64 *ts = decoded_times;
		int			pos[ASOF_LANES] = {0};

		/* Both Vars are NOT NULL. Leave epoch conversion and non-flat
		 * encodings to the normal batch reader. */
		if (direct)
		{
			key = (const int32 *) keys->values + base;
			ts = (const int64 *) times->values + base;
		}
		else
		{
			for (int i = 0; i < n; i++)
			{
				bool		isnull;

				decoded_keys[i] = DatumGetInt32(vexec_vec_datum(b, keys, base + i, &isnull));
				decoded_times[i] = DatumGetInt64(vexec_vec_datum(b, times, base + i, &isnull));
			}
		}
		if (use_ranges)
		{
			for (int i = 0; i < n; i++)
				s->match[base + i] = range_match(s, key[i], ts[i], &long_searches);
			s->range_probes += n;
			/* If at least half needed long searches, interleave the rest
			 * of this batch. Reconsider locality at the next batch. */
			if (base + n >= ASOF_MIN_SAMPLE && 2 * long_searches >= base + n)
				use_ranges = false;
			continue;
		}
		/* pos + width <= count throughout, since step + width/2 = width.
		 * Evaluate both comparisons to avoid branching on random keys. */
		for (int width = s->count; width > 0; width /= 2)
		{
			int			step = (width + 1) / 2;

			for (int i = 0; i < n; i++)
			{
				int			mid = pos[i] + step;
				AsOfQuote  *q = &s->quotes[mid - 1];
				bool		take = (q->key < key[i]) | ((q->key == key[i]) & (q->ts <= ts[i]));

				pos[i] = take ? mid : pos[i];
			}
		}
		for (int i = 0; i < n; i++)
			s->match[base + i] = pos[i] && s->quotes[pos[i] - 1].key == key[i] ? pos[i] - 1 : -1;
	}
	s->batches++;
}

static TupleTableSlot *
asof_exec(CustomScanState *css)
{
	AsOfState  *s = (AsOfState *) css;
	TupleTableSlot *out = css->ss.ps.ps_ResultTupleSlot;
	int			row;
	int			match;

	if (!s->built)
	{
		s->fallback = !load_quotes(s);
		s->built = true;
	}
	if (s->fallback)
		return ExecProcNode(outerPlanState(css));

	ExecClearTuple(out);
	if (!s->batch || s->next == s->batch->nrows)
	{
		s->batch = vexec_next_batch(outerPlanState(outerPlanState(css)));
		if (!s->batch)
			return out;
		/* Only unfiltered heap scans projecting bare Vars are eligible. */
		Assert(vexec_batch_selected(s->batch) == s->batch->nrows);
		s->next = 0;
		probe_batch(s);
	}
	row = s->next++;
	match = s->match[row];
	for (int i = 0; i < out->tts_tupleDescriptor->natts; i++)
	{
		int			col = s->output[i];

		if (col >= 0)
		{
			const VexecVec *v = &s->batch->cols[col];

			if (v->encoding == VEXEC_FLAT && !v->validity &&
				v->shape.layout == VEXEC_FIXED && v->type->tclass == VEXEC_TC_FIXED)
			{
				const char *p = (const char *) v->values + (Size) row * v->shape.stride;

				out->tts_values[i] = fetch_att(p, true, v->type->typlen);
				out->tts_isnull[i] = false;
			}
			else
				out->tts_values[i] = vexec_vec_datum(s->batch, v, row, &out->tts_isnull[i]);
		}
		else
		{
			out->tts_isnull[i] = match < 0 || s->quotes[match].isnull;
			out->tts_values[i] = match < 0 ? (Datum) 0 : s->quotes[match].value;
		}
	}
	return ExecStoreVirtualTuple(out);
}

static void
asof_rescan(CustomScanState *css)
{
	AsOfState  *s = (AsOfState *) css;

	s->batch = NULL;
	/* No parameters, one snapshot. The completed quote array is reusable. */
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static void
asof_end(CustomScanState *css)
{
	AsOfState  *s = (AsOfState *) css;

	if (s->ranges)
		pfree(s->ranges);
	if (s->quotes)
		pfree(s->quotes);
	ExecEndNode(outerPlanState(css));
	ExecEndNode(innerPlanState(css));
}

static void
asof_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	AsOfState  *s = (AsOfState *) css;

	ExplainPropertyText("ASOF Search", s->fallback ? "indexed lateral fallback" :
						"batched upper bound", es);
	if (es->analyze)
	{
		ExplainPropertyInteger("Quotes Read", NULL, s->count, es);
		ExplainPropertyInteger("Quote Array Bytes", NULL, sizeof(AsOfQuote) * s->capacity, es);
		ExplainPropertyInteger("ASOF Range Bytes", NULL, sizeof(AsOfRange) * s->span, es);
		ExplainPropertyInteger("ASOF Range Probes", NULL, s->range_probes, es);
		ExplainPropertyInteger("Probe Batches", NULL, s->batches, es);
	}
}

static void
asof_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const AsOfState *s = (const AsOfState *) ps;

	if (!s->built)
		return;
	attrs->add_bool(attrs, "vexec.asof.index_fallback", s->fallback);
	attrs->add_int(attrs, "vexec.asof.quotes_read", s->count);
	attrs->add_int(attrs, "vexec.asof.quote_array_bytes", sizeof(AsOfQuote) * (int64) s->capacity);
	attrs->add_int(attrs, "vexec.asof.range_bytes", sizeof(AsOfRange) * (int64) s->span);
	attrs->add_int(attrs, "vexec.asof.range_probes", s->range_probes);
	attrs->add_int(attrs, "vexec.asof.probe_batches", s->batches);
}

static const CustomExecMethods asof_exec_methods = {
	.CustomName = "VecAsOfJoin",
	.BeginCustomScan = asof_begin,
	.ExecCustomScan = asof_exec,
	.ReScanCustomScan = asof_rescan,
	.EndCustomScan = asof_end,
	.ExplainCustomScan = asof_explain
};

void
vexec_asof_report_install(void)
{
	pg_otel_probe_register_node_reporter(&asof_exec_methods, asof_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *
asof_create(CustomScan *scan)
{
	AsOfState  *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &asof_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_asof_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "VecAsOfJoin", .CreateCustomScanState = asof_create
	};

	return &methods;
}
