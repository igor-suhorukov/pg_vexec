/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Column-producing PostgreSQL SRFs. The same producer serves FunctionScan
 * (through its standard tuplestore) and a streaming parameterized CustomScan. */
#include "postgres.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/restrictinfo.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/tuplestore.h"

#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "exec/vector_udf.h"
#include "plan/plan.h"

static VexecBatch *
table_batch(TupleDesc desc, MemoryContext memory)
{
	VexecType **types = palloc_array(VexecType *, desc->natts);
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);
		types[i] = vexec_type_make(a->attisdropped ? INT4OID : a->atttypid, a->atttypmod, a->attcollation);
	}
	return vexec_batch_create(memory, desc->natts, types);
}

static int
produce(const VexecTableOps *ops, void *state, VexecBatch *b, int capacity)
{
	VexecLayoutConfig layout = vexec_layout_config();
	MemoryContext old;
	VexecVectorOutput *out;
	int count;

	CHECK_FOR_INTERRUPTS();
	vexec_batch_reset(b);
	old = MemoryContextSwitchTo(b->mcxt);
	out = palloc0_array(VexecVectorOutput, b->ncols);
	for (int i = 0; i < b->ncols; i++)
	{
		VexecShape shape;
		vexec_type_shape(b->types[i], &layout, &shape);
		vexec_vec_init(b, &b->cols[i], &shape, capacity);
		vexec_vector_output(b, &b->cols[i], &out[i]);
	}
	count = ops->next(state, out, b->ncols, capacity);
	if (count < 0 || count > capacity)
		elog(ERROR, "invalid vector table function row count %d", count);
	for (int i = 0; i < b->ncols; i++)
		b->cols[i].nvalues = count;
	b->nrows = count;
	MemoryContextSwitchTo(old);
	return count;
}

static Datum
materialize(FunctionCallInfo fcinfo, const VexecTableOps *ops)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;
	MemoryContext memory, old;
	VexecBatch *b;
	Datum *values;
	bool *nulls;
	void *state;

	InitMaterializedSRF(fcinfo, rs && IsA(rs, ReturnSetInfo) && rs->expectedDesc ?
						MAT_SRF_USE_EXPECTED_DESC : 0);
	memory = AllocSetContextCreate(CurrentMemoryContext, "vector table invocation", ALLOCSET_DEFAULT_SIZES);
	old = MemoryContextSwitchTo(memory);
	b = table_batch(rs->setDesc, memory);
	values = palloc_array(Datum, b->ncols);
	nulls = palloc_array(bool, b->ncols);
	state = ops->begin(fcinfo, rs->setDesc);
	while (produce(ops, state, b, vexec_batch_rows))
	{
		MemoryContextSwitchTo(b->mcxt);
		for (int row = 0; row < b->nrows; row++)
		{
			for (int c = 0; c < b->ncols; c++)
				values[c] = vexec_vec_datum(b, &b->cols[c], row, &nulls[c]);
			tuplestore_putvalues(rs->setResult, rs->setDesc, values, nulls);
		}
		MemoryContextSwitchTo(memory);
	}
	MemoryContextSwitchTo(old);
	MemoryContextDelete(memory);
	PG_RETURN_NULL();
}

void
vexec_table_install(void)
{
	*(VexecTableMaterialize *) find_rendezvous_variable("vexec/table_v1") = materialize;
}

typedef struct TableState
{
	VexecNode node;
	SetExprState *expr;
	const VexecTableOps *ops;
	void *producer;
	MemoryContext invocation;
	bool started, done;
	Tuplestorestate *fallback;
	TupleTableSlot *slot;
} TableState;

static bool
table_fetch(VexecNode *node)
{
	TableState *s = (TableState *) node;
	ExprContext *ec = node->css.ss.ps.ps_ExprContext;
	TupleDesc desc = node->input_slot->tts_tupleDescriptor;
	VexecBatch *b = node->in;

	if (s->done)
		return false;
	if (!s->started)
	{
		MemoryContext old = MemoryContextSwitchTo(s->invocation);

		s->started = true;
		if (!s->ops)
			s->fallback = ExecMakeTableFunctionResult(s->expr, ec, s->invocation, desc, false);
		else
		{
			FunctionCallInfo fcinfo = s->expr->fcinfo;
			ListCell *lc;
			FuncExpr *fn = (FuncExpr *) s->expr->expr;

			foreach(lc, s->expr->args)
			{
				int i = foreach_current_index(lc);
				NullableDatum *arg = &fcinfo->args[i];

				arg->value = ExecEvalExprSwitchContext(lfirst(lc), ec, &arg->isnull);
				if (!arg->isnull)
				{
					int16 len;
					bool byval;
					get_typlenbyval(exprType(list_nth(fn->args, i)), &len, &byval);
					arg->value = datumCopy(arg->value, byval, len);
				}
				else if (s->expr->func.fn_strict)
					s->done = true;
			}
			if (!s->done)
				s->producer = s->ops->begin(fcinfo, desc);
		}
		MemoryContextSwitchTo(old);
	}
	if (s->done)
		return false;
	if (!s->ops)
	{
		vexec_batch_reset(b);
		vexec_batch_begin_rows(b);
		while (s->fallback && b->nrows < b->room &&
			   tuplestore_gettupleslot(s->fallback, true, false, s->slot))
			vexec_batch_add_slot(b, s->slot, node->input_attnos);
		vexec_batch_apply_config(b, &node->layout);
	}
	else
		produce(s->ops, s->producer, b, vexec_batch_rows);
	s->done = !b->nrows;
	if (s->done)
		return false;
	return true;
}

static void
table_begin(CustomScanState *css, EState *estate, int flags)
{
	TableState *s = (TableState *) css;
	VexecNode *node = &s->node;
	CustomScan *scan = (CustomScan *) css->ss.ps.plan;
	FuncExpr *fn = linitial_node(FuncExpr, scan->custom_exprs);
	TupleDesc desc = css->ss.ss_ScanTupleSlot->tts_tupleDescriptor;

	vexec_node_begin(node, estate);
	node->fetch = table_fetch;
	node->label = "Vec Table Function";
	node->input_slot = css->ss.ss_ScanTupleSlot;
	node->input_varno = INDEX_VAR;
	node->ninput = desc->natts;
	node->input_attnos = palloc_array(AttrNumber, desc->natts);
	for (int i = 0; i < desc->natts; i++)
		node->input_attnos[i] = i + 1;
	node->in = table_batch(desc, node->mcxt);
	s->invocation = AllocSetContextCreate(node->mcxt, "vector table invocation", ALLOCSET_DEFAULT_SIZES);
	s->expr = ExecInitTableFunctionResult((Expr *) fn, css->ss.ps.ps_ExprContext, &css->ss.ps);
	s->ops = vexec_table_bind(fn->funcid);
	if (!s->ops)
		s->slot = ExecInitExtraTupleSlot(estate, desc, &TTSOpsMinimalTuple);
	vexec_node_compile(node, scan->scan.plan.qual, scan->scan.plan.targetlist);
}

static void
table_udf_rescan(CustomScanState *css)
{
	TableState *s = (TableState *) css;
	if (s->fallback)
		tuplestore_end(s->fallback);
	s->fallback = NULL;
	s->started = s->done = false;
	MemoryContextReset(s->invocation);
	vexec_node_rescan(&s->node);
}

static void
table_end(CustomScanState *css)
{
	TableState *s = (TableState *) css;
	if (s->fallback)
		tuplestore_end(s->fallback);
	MemoryContextDelete(s->invocation);
	vexec_node_end(&s->node);
}

static TupleTableSlot *
table_exec(CustomScanState *css)
{
	return vexec_node_exec(&((TableState *) css)->node);
}

static void
table_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	vexec_node_explain_properties(&((TableState *) css)->node, ancestors, es);
}

static void
table_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const TableState *s = (const TableState *) ps;

	vexec_node_report(ps, attrs, when);
	attrs->add_bool(attrs, "vexec.table_function.batch_producer", s->ops != NULL);
}

static const CustomExecMethods table_exec_methods = {
	.CustomName = "VecTableFunction", .BeginCustomScan = table_begin,
	.ExecCustomScan = table_exec, .EndCustomScan = table_end,
	.ReScanCustomScan = table_udf_rescan, .ExplainCustomScan = table_explain
};

void
vexec_table_report_install(void)
{
	pg_otel_probe_register_node_reporter(&table_exec_methods, table_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *
table_state(CustomScan *scan)
{
	TableState *s = palloc0(sizeof(*s));
	NodeSetTag(s, T_CustomScanState);
	s->node.css.methods = &table_exec_methods;
	s->node.kind = VEXEC_NODE_INGEST;
	return (Node *) s;
}

const CustomScanMethods *
vexec_table_methods(void)
{
	static const CustomScanMethods methods = {.CustomName = "VecTableFunction", .CreateCustomScanState = table_state};
	return &methods;
}

static Plan *
table_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *target, List *clauses, List *children)
{
	RangeTblEntry *rte = planner_rt_fetch(rel->relid, root);
	CustomScan *scan = makeNode(CustomScan);
	List *vars, *names;
	ListCell *lc;

	expandRTE(rte, rel->relid, 0, VAR_RETURNING_DEFAULT, -1, true, &names, &vars);
	foreach(lc, vars)
		scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
			makeTargetEntry(lfirst(lc), foreach_current_index(lc) + 1,
							strVal(list_nth(names, foreach_current_index(lc))), false));
	scan->scan.plan.targetlist = target;
	scan->scan.plan.qual = extract_actual_clauses(clauses, false);
	scan->custom_exprs = list_make1(copyObject(linitial_node(RangeTblFunction, rte->functions)->funcexpr));
	scan->flags = path->flags;
	scan->methods = vexec_table_methods();
	return &scan->scan.plan;
}

void
vexec_consider_table(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte, VexecPlanState *ps)
{
	static const CustomPathMethods methods = {.CustomName = "VecTableFunction", .PlanCustomPath = table_plan};
	CustomPath *path;
	FuncExpr *fn;
	VexecSteps steps = {0};

	if (!vexec_enable_scan || (ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE) ||
		rte->funcordinality || list_length(rte->functions) != 1 ||
		!IsA(linitial_node(RangeTblFunction, rte->functions)->funcexpr, FuncExpr))
		return;
	fn = (FuncExpr *) linitial_node(RangeTblFunction, rte->functions)->funcexpr;
	if (!fn->funcretset || contain_volatile_functions((Node *) fn->args) || !vexec_table_bind(fn->funcid))
		return;
	/* A dropped composite attribute has no Var in the scan target. Use
	 * FunctionScan's real descriptor for these old composite definitions. */
	{
		List *cols;
		expandRTE(rte, rel->relid, 0, VAR_RETURNING_DEFAULT, -1, false, NULL, &cols);
		if (list_length(cols) != linitial_node(RangeTblFunction, rte->functions)->funccolcount)
			return;
	}
	vexec_oracle_exprs(root, rel->baserestrictinfo, &steps);
	vexec_oracle_exprs(root, rel->reltarget->exprs, &steps);
	if (steps.refusal)
		return;
	path = makeNode(CustomPath);
	path->path.parent = rel;
	path->path.pathtype = T_CustomScan;
	path->path.pathtarget = rel->reltarget;
	path->path.param_info = get_baserel_parampathinfo(root, rel, rel->lateral_relids);
	path->path.rows = path->path.param_info ? path->path.param_info->ppi_rows : rel->rows;
	path->path.startup_cost = vexec_batch_setup_cost;
	path->path.total_cost = path->path.startup_cost + rel->rows * cpu_tuple_cost * vexec_cpu_tuple_factor;
	path->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	path->methods = &methods;
	if (ps->mode == VEXEC_MODE_FORCE)
		rel->pathlist = NIL;
	add_path(rel, &path->path);
	ps->npossible++;
}
