/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Reuse immutable runtime keys and prepared predicates in index rechecks.
 * Native index execution retains ownership of the original qualifications,
 * tuple visibility, and rescans. */
#include "postgres.h"

#include "access/skey.h"
#include "catalog/pg_am_d.h"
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
#include "utils/memutils.h"

#include "gp_core_api.h"
#include "pg_otel_probe_api.h"
#include "vexec.h"
#include "vexec_kernels.h"
#include "exec/exec.h"
#include "expr/kernel.h"
#include "motion/motion.h"
#include "plan/plan.h"

typedef struct PreparedRecheck
{
	MemoryContext context;
	Size		budget;
	VexecDeclared binding;
	FmgrInfo   *native;
	ScanKey		key;
	VexecPreparedPredicate test;
	void	   *state;
	bool		attempted;
	uint64		tests;
} PreparedRecheck;

typedef struct IndexReuseState
{
	CustomScanState css;
	uint64 reuses;
	PreparedRecheck *prepared;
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
	scan->custom_private = path->custom_private;
	scan->scan.plan.lefttree = child;
	scan->methods = vexec_index_reuse_methods();
	return &scan->scan.plan;
}

static const CustomPathMethods index_reuse_path = {
	.CustomName = "IndexRuntimeKeyReuse", .PlanCustomPath = index_reuse_plan
};

/* Match the exact point-in-polygon recheck to the runtime polygon key. */
static bool
prepared_recheck_binding(Node *expr, Expr *key, VexecDeclared *binding)
{
	FuncExpr *f;
	const VexecKernelPack *pack;

	if (!IsA(expr, FuncExpr))
		return false;
	f = (FuncExpr *) expr;
	if (list_length(f->args) != 2 ||
		!IsA(linitial(f->args), Var) || !equal(lsecond(f->args), key) ||
		!func_strict(f->funcid) || func_volatile(f->funcid) != PROVOLATILE_IMMUTABLE ||
		!vexec_declared_find(f->funcid, binding))
		return false;

	pack = binding->pack;
	return pack->minor >= 19 && VEXEC_KERNEL_PACK_HAS(pack, can_prepare_index_recheck) &&
		pack->can_prepare_index_recheck && pack->prepare_join &&
		pack->can_prepare_index_recheck(binding->decl, exprTypmod(linitial(f->args)),
									   exprTypmod((Node *) key));
}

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
	bool prepare;
	Cost saving;
	VexecDeclared binding;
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
	prepare = IsA(key, Var) && clause->lossy && index->indexinfo->relam == GIST_AM_OID &&
		index->path.rows >= 4 && !rel->baserestrictinfo &&
		list_length(index->path.param_info->ppi_clauses) == 1 &&
		linitial(index->path.param_info->ppi_clauses) == clause->rinfo &&
		root->parse->commandType == CMD_SELECT && !root->parse->rowMarks &&
		!root->parse->hasRowSecurity && !root->parse->hasModifyingCTE &&
		prepared_recheck_binding((Node *) clause->rinfo->clause, key, &binding);
	if (prepare)
	{
		const GpCoreApi *core = vexec_gp_core();

		prepare = !core || core->is_single_node();
	}
	if (prepare)
	{
		/* Charge for preparing each key and retain most of the per-row
		 * cost for exact evaluation and fallback. */
		cost_qual_eval_node(&cost, (Node *) clause->rinfo->clause, root);
		saving = cost.per_tuple * (index->path.rows - 1) * 0.25;
	}
	else
	{
		if (!IsA(key, FuncExpr) || ((FuncExpr *) key)->funcretset ||
			contain_mutable_functions((Node *) key) || contain_subplans((Node *) key))
			return NULL;
		/* Use the output estimate rather than all hits to cost reuse. */
		foreach(lc, index->path.param_info->ppi_clauses)
		{
			RestrictInfo *qual = lfirst_node(RestrictInfo, lc);

			if ((qual != clause->rinfo || clause->lossy) &&
				has_expression((Node *) qual->clause, key))
				found = true;
		}
		if (!found)
			return NULL;
		cost_qual_eval_node(&cost, (Node *) key, root);
		if (cost.per_tuple <= cpu_operator_cost)
			return NULL;
		saving = cost.per_tuple * index->path.rows;
	}
	path = makeNode(CustomPath);
	path->path = index->path;
	NodeSetTag(path, T_CustomPath);
	path->path.pathtype = T_CustomScan;
	path->path.total_cost = Max(index->path.startup_cost,
		index->path.total_cost - saving);
	path->custom_paths = list_make1(index);
	if (prepare)
		path->custom_private = list_make1(makeBoolean(true));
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

static Datum
prepared_recheck(PG_FUNCTION_ARGS)
{
	PreparedRecheck *s = fcinfo->flinfo->fn_extra;
	bool answer;
	LOCAL_FCINFO(native, 2);
	Datum result;

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
		PG_RETURN_NULL();

	if (!s->attempted)
	{
		MemoryContext old = MemoryContextSwitchTo(s->context);

		/* ExecIndexEvalRuntimeKeys already detoasted the same polygon.
		 * Preparation owns its copy and is cleared on every rescan. */
		s->test = s->binding.pack->prepare_join(s->binding.decl, 1,
											  s->key->sk_argument, s->budget, &s->state);
		MemoryContextSwitchTo(old);
		s->attempted = true;
		if (!s->test || MemoryContextMemAllocated(s->context, true) > s->budget)
		{
			MemoryContextReset(s->context);
			s->test = NULL;
		}
	}
	if (s->test && s->test(s->state, PG_GETARG_DATUM(0), &answer))
	{
		s->tests++;
		PG_RETURN_BOOL(answer);
	}

	InitFunctionCallInfoData(*native, s->native, 2, fcinfo->fncollation,
							 fcinfo->context, fcinfo->resultinfo);
	native->args[0] = fcinfo->args[0];
	native->args[1] = fcinfo->args[1];
	result = FunctionCallInvoke(native);
	fcinfo->isnull = native->isnull;
	return result;
}

static void
index_reuse_begin(CustomScanState *css, EState *estate, int flags)
{
	IndexReuseState *s = (IndexReuseState *) css;
	IndexScanState *index;
	int jit_flags = estate->es_jit_flags;
	ExprState *qual;
	bool prepare = ((CustomScan *) css->ss.ps.plan)->custom_private != NIL;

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
		bool reused_value = IsA(key, FuncExpr) && !contain_mutable_functions((Node *) key);

		if (!reused_value && !(prepare && IsA(key, Param) &&
							   ((Param *) key)->paramkind == PARAM_EXEC))
			continue;
		for (int i = 0; i < qual->steps_len; i++)
		{
			ExprEvalStep *step = &qual->steps[i];
			ExprEvalOp op = ExecEvalStepOp(qual, step);
			PGFunction replacement;
			void *state;
			FmgrInfo *finfo;
			VexecDeclared binding;

			if (op != EEOP_FUNCEXPR && op != EEOP_FUNCEXPR_STRICT &&
				op != EEOP_FUNCEXPR_STRICT_1 && op != EEOP_FUNCEXPR_STRICT_2 &&
				op != EEOP_FUNCEXPR_FUSAGE && op != EEOP_FUNCEXPR_STRICT_FUSAGE)
				continue;
			if (reused_value && equal(step->d.func.finfo->fn_expr, key))
			{
				ReusedKey *reuse = palloc(sizeof(*reuse));

				reuse->owner = s;
				reuse->key = runtime->scan_key;
				replacement = runtime_key_value;
				state = reuse;
			}
			else if (prepare && !s->prepared &&
					 prepared_recheck_binding(step->d.func.finfo->fn_expr, key, &binding))
			{
				PreparedRecheck *recheck = palloc0(sizeof(*recheck));

				recheck->context = AllocSetContextCreate(estate->es_query_cxt,
														 "prepared index recheck", ALLOCSET_SMALL_SIZES);
				recheck->budget = (Size) work_mem * 1024;
				recheck->binding = binding;
				recheck->key = runtime->scan_key;
				recheck->native = step->d.func.finfo;
				s->prepared = recheck;
				replacement = prepared_recheck;
				state = recheck;
			}
			else
				continue;
			finfo = palloc(sizeof(*finfo));
			*finfo = *step->d.func.finfo;
			finfo->fn_addr = replacement;
			finfo->fn_extra = state;
			step->d.func.finfo = finfo;
			step->d.func.fcinfo_data->flinfo = finfo;
			step->d.func.fn_addr = replacement;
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
	PreparedRecheck *s = ((IndexReuseState *) css)->prepared;

	if (s)
	{
		MemoryContextReset(s->context);
		s->test = NULL;
		s->attempted = false;
	}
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
	IndexReuseState *s = (IndexReuseState *) css;

	if (es->analyze)
	{
		ExplainPropertyInteger("Runtime Key Reuses", NULL, s->reuses, es);
		if (s->prepared)
			ExplainPropertyInteger("Prepared Rechecks", NULL, s->prepared->tests, es);
	}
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
