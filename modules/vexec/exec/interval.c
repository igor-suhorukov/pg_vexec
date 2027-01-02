/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* A two-inequality join. Sort the probe once by its upper endpoint. Within
 * each bounded build block, visit starts in ascending order to activate bits
 * in descending end order. Both comparisons are strict, even at ties. */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_type_d.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/tlist.h"
#include "port/pg_bitutils.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/tuplesort.h"
#include "utils/typcache.h"

#include "vexec.h"
#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "plan/plan.h"

typedef struct IntervalRow
{
	int64		lo;
	int64		hi;
	MinimalTuple tuple;
} IntervalRow;

typedef struct StartEvent
{
	int64		value;
	int			index;
} StartEvent;

typedef struct IntervalState
{
	CustomScanState css;
	AttrNumber	keys[4];		/* probe lo, hi, then build lo, hi */
	Tuplesortstate *sort;
	TupleTableSlot *probe;
	TupleTableSlot *build;
	MemoryContext block;
	IntervalRow *rows;
	StartEvent *starts;
	uint64	   *bits;
	int			room;
	int			nrows;
	int			activated;
	int			limit;
	int			word;
	uint64		pending;
	bool		exhausted;
} IntervalState;

static Plan *
interval_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *target,
			  List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	Plan	   *left = linitial(children);
	Plan	   *right = lsecond(children);
	ListCell   *lc;

	foreach(lc, path->custom_private)
	{
		int			k = foreach_current_index(lc);
		TargetEntry *tle = tlist_member(lfirst(lc), k < 2 ? left->targetlist : right->targetlist);

		if (!tle)
			elog(ERROR, "interval join endpoint missing from input");
		scan->custom_private = lappend_int(scan->custom_private, tle->resno);
	}
	foreach(lc, children)
	{
		ListCell   *tc;
		Plan	   *child = lfirst(lc);

		foreach(tc, child->targetlist)
		{
			Expr	   *expr = lfirst_node(TargetEntry, tc)->expr;

			scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
				makeTargetEntry(copyObject(expr), list_length(scan->custom_scan_tlist) + 1, NULL, false));
		}
	}
	scan->scan.plan.targetlist = target;
	scan->scan.plan.lefttree = left;
	scan->scan.plan.righttree = right;
	scan->methods = vexec_interval_methods();
	scan->flags = path->flags;
	return &scan->scan.plan;
}

static const CustomPathMethods interval_path = {
	.CustomName = "IntervalJoin",
	.PlanCustomPath = interval_plan
};

void
vexec_consider_interval(PlannerInfo *root, RelOptInfo *join, RelOptInfo *outer,
						RelOptInfo *inner, JoinType type, JoinPathExtraData *extra, VexecPlanState *ps)
{
	Path	   *l = outer->cheapest_total_path;
	Path	   *r = inner->cheapest_total_path;
	Var		   *keys[4] = {NULL};
	CustomPath *path;
	ListCell   *lc;
	double		tiles;

	if ((ps->mode != VEXEC_MODE_FORCE && ps->mode != VEXEC_MODE_AUTO) ||
		type != JOIN_INNER || outer->reloptkind != RELOPT_BASEREL || inner->reloptkind != RELOPT_BASEREL ||
		join->lateral_relids || !l || !r || l->param_info || r->param_info ||
		list_length(extra->restrictlist) != 2 || root->parse->rowMarks)
		return;
	foreach(lc, extra->restrictlist)
	{
		RestrictInfo *ri = lfirst(lc);
		OpExpr	   *op = (OpExpr *) ri->clause;
		Var		   *a;
		Var		   *b;
		Oid			fn;
		bool		lt;

		if (ri->pseudoconstant || !IsA(op, OpExpr) || list_length(op->args) != 2 ||
			!IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Var))
			return;
		a = linitial(op->args);
		b = lsecond(op->args);
		fn = get_opcode(op->opno);
		lt = fn == F_TIMESTAMP_LT || fn == F_TIMESTAMPTZ_LT;
		if (!lt && fn != F_TIMESTAMP_GT && fn != F_TIMESTAMPTZ_GT)
			return;
		if (!lt)
		{
			Var		   *swap = a;

			a = b;
			b = swap;
		}
		if (a->varno == outer->relid && b->varno == inner->relid)
		{
			keys[0] = a;
			keys[3] = b;
		}
		else if (b->varno == outer->relid && a->varno == inner->relid)
		{
			keys[1] = b;
			keys[2] = a;
		}
	}
	if (!keys[0] || !keys[1] ||
		!list_member(l->pathtarget->exprs, keys[0]) || !list_member(l->pathtarget->exprs, keys[1]) ||
		!list_member(r->pathtarget->exprs, keys[2]) || !list_member(r->pathtarget->exprs, keys[3]))
		return;
	tiles = Max(1, ceil(r->rows / Min(4096.0, Max(1.0, work_mem * 512.0 / (64 + r->pathtarget->width)))));
	path = makeNode(CustomPath);
	path->path.pathtype = T_CustomScan;
	path->path.parent = join;
	path->path.pathtarget = join->reltarget;
	path->path.rows = join->rows;
	path->path.startup_cost = l->total_cost + r->total_cost +
		cpu_operator_cost * (l->rows * log2(Max(2, l->rows)) + r->rows * log2(Max(2, r->rows)));
	path->path.total_cost = path->path.startup_cost + cpu_tuple_cost * (tiles * l->rows + join->rows);
	path->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	path->methods = &interval_path;
	path->custom_paths = list_make2(l, r);
	path->custom_private = list_make4(keys[0], keys[1], keys[2], keys[3]);
	add_path(join, &path->path);
	ps->joins_built = true;
}

static int
by_end(const void *a, const void *b)
{
	int64		x = ((const IntervalRow *) a)->hi;
	int64		y = ((const IntervalRow *) b)->hi;

	return x > y ? -1 : x < y;
}

static int
by_start(const void *a, const void *b)
{
	int64		x = ((const StartEvent *) a)->value;
	int64		y = ((const StartEvent *) b)->value;

	return x < y ? -1 : x > y;
}

static void
interval_begin(CustomScanState *css, EState *estate, int flags)
{
	IntervalState *s = (IntervalState *) css;
	List	   *priv = ((CustomScan *) css->ss.ps.plan)->custom_private;

	outerPlanState(css) = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	innerPlanState(css) = ExecInitNode(innerPlan(css->ss.ps.plan), estate, flags);
	for (int i = 0; i < 4; i++)
		s->keys[i] = list_nth_int(priv, i);
	s->probe = ExecInitExtraTupleSlot(estate, ExecGetResultType(outerPlanState(css)), &TTSOpsMinimalTuple);
	s->build = ExecInitExtraTupleSlot(estate, ExecGetResultType(innerPlanState(css)), &TTSOpsMinimalTuple);
	s->block = AllocSetContextCreate(CurrentMemoryContext, "interval join block", ALLOCSET_SMALL_SIZES);
	s->room = Min(4096, Max(1, (int64) work_mem * 512 / (64 + innerPlan(css->ss.ps.plan)->plan_width)));
	s->rows = palloc(sizeof(IntervalRow) * s->room);
	s->starts = palloc(sizeof(StartEvent) * s->room);
	s->bits = palloc0(sizeof(uint64) * ((s->room + 63) / 64));
}

static bool
inner_block(IntervalState *s)
{
	int64		bytes = 0;

	ExecClearTuple(s->build);
	MemoryContextReset(s->block);
	s->nrows = 0;
	while (!s->exhausted && s->nrows < s->room && bytes < (int64) work_mem * 512)
	{
		TupleTableSlot *slot = ExecProcNode(innerPlanState(&s->css));
		IntervalRow *row = &s->rows[s->nrows];
		bool		anull;
		bool		bnull;
		MemoryContext old;

		CHECK_FOR_INTERRUPTS();
		if (TupIsNull(slot))
		{
			s->exhausted = true;
			break;
		}
		row->lo = DatumGetInt64(slot_getattr(slot, s->keys[2], &anull));
		row->hi = DatumGetInt64(slot_getattr(slot, s->keys[3], &bnull));
		if (anull || bnull)
			continue;
		old = MemoryContextSwitchTo(s->block);
		row->tuple = ExecCopySlotMinimalTuple(slot);
		MemoryContextSwitchTo(old);
		bytes += row->tuple->t_len;
		s->nrows++;
	}
	if (s->nrows == 0)
		return false;
	qsort(s->rows, s->nrows, sizeof(IntervalRow), by_end);
	for (int i = 0; i < s->nrows; i++)
	{
		s->starts[i].value = s->rows[i].lo;
		s->starts[i].index = i;
	}
	qsort(s->starts, s->nrows, sizeof(StartEvent), by_start);
	memset(s->bits, 0, sizeof(uint64) * ((s->nrows + 63) / 64));
	s->activated = 0;
	return true;
}

static void
sort_probe(IntervalState *s)
{
	AttrNumber	col = s->keys[1];
	TupleDesc	desc = s->probe->tts_tupleDescriptor;
	Oid			op = lookup_type_cache(TupleDescAttr(desc, col - 1)->atttypid, TYPECACHE_LT_OPR)->lt_opr;
	Oid			coll = InvalidOid;
	bool		nulls = false;
	TupleTableSlot *slot;

	s->sort = tuplesort_begin_heap(desc, 1, &col, &op, &coll, &nulls, Max(work_mem / 2, 64), NULL,
								   TUPLESORT_RANDOMACCESS);
	for (;;)
	{
		slot = ExecProcNode(outerPlanState(&s->css));
		if (TupIsNull(slot))
			break;
		CHECK_FOR_INTERRUPTS();
		if (!slot_attisnull(slot, s->keys[0]) && !slot_attisnull(slot, col))
			tuplesort_puttupleslot(s->sort, slot);
	}
	tuplesort_performsort(s->sort);
}

static TupleTableSlot *
interval_exec(CustomScanState *css)
{
	IntervalState *s = (IntervalState *) css;
	TupleTableSlot *scan = css->ss.ss_ScanTupleSlot;
	ExprContext *ec = css->ss.ps.ps_ExprContext;

	ResetExprContext(ec);
	for (;;)
	{
		int			lo = 0;
		int			hi = s->nrows;
		int64		end;
		int64		start;
		bool		isnull;

		CHECK_FOR_INTERRUPTS();
		if (s->pending)
		{
			int			i = (s->word - 1) * 64 + pg_rightmost_one_pos64(s->pending);
			int			n = s->probe->tts_tupleDescriptor->natts;

			s->pending &= s->pending - 1;
			ExecStoreMinimalTuple(s->rows[i].tuple, s->build, false);
			slot_getallattrs(s->build);
			slot_getallattrs(s->probe);
			ExecClearTuple(scan);
			for (int c = 0; c < scan->tts_tupleDescriptor->natts; c++)
			{
				TupleTableSlot *slot = c < n ? s->probe : s->build;
				int			k = c < n ? c : c - n;

				scan->tts_values[c] = slot->tts_values[k];
				scan->tts_isnull[c] = slot->tts_isnull[k];
			}
			ExecStoreVirtualTuple(scan);
			ec->ecxt_scantuple = scan;
			return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) :
				ExecCopySlot(css->ss.ps.ps_ResultTupleSlot, scan);
		}
		if (s->word < (s->limit + 63) / 64)
		{
			s->pending = s->bits[s->word++];
			if (s->word * 64 > s->limit)
				s->pending &= (UINT64CONST(1) << (s->limit % 64)) - 1;
			continue;
		}
		if (!s->sort || !tuplesort_gettupleslot(s->sort, true, false, s->probe, NULL))
		{
			if (!inner_block(s))
				return ExecClearTuple(css->ss.ps.ps_ResultTupleSlot);
			if (!s->sort)
				sort_probe(s);
			else
				tuplesort_rescan(s->sort);
			continue;
		}
		start = DatumGetInt64(slot_getattr(s->probe, s->keys[0], &isnull));
		end = DatumGetInt64(slot_getattr(s->probe, s->keys[1], &isnull));
		while (s->activated < s->nrows && s->starts[s->activated].value < end)
		{
			int			i = s->starts[s->activated++].index;

			s->bits[i / 64] |= UINT64CONST(1) << (i % 64);
		}
		while (lo < hi)
		{
			int			mid = lo + (hi - lo) / 2;

			if (s->rows[mid].hi > start)
				lo = mid + 1;
			else
				hi = mid;
		}
		s->word = 0;
		s->limit = lo;
	}
}

static void
interval_rescan(CustomScanState *css)
{
	IntervalState *s = (IntervalState *) css;

	if (s->sort)
		tuplesort_end(s->sort);
	s->sort = NULL;
	s->pending = 0;
	s->word = s->limit = 0;
	s->exhausted = false;
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
	if (!innerPlanState(css)->chgParam)
		ExecReScan(innerPlanState(css));
}

static void
interval_end(CustomScanState *css)
{
	IntervalState *s = (IntervalState *) css;

	if (s->sort)
		tuplesort_end(s->sort);
	ExecClearTuple(s->build);
	MemoryContextDelete(s->block);
	ExecEndNode(outerPlanState(css));
	ExecEndNode(innerPlanState(css));
}

static const CustomExecMethods exec_methods = {
	.CustomName = "IntervalJoin",
	.BeginCustomScan = interval_begin,
	.ExecCustomScan = interval_exec,
	.ReScanCustomScan = interval_rescan,
	.EndCustomScan = interval_end
};

static void
interval_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const IntervalState *s = (const IntervalState *) ps;

	attrs->add_int(attrs, "vexec.interval.build_block_capacity", s->room);
}

void
vexec_interval_report_install(void)
{
	pg_otel_probe_register_node_reporter(&exec_methods, interval_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *
interval_create(CustomScan *scan)
{
	IntervalState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_interval_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "IntervalJoin", .CreateCustomScanState = interval_create
	};

	return &methods;
}
