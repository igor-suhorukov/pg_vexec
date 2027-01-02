/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Streaming integer generate_series: no FunctionScan tuplestore.  Arguments
 * are evaluated on first demand, including the native NULL/zero-step rules. */
#include "postgres.h"
#include "catalog/pg_type_d.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/restrictinfo.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"
#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "plan/plan.h"

typedef struct SeriesState
{
	VexecNode node;
	List *args;
	Oid type;
	int64 current, stop, step;
	bool started, done;
	SetExprState *native;
	Tuplestorestate *store;
	TupleTableSlot *native_slot;
	MemoryContext arguments;
	bool native_mode;
} SeriesState;

/*
 * Fill one fixed-width column directly. Count steps before adding the
 * inclusive endpoint: a full int8 range has 2^64 values. Unsigned distance
 * and stride also handle a step of INT64_MIN. Every value we store is
 * between current and stop, even when the unsigned induction wraps at zero.
 */
static void
series_fill(SeriesState *s, VexecBatch *b)
{
	uint64		start = (uint64) s->current;
	uint64		step = (uint64) s->step;
	uint64		steps;
	int			n = b->room;

	if (s->step > 0)
		steps = ((uint64) s->stop - start) / step;
	else
		steps = (start - (uint64) s->stop) / (0 - step);
	if (steps < (uint64) n)
	{
		n = (int) steps + 1;
		s->done = true;
	}
	else
		s->current = (int64) (start + n * step);

	if (s->type == INT4OID)
	{
		int32	   *out = b->cols[0].values;
		uint32		x = (uint32) start;

		for (int i = 0; i < n; i++, x += (uint32) step)
			out[i] = (int32) x;
	}
	else
	{
		int64	   *out = b->cols[0].values;
		uint64		x = start;

		for (int i = 0; i < n; i++, x += step)
			out[i] = (int64) x;
	}
	b->nrows = b->cols[0].nvalues = n;
}

static bool
series_fetch(VexecNode *node)
{
	SeriesState *s = (SeriesState *) node;
	VexecBatch *b = node->in;
	if (s->native_mode)
	{
		if (!s->store)
			s->store = ExecMakeTableFunctionResult(s->native, node->css.ss.ps.ps_ExprContext,
				s->arguments, node->input_slot->tts_tupleDescriptor, false);
		if (!s->store) return false;
		vexec_batch_reset(b); vexec_batch_begin_rows(b);
		while (b->nrows < b->room && tuplestore_gettupleslot(s->store, true, false, s->native_slot))
			vexec_batch_add_slot(b, s->native_slot, node->input_attnos);
		if (!b->nrows) return false;
		vexec_batch_apply_config(b, &node->layout);
		return true;
	}
	if (!s->started)
	{
		int i = 0;
		int64 values[3] = {0, 0, 1};
		ListCell *lc;
		s->started = true;
		foreach(lc, s->args)
		{
			bool null;
			Datum d = ExecEvalExprSwitchContext(lfirst(lc), node->css.ss.ps.ps_ExprContext, &null);
			if (null) s->done = true;
			values[i++] = null ? 0 : s->type == INT4OID ? DatumGetInt32(d) : DatumGetInt64(d);
		}
		if (!s->done && values[2] == 0)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("step size cannot equal zero")));
		s->current = values[0]; s->stop = values[1]; s->step = values[2];
		if (s->step > 0 ? s->current > s->stop : s->current < s->stop)
			s->done = true;
	}
	if (s->done) return false;
	vexec_batch_reset(b);
	vexec_batch_begin_rows(b);
	series_fill(s, b);
	vexec_batch_apply_config(b, &node->layout);
	return true;
}

static void
series_begin(CustomScanState *css, EState *estate, int flags)
{
	SeriesState *s = (SeriesState *) css;
	CustomScan *scan = (CustomScan *) css->ss.ps.plan;
	VexecNode *n = &s->node;
	VexecType *type;
	FuncExpr *native;
	(void) flags;
	vexec_node_begin(n, estate);
	n->fetch = series_fetch; n->label = "Vec Series";
	s->type = TupleDescAttr(css->ss.ss_ScanTupleSlot->tts_tupleDescriptor, 0)->atttypid;
	s->args = ExecInitExprList(scan->custom_exprs, &css->ss.ps);
	native = makeFuncExpr((Oid) intVal(linitial(scan->custom_private)), s->type,
		copyObject(scan->custom_exprs), InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL);
	native->funcretset = true;
	/* Core performs its normal EXECUTE permission and object-access checks.
	 * A hook installed after this plan was prepared gets native SRF calls. */
	s->native = ExecInitTableFunctionResult((Expr *) native, css->ss.ps.ps_ExprContext, &css->ss.ps);
	s->native_mode = needs_fmgr_hook != NULL;
	if (s->native_mode)
	{
		s->arguments = AllocSetContextCreate(n->mcxt, "series native arguments", ALLOCSET_DEFAULT_SIZES);
		s->native_slot = MakeSingleTupleTableSlot(css->ss.ss_ScanTupleSlot->tts_tupleDescriptor, &TTSOpsMinimalTuple);
	}
	type = vexec_type_make(s->type, -1, InvalidOid);
	n->input_varno = INDEX_VAR; n->ninput = 1;
	n->input_attnos = palloc(sizeof(AttrNumber)); n->input_attnos[0] = 1;
	n->input_slot = css->ss.ss_ScanTupleSlot;
	n->in = vexec_batch_create(n->mcxt, 1, &type);
	vexec_node_compile(n, scan->scan.plan.qual, scan->scan.plan.targetlist);
}
static TupleTableSlot *series_exec(CustomScanState *css) { return vexec_node_exec(&((SeriesState *) css)->node); }
static void series_end(CustomScanState *css)
{
	SeriesState *s = (SeriesState *) css;
	if (s->store) tuplestore_end(s->store);
	if (s->native_slot) ExecDropSingleTupleTableSlot(s->native_slot);
	vexec_node_end(&s->node);
}
static void series_rescan(CustomScanState *css)
{
	SeriesState *s = (SeriesState *) css;
	s->started = s->done = false;
	if (s->store) { tuplestore_end(s->store); s->store = NULL; }
	vexec_node_rescan(&s->node);
}
static void series_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	vexec_node_explain_properties(&((SeriesState *) css)->node, ancestors, es);
	ExplainPropertyText("Source", "streaming integer generate_series", es);
	if (((SeriesState *) css)->node.ctas_batches)
		ExplainPropertyInteger("CTAS Heap Batches", NULL, ((SeriesState *) css)->node.ctas_batches, es);
}
static const CustomExecMethods execution = {
	.CustomName = "VecSeries", .BeginCustomScan = series_begin, .ExecCustomScan = series_exec,
	.EndCustomScan = series_end, .ReScanCustomScan = series_rescan, .ExplainCustomScan = series_explain
};
static void
series_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const SeriesState *s = (const SeriesState *) ps;

	vexec_node_report(ps, attrs, when);
	attrs->add_bool(attrs, "vexec.series.native_fallback", s->native_mode);
	attrs->add_int(attrs, "vexec.series.ctas_heap_batches", s->node.ctas_batches);
}

void
vexec_series_report_install(void)
{
	pg_otel_probe_register_node_reporter(&execution, series_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *series_state(CustomScan *scan)
{
	SeriesState *s = palloc0(sizeof(*s));
	(void) scan;
	NodeSetTag(s, T_CustomScanState); s->node.css.methods = &execution;
	s->node.kind = VEXEC_NODE_INGEST;
	return (Node *) s;
}
const CustomScanMethods *vexec_series_methods(void)
{
	static const CustomScanMethods methods = {.CustomName = "VecSeries", .CreateCustomScanState = series_state};
	return &methods;
}
static Plan *series_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path,
						 List *target, List *clauses, List *children)
{
	RangeTblEntry *rte = planner_rt_fetch(rel->relid, root);
	FuncExpr *fn = (FuncExpr *) linitial_node(RangeTblFunction, rte->functions)->funcexpr;
	CustomScan *scan = makeNode(CustomScan);
	(void) path; (void) children;
	scan->scan.plan.targetlist = target;
	scan->flags = path->flags;
	scan->scan.plan.qual = extract_actual_clauses(clauses, false);
	scan->custom_exprs = copyObject(fn->args);
	scan->custom_private = list_make1(makeInteger(fn->funcid));
	scan->custom_scan_tlist = list_make1(makeTargetEntry((Expr *) makeVar(rel->relid, 1,
		fn->funcresulttype, -1, InvalidOid, 0), 1, NULL, false));
	scan->methods = vexec_series_methods();
	return &scan->scan.plan;
}
void vexec_consider_series(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte, VexecPlanState *ps)
{
	static const CustomPathMethods methods = {.CustomName = "VecSeries", .PlanCustomPath = series_plan};
	FuncExpr *fn;
	CustomPath *path;
	ListCell *lc;
	VexecSteps quals = {0}, target = {0};
	if (!vexec_enable_scan || needs_fmgr_hook ||
		(ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE) ||
		rte->rtekind != RTE_FUNCTION || rte->funcordinality ||
		list_length(rte->functions) != 1 || rel->lateral_relids ||
		!IsA(linitial_node(RangeTblFunction, rte->functions)->funcexpr, FuncExpr)) return;
	fn = (FuncExpr *) linitial_node(RangeTblFunction, rte->functions)->funcexpr;
	if (fn->funcid != F_GENERATE_SERIES_INT4_INT4 && fn->funcid != F_GENERATE_SERIES_INT4_INT4_INT4 &&
		fn->funcid != F_GENERATE_SERIES_INT8_INT8 && fn->funcid != F_GENERATE_SERIES_INT8_INT8_INT8) return;
	foreach(lc, fn->args)
		if (!IsA(lfirst(lc), Const) && !IsA(lfirst(lc), Param)) return;
	if (ps->mode == VEXEC_MODE_AUTO && rel->rows < vexec_min_rows) return;
	vexec_oracle_exprs(root, rel->baserestrictinfo, &quals);
	vexec_oracle_exprs(root, rel->reltarget->exprs, &target);
	if (quals.refusal || target.refusal) return;
	path = makeNode(CustomPath);
	path->path.pathtype = T_CustomScan; path->path.parent = rel;
	path->path.pathtarget = rel->reltarget; path->path.rows = rel->rows;
	path->path.startup_cost = vexec_batch_setup_cost;
	path->path.total_cost = path->path.startup_cost + rel->rows *
		(cpu_tuple_cost * vexec_cpu_tuple_factor + (quals.kernel_cost + target.kernel_cost) *
		 vexec_cpu_operator_factor + quals.fallback_cost + target.fallback_cost);
	path->flags = CUSTOMPATH_SUPPORT_PROJECTION; path->methods = &methods;
	if (ps->mode == VEXEC_MODE_FORCE) rel->pathlist = NIL;
	add_path(rel, &path->path);
	ps->npossible++;
}
