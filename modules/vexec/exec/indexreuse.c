/* SPDX-License-Identifier: Apache-2.0 */
/* An index runtime key is already evaluated before the scan's first qual.
 * Reuse that exact immutable expression in residual quals instead of calling
 * it again for every candidate. Native index execution owns timing, NULLs,
 * errors, toast and rescans; this node only borrows its current key value. */
#include "postgres.h"

#include "access/skey.h"
#include "catalog/pg_proc.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "executor/executor.h"
#include "executor/execExpr.h"
#include "jit/jit.h"
#include "nodes/extensible.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "utils/lsyscache.h"

#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "plan/plan.h"

typedef struct IndexReuseState
{
	CustomScanState css;
	uint64 reuses;
} IndexReuseState;

typedef struct ReusedKey
{
	IndexReuseState *owner;
	ScanKey key;
} ReusedKey;

static bool
has_expression(Node *node, void *expression)
{
	if (node == NULL)
		return false;
	if (equal(node, expression))
		return true;
	return expression_tree_walker(node, has_expression, expression);
}

static Plan *
index_reuse_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path,
				 List *target, List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	Plan *child = linitial(children);

	scan->scan.plan.targetlist = target;
	scan->custom_scan_tlist = copyObject(child->targetlist);
	scan->scan.plan.lefttree = child;
	scan->methods = vexec_index_reuse_methods();
	return &scan->scan.plan;
}

static const CustomPathMethods index_reuse_path = {
	.CustomName = "IndexRuntimeKeyReuse", .PlanCustomPath = index_reuse_plan
};

Path *
vexec_index_reuse_path(PlannerInfo *root, RelOptInfo *rel, IndexPath *index)
{
	IndexClause *clause;
	RestrictInfo *ri;
	OpExpr *op;
	Expr *key;
	CustomPath *path;
	QualCost cost;
	bool found = false;
	ListCell *lc;

	if (index->path.pathtype != T_IndexScan || index->path.parallel_aware ||
		!index->path.param_info || index->indexorderbys || list_length(index->indexclauses) != 1)
		return NULL;
	clause = linitial(index->indexclauses);
	if (list_length(clause->indexquals) != 1)
		return NULL;
	ri = linitial_node(RestrictInfo, clause->indexquals);
	if (!IsA(ri->clause, OpExpr))
		return NULL;
	op = (OpExpr *) ri->clause;
	if (list_length(op->args) != 2)
		return NULL;
	key = lsecond(op->args);
	if (!IsA(key, FuncExpr) || ((FuncExpr *) key)->funcretset ||
		contain_mutable_functions((Node *) key) || contain_subplans((Node *) key))
		return NULL;
	/* The index enforces its own operator; only another qual can reuse work.
	 * Count savings conservatively using output rows, not all index hits. */
	foreach(lc, index->path.param_info->ppi_clauses)
	{
		RestrictInfo *qual = lfirst_node(RestrictInfo, lc);

		if ((qual != clause->rinfo || clause->lossy) && has_expression((Node *) qual->clause, key))
			found = true;
	}
	if (!found)
		return NULL;
	cost_qual_eval_node(&cost, (Node *) key, root);
	if (cost.per_tuple <= cpu_operator_cost)
		return NULL;
	path = makeNode(CustomPath);
	path->path = index->path;
	NodeSetTag(path, T_CustomPath);
	path->path.pathtype = T_CustomScan;
	path->path.total_cost = Max(index->path.startup_cost,
		index->path.total_cost - cost.per_tuple * index->path.rows);
	path->custom_paths = list_make1(index);
	path->methods = &index_reuse_path;
	return &path->path;
}

static Datum
runtime_key_value(PG_FUNCTION_ARGS)
{
	ReusedKey *key = fcinfo->flinfo->fn_extra;

	key->owner->reuses++;
	fcinfo->isnull = (key->key->sk_flags & SK_ISNULL) != 0;
	return key->key->sk_argument;
}

static void
index_reuse_begin(CustomScanState *css, EState *estate, int flags)
{
	IndexReuseState *s = (IndexReuseState *) css;
	IndexScanState *index;
	int jit_flags = estate->es_jit_flags;
	ExprState *qual;

	/* The borrowed-value calls replace interpreted fmgr steps. Other nodes
	 * retain their JIT settings; no compiled expression is modified. */
	estate->es_jit_flags &= ~PGJIT_EXPR;
	outerPlanState(css) = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	estate->es_jit_flags = jit_flags;
	if (!IsA(outerPlanState(css), IndexScanState))
		return;
	index = (IndexScanState *) outerPlanState(css);
	qual = index->ss.ps.qual;
	if (!qual || !(qual->flags & EEO_FLAG_INTERPRETER_INITIALIZED))
		return;
	for (int k = 0; k < index->iss_NumRuntimeKeys; k++)
	{
		IndexRuntimeKeyInfo *runtime = &index->iss_RuntimeKeys[k];
		Expr *key = runtime->key_expr->expr;

		if (!IsA(key, FuncExpr) || contain_mutable_functions((Node *) key))
			continue;
		for (int i = 0; i < qual->steps_len; i++)
		{
			ExprEvalStep *step = &qual->steps[i];
			ExprEvalOp op = ExecEvalStepOp(qual, step);
			ReusedKey *reuse;
			FmgrInfo *finfo;

			if (op != EEOP_FUNCEXPR && op != EEOP_FUNCEXPR_STRICT &&
				op != EEOP_FUNCEXPR_STRICT_1 && op != EEOP_FUNCEXPR_STRICT_2 &&
				op != EEOP_FUNCEXPR_FUSAGE && op != EEOP_FUNCEXPR_STRICT_FUSAGE)
				continue;
			if (!equal(step->d.func.finfo->fn_expr, key))
				continue;
			reuse = palloc(sizeof(*reuse));
			reuse->owner = s;
			reuse->key = runtime->scan_key;
			finfo = palloc(sizeof(*finfo));
			*finfo = *step->d.func.finfo;
			finfo->fn_addr = runtime_key_value;
			finfo->fn_extra = reuse;
			step->d.func.finfo = finfo;
			step->d.func.fcinfo_data->flinfo = finfo;
			step->d.func.fn_addr = runtime_key_value;
		}
	}
}

static TupleTableSlot *
index_reuse_exec(CustomScanState *css)
{
	TupleTableSlot *slot = ExecProcNode(outerPlanState(css));

	if (TupIsNull(slot))
		return NULL;
	css->ss.ps.ps_ExprContext->ecxt_scantuple = slot;
	return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) : slot;
}

static void
index_reuse_rescan(CustomScanState *css)
{
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static void
index_reuse_end(CustomScanState *css)
{
	ExecEndNode(outerPlanState(css));
}

static void
index_reuse_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	if (es->analyze)
		ExplainPropertyInteger("Runtime Key Reuses", NULL, ((IndexReuseState *) css)->reuses, es);
}

static void
index_reuse_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const IndexReuseState *s = (const IndexReuseState *) ps;

	attrs->add_int(attrs, "vexec.index_runtime_key_reuses", s->reuses);
}

static const CustomExecMethods index_reuse_exec_methods = {
	.CustomName = "IndexRuntimeKeyReuse", .BeginCustomScan = index_reuse_begin,
	.ExecCustomScan = index_reuse_exec, .ReScanCustomScan = index_reuse_rescan,
	.EndCustomScan = index_reuse_end, .ExplainCustomScan = index_reuse_explain
};

void
vexec_index_reuse_report_install(void)
{
	pg_otel_probe_register_node_reporter(&index_reuse_exec_methods, index_reuse_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
}

static Node *
index_reuse_create(CustomScan *scan)
{
	IndexReuseState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &index_reuse_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_index_reuse_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "IndexRuntimeKeyReuse", .CreateCustomScanState = index_reuse_create
	};
	return &methods;
}
