/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Opt-in, top-level LEFT JOIN LATERAL ... ORDER BY time DESC LIMIT 1.
 *
 * Keep the finished parameterized NestLoop intact. Its outer VecScan is
 * also our probe input. A second VecScan reads all quotes in heap order
 * under the statement snapshot. Group and order the quotes in memory.
 * If the array doesn't fit, the NestLoop can still start at the first
 * probe. No by-reference Datum escapes a quote batch. The optional symbol
 * and time directories narrow searches without assuming a probe order.
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/table.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_opclass_d.h"
#include "catalog/pg_type_d.h"
#include "common/hashfn.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "port/pg_bitutils.h"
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

/* A build bucket, also the probe directory for compact integer keys.
 * An absent key has an empty [first, end) range. */
typedef struct AsOfRange
{
	int			first;
	int			end;
	int			next;			/* previous upper bound, in [first, end] */
} AsOfRange;

/* A time bucket holds the exact [first, end) slice between two offsets.
 * Keep the two outer quotes out of the scale (e.g. +/-infinity). */
typedef struct AsOfTime
{
	int64		lo;
	int64		hi;
	int		   *offsets;
	int			shift;
} AsOfTime;

typedef struct AsOfOutput
{
	int			col;			/* probe column index, or -1 for the value */
	int			width;			/* zero unless directly readable this batch */
	const char *values;
} AsOfOutput;

typedef struct AsOfState
{
	CustomScanState css;
	int			keycol;
	int			timecol;
	AsOfOutput *output;
	bool		built;
	bool		fallback;
	AsOfQuote  *quotes;
	int			capacity;
	int			count;
	Size		peak_bytes;		/* ASOF arrays, including temporary buckets */
	const char *ordering;
	AsOfRange  *ranges;
	int32	   *hash_keys;		/* NULL for a direct symbol directory */
	AsOfTime   *times;
	Size		time_bytes;
	bool		tried_times;
	int64		time_probes;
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
	SeqScan    *build;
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

	/* The index proves uniqueness and remains available for fallback.
	 * For a complete build avoid fetching every heap row in index order.
	 * Use the same RTE, snapshot and three already checked Vars. */
	build = makeNode(SeqScan);
	key = linitial_node(Var, linitial_node(OpExpr, scan->indexqualorig)->args);
	build->scan.scanrelid = scan->scan.scanrelid;
	build->scan.plan.targetlist = list_make3(
		makeTargetEntry((Expr *) copyObject(key), 1, NULL, false),
		makeTargetEntry(copyObject(time->expr), 2, NULL, false),
		makeTargetEntry(copyObject(value->expr), 3, NULL, false));
	build->scan.plan.plan_node_id = glob->lastPlanNodeId++;
	build->scan.plan.plan_rows = rows;
	build->scan.plan.plan_width = scan->scan.plan.plan_width + sizeof(int32);

	join = makeNode(CustomScan);
	join->methods = vexec_asof_methods();
	join->scan.plan.plan_node_id = glob->lastPlanNodeId++;
	join->scan.plan.lefttree = plan;
	join->scan.plan.righttree = vexec_build_scan_from_seqscan(build);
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
	s->output = palloc0(sizeof(AsOfOutput) * list_length(loop->targetlist));
	foreach_node(TargetEntry, tle, loop->targetlist)
	{
		Var		   *var = (Var *) tle->expr;

		s->output[tle->resno - 1].col = var->varno == INNER_VAR ? -1 : var->varattno - 1;
	}
}

/* Keep signed PostgreSQL order, including infinities, without subtraction. */
static inline int
compare_quote(const AsOfQuote *a, const AsOfQuote *b)
{
	if (a->key != b->key)
		return a->key < b->key ? -1 : 1;
	return (a->ts > b->ts) - (a->ts < b->ts);
}

/* The template checks for presorted input before partitioning. */
#define ST_SORT sort_quotes
#define ST_ELEMENT_TYPE AsOfQuote
#define ST_COMPARE(a,b) compare_quote(a,b)
#define ST_SCOPE static
#define ST_DEFINE
#define ST_CHECK_FOR_INTERRUPTS
#include "lib/sort_template.h"

/* A zero shift gives an exact symbol offset. For sparse keys use the
 * high bits of the offset for a bounded number of ordered buckets. */
#define ASOF_SPARSE_BUCKETS 4096

static inline uint32
quote_bucket(int32 key, int32 lo, int shift)
{
	return (uint32) (((int64) key - lo) >> shift);
}

/* Partition stably so that time-ordered input stays ordered within each
 * symbol. Each bucket must still be checked: heap order is not guaranteed,
 * and a sparse bucket can contain more than one symbol. */
static void
partition_quotes(AsOfState *s, AsOfRange *buckets, int nbuckets, int shift)
{
	AsOfQuote  *src = s->quotes;
	Size		bytes = sizeof(AsOfQuote) * s->count;

	s->quotes = MemoryContextAlloc(s->css.ss.ps.state->es_query_cxt, bytes);
	s->capacity = s->count;
	s->peak_bytes += bytes;
	for (int i = 0; i < s->count; i++)
	{
		AsOfRange  *r = &buckets[quote_bucket(src[i].key, s->min_key, shift)];

		if ((i & 0xffff) == 0)
			CHECK_FOR_INTERRUPTS();
		s->quotes[r->next++] = src[i];
	}
	pfree(src);
	for (int i = 0; i < nbuckets; i++)
	{
		AsOfRange  *r = &buckets[i];

		if ((i & 0xffff) == 0)
			CHECK_FOR_INTERRUPTS();
		Assert(r->next == r->end);
		r->next = r->first;
		if (r->end - r->first > 1)
			sort_quotes(s->quotes + r->first, r->end - r->first);
	}
}

/* The reserved array always takes priority. If the histogram and a second
 * array don't fit, sort in place. The probe directory is independently
 * useful even when there isn't room for a second array. */
static void
order_quotes(AsOfState *s)
{
	int32		hi;
	int64		span;
	int			shift = 0;
	int			offset = 0;
	bool		ordered = true;
	bool		partition;
	Size		bytes;
	uint64		avail = (uint64) work_mem * 1024 - s->peak_bytes;
	AsOfRange  *buckets;

	s->ordering = "already ordered";
	if (!s->count)
		return;
	s->min_key = hi = s->quotes[0].key;
	for (int i = 1; i < s->count; i++)
	{
		int32		key = s->quotes[i].key;

		if ((i & 0xffff) == 0)
			CHECK_FOR_INTERRUPTS();
		if (ordered && compare_quote(&s->quotes[i - 1], &s->quotes[i]) > 0)
			ordered = false;
		s->min_key = Min(s->min_key, key);
		hi = Max(hi, key);
	}
	span = (int64) hi - s->min_key + 1;
	if (span > s->count)
	{
		if (ordered)
			return;
		while (span > Min(s->count, ASOF_SPARSE_BUCKETS))
		{
			span = (span + 1) / 2;
			shift++;
		}
	}

	bytes = sizeof(AsOfRange) * span;
	partition = !ordered && span > 1 && bytes + sizeof(AsOfQuote) * s->count <= avail;
	if (!ordered && !partition)
	{
		sort_quotes(s->quotes, s->count);
		s->ordering = "in-place sort";
	}
	if (bytes > avail || (shift && !partition))
		return;

	buckets = MemoryContextAllocZero(s->css.ss.ps.state->es_query_cxt, bytes);
	s->peak_bytes += bytes;
	/* Count into end, then convert the counts to exclusive offsets. */
	for (int i = 0; i < s->count; i++)
	{
		if ((i & 0xffff) == 0)
			CHECK_FOR_INTERRUPTS();
		buckets[quote_bucket(s->quotes[i].key, s->min_key, shift)].end++;
	}
	for (int i = 0; i < span; i++)
	{
		AsOfRange  *r = &buckets[i];

		if ((i & 0xffff) == 0)
			CHECK_FOR_INTERRUPTS();
		r->first = r->next = offset;
		offset += r->end;
		r->end = offset;
	}
	Assert(offset == s->count);
	if (partition)
	{
		partition_quotes(s, buckets, (int) span, shift);
		s->ordering = shift ? "radix buckets" : "symbol buckets";
	}
	if (shift)
		pfree(buckets);
	else
	{
		s->ranges = buckets;
		s->span = (uint32) span;
	}
}

static inline Size
range_bytes(const AsOfState *s)
{
	return s->span * (sizeof(AsOfRange) + (s->hash_keys ? sizeof(int32) : 0));
}

/* Scatter scratch space has been freed before either optional directory
 * is requested. Measure the maximum concurrently reserved array bytes. */
static void *
reserve_directory(AsOfState *s, uint64 bytes)
{
	uint64		total = sizeof(AsOfQuote) * s->capacity + range_bytes(s) + bytes;

	if (bytes > MaxAllocSize || total > (uint64) work_mem * 1024)
		return NULL;
	s->peak_bytes = Max(s->peak_bytes, total);
	return MemoryContextAllocZero(s->css.ss.ps.state->es_query_cxt, bytes);
}

/* Sparse keys can still have long runs of quotes. Map each distinct key
 * to one cursor. Limit both insertion and lookup work on colliding keys.
 * A failed build leaves the global upper-bound search available. */
#define ASOF_HASH_STEPS 32

static pg_noinline void
hash_ranges(AsOfState *s)
{
	AsOfRange  *ranges;
	int32	   *keys;
	uint32		distinct = 1;
	uint32		slots;

	if (!s->count || s->ranges)
		return;
	for (int i = 1; i < s->count; i++)
	{
		if ((i & 0xffff) == 0)
			CHECK_FOR_INTERRUPTS();
		distinct += s->quotes[i].key != s->quotes[i - 1].key;
	}
	/* At most 25% full. distinct is bounded by quote_limit(). */
	slots = pg_nextpower2_32(4 * distinct);
	ranges = reserve_directory(s, (uint64) slots * (sizeof(AsOfRange) + sizeof(int32)));
	if (!ranges)
		return;
	keys = (int32 *) (ranges + slots);
	for (int i = 0; i < s->count;)
	{
		int32		key = s->quotes[i].key;
		uint32		slot = murmurhash32(key) & (slots - 1);
		int			steps = 0;

		while (ranges[slot].end)
		{
			if (++steps == ASOF_HASH_STEPS)
			{
				pfree(ranges);
				return;
			}
			slot = (slot + 1) & (slots - 1);
		}
		keys[slot] = key;
		ranges[slot].first = ranges[slot].next = i;
		do
		{
			if ((i & 0xffff) == 0)
				CHECK_FOR_INTERRUPTS();
			i++;
		} while (i < s->count && s->quotes[i].key == key);
		ranges[slot].end = i;
	}
	s->hash_keys = keys;
	s->ranges = ranges;
	s->span = slots;
}

static inline uint32
symbol_slot(const AsOfState *s, int32 key)
{
	uint32		slot;

	/* Unsigned subtraction rejects keys below min_key without overflow. */
	if (!s->hash_keys)
		return (uint32) key - (uint32) s->min_key;
	slot = murmurhash32(key) & (s->span - 1);
	for (int i = 0; i < ASOF_HASH_STEPS; i++)
	{
		if (!s->ranges[slot].end)
			break;
		if (s->hash_keys[slot] == key)
			return slot;
		slot = (slot + 1) & (s->span - 1);
	}
	return s->span;
}

/* For frequent cursor misses, index the high bits of each symbol's time
 * deltas. A bucket may contain any number of quotes, including zero.
 * The terminal offset also bounds the last bucket. */
static pg_noinline void
build_times(AsOfState *s)
{
	uint64		bytes;
	int		   *next;

	s->tried_times = true;
	/* Avoid a large table of mostly empty descriptors for short runs.
	 * The hash table reserves at least four slots per distinct symbol. */
	if (s->count < (s->hash_keys ? 2 : 8) * s->span)
		return;
	bytes = sizeof(AsOfTime) * (uint64) s->span +
		sizeof(int) * (2 * (uint64) s->count + s->span);
	s->times = reserve_directory(s, bytes);
	if (!s->times)
		return;
	s->time_bytes = bytes;
	next = (int *) (s->times + s->span);
	for (uint32 i = 0; i < s->span; i++)
	{
		const AsOfRange *r = &s->ranges[i];
		AsOfTime   *t = &s->times[i];
		int			n = r->end - r->first;
		int			k = 0;
		uint64		delta;

		if ((i & 0xffff) == 0)
			CHECK_FOR_INTERRUPTS();
		if (n < 4)
			continue;
		t->lo = s->quotes[r->first + 1].ts;
		t->hi = s->quotes[r->end - 2].ts;
		t->offsets = next;
		/* Unique times guarantee a nonzero delta. Subtract unsigned to
		 * cover the full signed domain. Use at most 2*n buckets. */
		delta = (uint64) t->hi - (uint64) t->lo;
		t->shift = Max(0, pg_leftmost_one_pos64(delta) - pg_leftmost_one_pos32(n));
		for (int j = r->first + 1; j < r->end - 1; j++)
		{
			int			bin = ((uint64) s->quotes[j].ts - (uint64) t->lo) >> t->shift;

			if ((j & 0xffff) == 0)
				CHECK_FOR_INTERRUPTS();
			while (k <= bin)
			{
				if ((k & 0xffff) == 0)
					CHECK_FOR_INTERRUPTS();
				next[k++] = j;
			}
		}
		next[k++] = r->end - 1;
		next += k;
	}
	Assert((char *) next <= (char *) s->times + bytes);
}

/* Both Vars are NOT NULL. Leave non-flat encodings and epoch conversion
 * to the normal batch reader. */
static inline bool
direct_keys(const VexecVec *keys, const VexecVec *times)
{
	return keys->encoding == VEXEC_FLAT && times->encoding == VEXEC_FLAT &&
		keys->shape.layout == VEXEC_FIXED && times->shape.layout == VEXEC_FIXED &&
		keys->shape.stride == sizeof(int32) && times->shape.stride == sizeof(int64) &&
		!times->shape.arrow_values;
}

static inline bool
direct_value(const VexecVec *v)
{
	return v->encoding == VEXEC_FLAT && v->shape.layout == VEXEC_FIXED &&
		v->type->tclass == VEXEC_TC_FIXED && v->shape.stride == v->type->typlen;
}

static void
copy_quotes(AsOfQuote *dst, VexecBatch *b)
{
	const VexecVec *v = &b->cols[2];

	if (direct_keys(&b->cols[0], &b->cols[1]) && direct_value(v))
	{
		const int32 *keys = b->cols[0].values;
		const int64 *times = b->cols[1].values;

		for (int i = 0; i < b->nrows; i++)
		{
			const char *p = (const char *) v->values + (Size) i * v->shape.stride;

			dst[i].key = keys[i];
			dst[i].ts = times[i];
			dst[i].isnull = vexec_vec_isnull(v, i);
			dst[i].value = dst[i].isnull ? (Datum) 0 : fetch_att_noerr(p, true, v->type->typlen);
		}
	}
	else
	{
		for (int i = 0; i < b->nrows; i++)
		{
			bool		isnull;

			dst[i].key = DatumGetInt32(vexec_vec_datum(b, &b->cols[0], i, &isnull));
			dst[i].ts = DatumGetInt64(vexec_vec_datum(b, &b->cols[1], i, &isnull));
			dst[i].value = vexec_vec_datum(b, v, i, &dst[i].isnull);
		}
	}
}

/* Check work_mem again at execution, including on a cached plan. The
 * estimate is never a bound on the number of visible rows. */
static pg_noinline bool
load_quotes(AsOfState *s)
{
	PlanState  *build = innerPlanState(s);
	int			limit = quote_limit();
	VexecBatch *b;

	if (!vexec_node_batchable((VexecNode *) outerPlanState(outerPlanState(s))) ||
		!vexec_node_batchable((VexecNode *) build) || build->plan->plan_rows > limit)
		return false;
	s->capacity = Min(limit, Max(1024, (int) build->plan->plan_rows));
	s->peak_bytes = sizeof(AsOfQuote) * s->capacity;
	s->quotes = MemoryContextAlloc(s->css.ss.ps.state->es_query_cxt, s->peak_bytes);
	while ((b = vexec_next_batch(build)) != NULL)
	{
		int			needed = s->count + b->nrows;

		Assert(vexec_batch_selected(b) == b->nrows);
		if (needed > limit)
		{
			s->count = needed;	/* the whole batch was read */
			pfree(s->quotes);
			s->quotes = NULL;
			s->capacity = 0;
			return false;
		}
		if (needed > s->capacity)
		{
			s->capacity = Min(limit, Max(needed, 2 * s->capacity));
			s->peak_bytes = sizeof(AsOfQuote) * s->capacity;
			s->quotes = repalloc(s->quotes, s->peak_bytes);
		}
		copy_quotes(s->quotes + s->count, b);
		s->count = needed;
	}
	order_quotes(s);
	hash_ranges(s);
	return true;
}

/* Long, random searches benefit from interleaving independent probes.
 * Short runs stay cheap even when the cursor misses. See the ASOF benchmarks
 * in doc/benchmarks/2026-12-21-asof and 2026-12-21-asof-probe for the
 * crossover and cursor miss experiments. */
#define ASOF_LONG_RUN 512
#define ASOF_MIN_SAMPLE 64

/* Return the position after the last time <= ts, or first if none. */
static inline int
time_upper_bound(const AsOfQuote *quotes, int first, int end, int64 ts)
{
	for (int width = end - first; width > 0; width /= 2)
	{
		int			mid = first + (width + 1) / 2;

		first = quotes[mid - 1].ts <= ts ? mid : first;
	}
	return first;
}

static inline int
time_match(const AsOfState *s, int32 key, int64 ts)
{
	uint32		idx = symbol_slot(s, key);
	const AsOfRange *r;
	const AsOfTime *t;
	int			bin;
	int			first;
	int			end;

	if (idx >= s->span)
		return -1;
	r = &s->ranges[idx];
	t = &s->times[idx];
	if (!t->offsets)
	{
		int			pos = time_upper_bound(s->quotes, r->first, r->end, ts);

		return pos == r->first ? -1 : pos - 1;
	}
	if (ts < t->lo)
		return ts < s->quotes[r->first].ts ? -1 : r->first;
	if (ts >= t->hi)
		return r->end - 1 - (ts < s->quotes[r->end - 1].ts);

	bin = ((uint64) ts - (uint64) t->lo) >> t->shift;
	first = t->offsets[bin];
	end = t->offsets[bin + 1];
	/* first-1 exists and belongs to this symbol, even for an empty bin. */
	if (end - first <= 1)
		return end - 1 - (s->quotes[end - 1].ts > ts);
	return time_upper_bound(s->quotes, first, end, ts) - 1;
}

/* The cursor is a hint, even on rescan. Check both sides of its interval
 * before reusing it or advancing one step. Jumps in either direction cost
 * at most a binary search within the symbol, regardless of probe order. */
static inline int
range_match(AsOfState *s, int32 key, int64 ts, int *long_searches, int *misses)
{
	uint32		idx = symbol_slot(s, key);
	AsOfRange  *r;
	int			pos;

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

	(*misses)++;
	if (r->end - r->first >= ASOF_LONG_RUN)
		(*long_searches)++;
	pos = time_upper_bound(s->quotes, r->first, r->end, ts);
	r->next = pos;
	return pos == r->first ? -1 : pos - 1;
}

/* Advance independent upper-bound searches together. A predecessor from
 * the previous symbol means no match. Comparisons use the original signed
 * values, including timestamp infinities and INT64_MIN/MAX. */
#define ASOF_LANES 16

static pg_noinline void
probe_batch(AsOfState *s)
{
	VexecBatch *b = s->batch;
	const VexecVec *keys = &b->cols[s->keycol];
	const VexecVec *times = &b->cols[s->timecol];
	bool		use_ranges = s->ranges != NULL;
	int			long_searches = 0;
	int			misses = 0;
	bool		direct = direct_keys(keys, times);

	for (int base = 0; base < b->nrows; base += ASOF_LANES)
	{
		int			n = Min(ASOF_LANES, b->nrows - base);
		int32		decoded_keys[ASOF_LANES];
		int64		decoded_times[ASOF_LANES];
		const int32 *key = decoded_keys;
		const int64 *ts = decoded_times;
		int			pos[ASOF_LANES] = {0};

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
			s->range_probes += n;
			if (s->times)
			{
				for (int i = 0; i < n; i++)
					s->match[base + i] = time_match(s, key[i], ts[i]);
				s->time_probes += n;
				continue;
			}
			for (int i = 0; i < n; i++)
				s->match[base + i] = range_match(s, key[i], ts[i], &long_searches, &misses);
			/* Sample each batch until the directory is useful. Try to
			 * allocate it just once. Keep the low-memory path intact. */
			if (!s->tried_times && base + n == ASOF_MIN_SAMPLE && 4 * misses >= base + n)
				build_times(s);
			if (!s->times && base + n >= ASOF_MIN_SAMPLE && 2 * long_searches >= base + n)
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

		/* Encoding and validity may change at a batch boundary. */
		for (int i = 0; i < out->tts_tupleDescriptor->natts; i++)
		{
			AsOfOutput *o = &s->output[i];

			if (o->col >= 0)
			{
				const VexecVec *v = &s->batch->cols[o->col];

				o->values = v->values;
				o->width = !v->validity && direct_value(v) ? v->type->typlen : 0;
			}
		}
	}
	row = s->next++;
	match = s->match[row];
	for (int i = 0; i < out->tts_tupleDescriptor->natts; i++)
	{
		const AsOfOutput *o = &s->output[i];

		if (o->width)
		{
			const char *p = o->values + (Size) row * o->width;

			out->tts_values[i] = fetch_att_noerr(p, true, o->width);
			out->tts_isnull[i] = false;
		}
		else if (o->col >= 0)
			out->tts_values[i] = vexec_vec_datum(s->batch, &s->batch->cols[o->col], row,
												&out->tts_isnull[i]);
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

	if (s->times)
		pfree(s->times);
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
		if (s->ordering)
			ExplainPropertyText("ASOF Quote Order", s->ordering, es);
		ExplainPropertyInteger("ASOF Peak Build Bytes", NULL, s->peak_bytes, es);
		ExplainPropertyInteger("Quotes Read", NULL, s->count, es);
		ExplainPropertyInteger("Quote Array Bytes", NULL, sizeof(AsOfQuote) * s->capacity, es);
		ExplainPropertyInteger("ASOF Range Bytes", NULL, range_bytes(s), es);
		ExplainPropertyInteger("ASOF Time Bytes", NULL, s->time_bytes, es);
		ExplainPropertyInteger("ASOF Time Probes", NULL, s->time_probes, es);
		ExplainPropertyBool("ASOF Hashed Symbols", s->hash_keys != NULL, es);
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
	attrs->add_int(attrs, "vexec.asof.peak_build_bytes", s->peak_bytes);
	attrs->add_int(attrs, "vexec.asof.quotes_read", s->count);
	attrs->add_int(attrs, "vexec.asof.quote_array_bytes", sizeof(AsOfQuote) * (int64) s->capacity);
	attrs->add_int(attrs, "vexec.asof.range_bytes", range_bytes(s));
	attrs->add_int(attrs, "vexec.asof.time_bytes", s->time_bytes);
	attrs->add_int(attrs, "vexec.asof.time_probes", s->time_probes);
	attrs->add_bool(attrs, "vexec.asof.hashed_symbols", s->hash_keys != NULL);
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
