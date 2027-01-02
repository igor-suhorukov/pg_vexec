/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Adapt the FDW's chosen scan after remote path selection. Keep the
 * wrapper's remote expressions, restrictions and cursor intact. */
#include "postgres.h"

#include <math.h>

#include "foreign/foreign.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "utils/lsyscache.h"

#include "vexec.h"
#include "vexec_custom.h"
#include "exec/fdw_adapter.h"
#include "exec/exec.h"
#include "plan/plan.h"

static bool
has_reader(Oid relid)
{
	FdwRoutine *fdw = GetFdwRoutineByRelId(relid);

	return vexec_fdw_lookup_v2(fdw) || vexec_fdw_lookup(fdw) || vexec_fdw_adapter(fdw);
}

/* A wrapper must allow the local target list to be reduced to its input
 * attributes. Unknown wrappers keep their original projections and quals. */
static bool
can_project(Oid relid)
{
	ForeignServer *server = GetForeignServer(GetForeignTable(relid)->serverid);
	const char *name = GetForeignDataWrapper(server->fdwid)->fdwname;

	return strcmp(name, "file_fdw") == 0 || strcmp(name, "postgres_fdw") == 0 ||
		has_reader(relid);
}

static bool
base_scan(ForeignScan *scan, RangeTblEntry *rte)
{
	Plan	   *child = &scan->scan.plan;

	return vexec_enable_scan && !child->async_capable &&
		!outerPlan(child) && !innerPlan(child) && scan->operation == CMD_SELECT &&
		!scan->fdw_scan_tlist && !scan->fsSystemCol &&
		rte->rtekind == RTE_RELATION && rte->relkind == RELKIND_FOREIGN_TABLE &&
		!rte->securityQuals && !rte->lateral &&
		(!child->parallel_aware || vexec_fdw_lookup_v2(GetFdwRoutineByRelId(rte->relid)));
}

/* Collect base attributes before setrefs turns the parent projection
 * into INDEX_VARs. A sort key may be an expression or a junk target. */
static bool
collect_columns(List *exprs, Index rti, List **input)
{
	List	   *vars = pull_var_clause((Node *) exprs, PVC_INCLUDE_PLACEHOLDERS);

	foreach_ptr(Node, item, vars)
	{
		Var		   *v = (Var *) item;

		if (!IsA(item, Var) || v->varno != rti || v->varattno <= 0 || v->varlevelsup)
			return false;
		if (!tlist_member((Expr *) v, *input))
			*input = lappend(*input, makeTargetEntry((Expr *) copyObject(v),
													 list_length(*input) + 1, NULL, false));
	}
	return true;
}

static bool
batch_read_allowed(PlannerInfo *root)
{
	return root->parse->commandType == CMD_SELECT && !root->rowMarks &&
		!root->parse->hasRowSecurity && !root->parse->hasModifyingCTE;
}

bool
vexec_custom_batch_path(PlannerInfo *root, Path *path)
{
	if (!IsA(path, CustomPath) || !vexec_enable_scan || !batch_read_allowed(root) ||
		path->parallel_aware || path->param_info)
		return false;
	foreach_ptr(Expr, expr, path->pathtarget->exprs)
		if (!IsA(expr, Var) || ((Var *) expr)->varattno <= 0 || ((Var *) expr)->varlevelsup)
			return false;
	return vexec_custom_path_columns((CustomPath *) path);
}

/* A hash join can stop its probe early when an enclosing query or LIMIT
 * is satisfied. Apply the same guard in costing and in PlanCustomPath. */
bool
vexec_batch_probe_allowed(PlannerInfo *root)
{
	return root->query_level == 1 && !root->parse->limitCount && !root->parse->limitOffset;
}

Plan *
vexec_foreign_input(PlannerInfo *root, Plan *child)
{
	ForeignScan *scan;
	RangeTblEntry *rte;
	CustomScan *batch;
	Plan	   *plan;
	List	   *input = NIL;
	Index		rti;
	bool		move_quals = false;

	if (!child || !batch_read_allowed(root))
		return child;
	/* A registered scan already owns the chosen projection and quals.
	 * Only pass through its output slots. Never rewrite its input or
	 * duplicate evaluation of an expression at a different plan level. */
	if (vexec_enable_scan && vexec_custom_lookup(child) && !child->parallel_aware &&
		!child->async_capable && !child->qual && !child->initPlan)
	{
		foreach_node(TargetEntry, te, child->targetlist)
			if (!IsA(te->expr, Var) || ((Var *) te->expr)->varattno <= 0)
				return child;
		batch = makeNode(CustomScan);
		plan = &batch->scan.plan;
		plan->startup_cost = child->startup_cost;
		plan->total_cost = child->total_cost;
		plan->plan_rows = child->plan_rows;
		plan->plan_width = child->plan_width;
		plan->parallel_safe = child->parallel_safe;
		plan->targetlist = copyObject(child->targetlist);
		outerPlan(plan) = child;
		batch->custom_scan_tlist = copyObject(child->targetlist);
		batch->methods = vexec_batch_input_methods();
		return plan;
	}
	if (!IsA(child, ForeignScan))
		return child;
	scan = (ForeignScan *) child;
	rti = scan->scan.scanrelid;
	if (!rti)
		return child;
	rte = planner_rt_fetch(rti, root);
	if (!base_scan(scan, rte))
		return child;
	if (can_project(rte->relid))
	{
		VexecSteps	steps = {0};

		if (contain_subplans((Node *) child->targetlist) ||
			contain_volatile_functions((Node *) child->targetlist))
			return child;
		vexec_oracle_exprs(root, child->targetlist, &steps);
		if (steps.refusal || !collect_columns(child->targetlist, rti, &input))
			return child;
		move_quals = child->qual != NIL;
	}
	else
	{
		foreach_ptr(TargetEntry, tle, child->targetlist)
		{
			Var		   *v = (Var *) tle->expr;

			if (!IsA(v, Var) || v->varno != rti || v->varattno <= 0 || v->varlevelsup)
				return child;
		}
		input = copyObject(child->targetlist);
	}
	if (child->qual)
	{
		if (contain_subplans((Node *) child->qual) ||
			contain_volatile_functions((Node *) child->qual))
			return child;
		if (move_quals && !collect_columns(child->qual, rti, &input))
			return child;
	}
	batch = makeNode(CustomScan);
	plan = &batch->scan.plan;
	plan->startup_cost = child->startup_cost;
	plan->total_cost = child->total_cost;
	plan->plan_rows = child->plan_rows;
	plan->plan_width = child->plan_width;
	plan->parallel_safe = child->parallel_safe;
	plan->targetlist = child->targetlist;
	if (move_quals)
	{
		plan->qual = child->qual;
		child->qual = NIL;
	}
	child->targetlist = input;
	outerPlan(plan) = child;
	batch->custom_scan_tlist = copyObject(input);
	batch->methods = vexec_foreign_methods();
	return plan;
}

/* A final ForeignScan can project expressions directly. Once setrefs has
 * run, collect the attributes needed by the projection and map each use
 * to its position in the batch. Keep labels, junk flags and sort refs. */
typedef struct ForeignProjection
{
	Index		rti;
	List	   *input;
	bool		invalid;
} ForeignProjection;

static Node *
project_column(Node *node, ForeignProjection *ctx)
{
	if (!node)
		return NULL;
	if (IsA(node, Var))
	{
		Var		   *v = (Var *) node;
		TargetEntry *tle;

		if (v->varno != ctx->rti || v->varattno <= 0 || v->varlevelsup)
		{
			ctx->invalid = true;
			return node;
		}
		tle = tlist_member((Expr *) v, ctx->input);
		if (!tle)
		{
			tle = makeTargetEntry((Expr *) copyObject(v), list_length(ctx->input) + 1,
								  NULL, false);
			ctx->input = lappend(ctx->input, tle);
		}
		return (Node *) makeVarFromTargetEntry(INDEX_VAR, tle);
	}
	return expression_tree_mutator(node, project_column, ctx);
}

/* A sorted subquery retains a SubqueryScan when the consumer drops
 * or reorders columns. Trace only plain references through projections
 * left by setrefs. Keep the registered scan's actual result untouched. */
static Plan *
window_columns(PlannedStmt *stmt, Plan *p, List **targets)
{
	foreach_node(TargetEntry, te, p->targetlist)
	{
		TargetEntry *out = flatCopyTargetEntry(te);

		out->expr = (Expr *) makeVarFromTargetEntry(INDEX_VAR, te);
		*targets = lappend(*targets, out);
	}
	while (p)
	{
		Plan	   *child;
		int			varno;

		if (p->qual || p->initPlan || p->extParam || p->parallel_aware ||
			p->async_capable || innerPlan(p))
			return NULL;
		foreach_node(TargetEntry, te, p->targetlist)
			if (!IsA(te->expr, Var) &&
				!(IsA(te->expr, Const) && ((Const *) te->expr)->constisnull))
				return NULL;
		if (vexec_custom_lookup(p))
			return p;
		if (IsA(p, SubqueryScan))
		{
			SubqueryScan *sub = (SubqueryScan *) p;
			RangeTblEntry *rte = rt_fetch(sub->scan.scanrelid, stmt->rtable);

			if (rte->rtekind != RTE_SUBQUERY || rte->security_barrier ||
				rte->securityQuals || rte->lateral)
				return NULL;
			varno = sub->scan.scanrelid;
			child = sub->subplan;
		}
		else if (IsA(p, Result) && !((Result *) p)->resconstantqual)
		{
			varno = OUTER_VAR;
			child = outerPlan(p);
		}
		else
			return NULL;
		if (!child)
			return NULL;
		foreach_node(TargetEntry, out, *targets)
		{
			Var		   *v = castNode(Var, out->expr);
			TargetEntry *te = get_tle_by_resno(p->targetlist, v->varattno);
			Var		   *src;
			TargetEntry *input;

			if (!te || !IsA(te->expr, Var))
				return NULL;
			src = (Var *) te->expr;
			if (src->varno != varno || src->varlevelsup || src->varattno <= 0)
				return NULL;
			input = get_tle_by_resno(child->targetlist, src->varattno);
			if (!input || exprType((Node *) input->expr) != v->vartype ||
				exprTypmod((Node *) input->expr) != v->vartypmod ||
				exprCollation((Node *) input->expr) != v->varcollid)
				return NULL;
			v->varattno = src->varattno;
			v->varattnosyn = 0;
			v->varnosyn = 0;
		}
		p = child;
	}
	return NULL;
}

/* Limit still owns OFFSET, peers and enforcement. Only borrow its
 * expression to bound requests that won't re-evaluate user code. */
static void
batch_bounds(CustomScan *batch, Limit *limit, bool window)
{
	Node	   *bounds[] = {limit->limitCount, limit->limitOffset};

	for (int i = 0; i < 2; i++)
	{
		Node	   *b = bounds[i];

		if (b && !IsA(b, Const) && !(IsA(b, Param) && ((Param *) b)->paramkind == PARAM_EXTERN))
			b = (Node *) makeBoolean(false);
		batch->custom_private = lappend(batch->custom_private, copyObject(b));
	}
	if (window)
		batch->custom_private = lappend(batch->custom_private, makeBoolean(true));
}

/* StreamingWindow already has a batch executor. Attach its ordered
 * input here, after trivial subqueries have been removed by setrefs.
 * A hash partitioner below the window always reads the complete input. */
static bool
custom_window(PlannerGlobal *glob, PlannedStmt *stmt, VexecPlanState *ps)
{
	Plan	  **link = &stmt->planTree;
	Limit	   *limit = NULL;
	Plan	   *window = NULL;
	Plan	   *input;
	Plan	   *child;
	CustomScan *batch;
	Plan	   *plan;
	List	   *targets = NIL;
	VexecCost	cost = {0};
	double		fraction = 1;
	Cost		work;
	Cost		savings;

	if ((ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE) ||
		stmt->rowMarks || stmt->hasModifyingCTE || stmt->parallelModeNeeded)
		return false;
	if (IsA(*link, Limit))
	{
		limit = (Limit *) *link;
		link = &outerPlan(*link);
	}
	while (*link)
	{
		Plan	   *p = *link;
		const CustomScanMethods *methods = IsA(p, CustomScan) ? ((CustomScan *) p)->methods : NULL;

		if (methods == vexec_stream_window_methods())
			window = p;
		else if (methods == vexec_window_methods() && window)
		{
			limit = NULL;
			link = &outerPlan(p);
			break;
		}
		else if (!window && (IsA(p, Sort) || methods == vexec_sort_methods()))
			limit = NULL;
		else
			break;
		if (p->qual || p->initPlan || innerPlan(p))
			return false;
		link = &outerPlan(p);
	}
	input = *link;
	if (!window || !input || !input->targetlist ||
		(!IsA(input, Result) && !IsA(input, SubqueryScan) && !vexec_custom_lookup(input)))
		return false;
	if (limit && limit->plan.plan_rows > 0 && window->total_cost > window->startup_cost)
		fraction = Min(1.0, Max(0.0, (limit->plan.total_cost - window->startup_cost) /
											 (window->total_cost - window->startup_cost)));
	cost.rows = input->plan_rows * fraction;
	if (ps->mode != VEXEC_MODE_FORCE && cost.rows < vexec_min_rows)
		return false;
	child = window_columns(stmt, input, &targets);
	if (!child)
		return false;
	/* The registered input pays for transport and decoding. Credit
	 * at most the window's own tuple work. A blocking partitioner
	 * still needs all rows even for a bounded parent. */
	cost.row_startup = window->startup_cost;
	cost.row_total = cost.row_startup + fraction * (window->total_cost - cost.row_startup);
	work = Max(0, window->total_cost - input->total_cost) * fraction;
	savings = (1 - vexec_cpu_tuple_factor) * Min(work, cpu_tuple_cost * cost.rows);
	cost.convert_in = cpu_operator_cost * ceil(cost.rows / vexec_batch_rows);
	cost.startup = cost.row_startup + vexec_batch_setup_cost;
	cost.total = Max(cost.startup, cost.row_total + vexec_batch_setup_cost + cost.convert_in - savings);
	if (ps->record)
	{
		VexecAlt   *alt = vexec_alt_record(ps, VEXEC_CUSTOM_INPUT_NAME, "window input", NULL, NULL);

		vexec_alt_costed(ps, alt, &cost, "registered column input");
	}
	if (ps->mode != VEXEC_MODE_FORCE && cost.total >= cost.row_total)
		return false;
	batch = makeNode(CustomScan);
	plan = &batch->scan.plan;
	*plan = *input;
	plan->type = T_CustomScan;
	plan->plan_node_id = glob->lastPlanNodeId++;
	plan->targetlist = targets;
	plan->startup_cost += vexec_batch_setup_cost;
	plan->total_cost += vexec_batch_setup_cost + cost.convert_in;
	outerPlan(plan) = child;
	foreach_node(TargetEntry, te, child->targetlist)
		batch->custom_scan_tlist = lappend(batch->custom_scan_tlist,
			makeTargetEntry((Expr *) makeVarFromTargetEntry(OUTER_VAR, te), te->resno, NULL, false));
	batch->methods = vexec_batch_input_methods();
	if (limit)
		batch_bounds(batch, limit, true);
	*link = plan;
	for (Plan *p = stmt->planTree; p != plan; p = outerPlan(p))
	{
		p->startup_cost += vexec_batch_setup_cost;
		p->total_cost = Max(p->startup_cost, p->total_cost + cost.total - cost.row_total);
		if (p == window)
			break;
	}
	ps->npossible++;
	return true;
}

/* Find the input of the innermost local window. A plain Sort below it
 * must still order by the full partition and peer keys. It consumes all
 * rows even under a LIMIT. An ordered, streaming input needs a demand bound. */
static Plan **
window_input(PlannedStmt *stmt, bool bounded, Plan ***sort_slot, bool *batch_parent, Limit **limit)
{
	Plan	  **link = &stmt->planTree;
	Plan	   *window = NULL;
	bool		stops = bounded;

	/* A projection dropping a partition key can leave an otherwise
	 * transparent SubqueryScan above a pushed run condition. */
	if (IsA(*link, SubqueryScan))
	{
		if ((*link)->qual || (*link)->initPlan ||
			contain_volatile_functions((Node *) (*link)->targetlist) ||
			contain_subplans((Node *) (*link)->targetlist))
			return NULL;
		link = &((SubqueryScan *) *link)->subplan;
	}
	while (*link)
	{
		Plan	   *p = *link;
		const CustomScanMethods *methods = IsA(p, CustomScan) ? ((CustomScan *) p)->methods : NULL;

		if (IsA(p, WindowAgg))
		{
			stops |= ((WindowAgg *) p)->runCondition != NIL;
			window = p;
		}
		else if (methods == vexec_stream_window_methods() || methods == vexec_udf_window_methods())
			window = p;
		else if (IsA(p, Limit))
			stops = true;
		else if (IsA(p, Sort) && window && outerPlan(p) && IsA(outerPlan(p), ForeignScan))
		{
			if (!vexec_enable_sort || p->qual)
				return NULL;
			*sort_slot = link;
			*batch_parent = true;
			return &outerPlan(p);
		}
		else if (IsA(p, ForeignScan))
		{
			if (!window || outerPlan(window) != p)
				return NULL;
			if (stops)
			{
				Plan	   *root = stmt->planTree;

				if (IsA(root, Limit) && outerPlan(root) == window && IsA(window, CustomScan) &&
					((CustomScan *) window)->methods == vexec_stream_window_methods())
					*limit = (Limit *) root;
				else if (root == window && IsA(window, WindowAgg) &&
						 !((WindowAgg *) window)->partNumCols && vexec_window_limit((WindowAgg *) window) >= 0)
				{
					int64		n = vexec_window_limit((WindowAgg *) window);

					/* Core checks the first row outside the bound. */
					*limit = makeNode(Limit);
					(*limit)->limitCount = (Node *) makeConst(INT8OID, -1, InvalidOid, 8,
															 Int64GetDatum(n + (n < PG_INT64_MAX)), false, true);
				}
				else
					return NULL;
			}
			*batch_parent = IsA(window, CustomScan);
			return link;
		}
		else if (!IsA(p, Sort) && !IsA(p, Result) && methods != vexec_sort_methods())
			return NULL;
		link = &outerPlan(p);
	}
	return NULL;
}

/* Only the completed plan reveals which expressions the FDW has kept
 * local. A direct Limit supplies a conservative fetch budget.
 * In auto mode charge both crossings and credit only local kernel work. */
void
vexec_foreign_finish_plan(PlannerGlobal *glob, Query *query, PlannedStmt *stmt,
						  VexecPlanState *ps)
{
	Plan	  **link = &stmt->planTree;
	Plan	  **sort_slot = NULL;
	Plan	   *child;
	bool		batch_parent = false;
	Limit	   *limit = NULL;
	bool		bounded = query->limitCount || query->limitOffset;
	bool		window = false;
	ForeignScan *scan;
	RangeTblEntry *rte;
	ForeignProjection ctx = {0};
	VexecSteps	steps = {0};
	VexecCost	cost = {0};
	VexecAlt   *alt = NULL;
	CustomScan *batch;
	Plan	   *plan;
	List	   *targets;
	List	   *quals;
	const VexecFdwRoutineV2 *native;
	const VexecFdwAdapter *adapter;
	FdwRoutine *fdw;
	const VexecFdwCapabilities *caps;
	bool		columns;
	bool		ordered;
	bool		effects;
	bool		errors;
	bool		may_raise;
	double		calls;
	double		demand;
	double		fraction;
	double		savings;

	if (!vexec_enable_scan || query->hasRowSecurity || query->hasTargetSRFs)
		return;
	if (vexec_enable_window)
	{
		Plan	  **candidate;

		/* An inlined worker CTE can own the window, while the
		 * enclosing SELECT has only ORDER BY and FETCH. Use the
		 * surviving executor nodes after subquery removal. */
		if (custom_window(glob, stmt, ps))
			return;
		candidate = window_input(stmt, bounded, &sort_slot, &batch_parent, &limit);
		if (candidate)
		{
			window = true;
			link = candidate;
		}
		else if (query->hasWindowFuncs)
			return;
	}
	if (!window && !bounded && IsA(*link, Gather) && !(*link)->qual)
		link = &outerPlan(*link);
	else if (!window && bounded && IsA(*link, Limit))
	{
		limit = (Limit *) *link;
		link = &outerPlan(limit);
	}
	if (!link || !(child = *link) || !IsA(child, ForeignScan) || child->initPlan ||
		(child->extParam && !IsA(stmt->planTree, Gather)))
		return;
	scan = (ForeignScan *) child;
	ctx.rti = scan->scan.scanrelid;
	if (!ctx.rti)
		return;
	rte = rt_fetch(ctx.rti, stmt->rtable);
	if (!base_scan(scan, rte) || !can_project(rte->relid))
		return;
	if (ps->record)
		alt = vexec_alt_record(ps, VEXEC_FOREIGN_NAME, get_rel_name(rte->relid), NULL, NULL);
	demand = child->plan_rows;
	if (limit && !outerPlan(limit))
		demand = Min(demand, (double) DatumGetInt64(castNode(Const, limit->limitCount)->constvalue));
	if (limit && limit->limitCount && outerPlan(limit))
	{
		/* Limit's cost fraction accounts for OFFSET and generic estimates. */
		double		run = child->total_cost - child->startup_cost;

		if (run > 0)
			demand *= Min(1.0, Max(0.0, (limit->plan.total_cost - child->startup_cost) / run));
	}
	if (ps->mode != VEXEC_MODE_FORCE && demand < vexec_min_rows)
	{
		vexec_alt_refuse(ps, alt, "fewer rows than vexec.min_rows");
		return;
	}
	if (contain_subplans((Node *) child->targetlist) ||
		contain_subplans((Node *) child->qual))
	{
		vexec_alt_refuse(ps, alt, "a local subplan");
		return;
	}
	/* Remote restrictions and recheck quals stay on the ForeignScan.
	 * A local filter may require columns absent from the SELECT list.
	 * Keep error-prone conditions in their original evaluation order. */
	vexec_oracle_exprs(NULL, child->qual, &steps);
	vexec_oracle_exprs(NULL, child->targetlist, &steps);
	/* The executor compiles each qual and target independently. A scalar
	 * target reads the surviving rows through the remapped input slot. */
	if (steps.refusal)
	{
		vexec_alt_refuse(ps, alt, steps.refusal);
		return;
	}
	targets = (List *) project_column((Node *) child->targetlist, &ctx);
	quals = (List *) project_column((Node *) child->qual, &ctx);
	if (ctx.invalid)
	{
		vexec_alt_refuse(ps, alt, "a system or whole-row column");
		return;
	}

	fdw = GetFdwRoutineByRelId(rte->relid);
	native = vexec_fdw_lookup_v2(fdw);
	adapter = native || vexec_fdw_lookup(fdw) ? NULL : vexec_fdw_adapter(fdw);
	columns = has_reader(rte->relid);
	caps = vexec_reader_capabilities(fdw, adapter);
	effects = contain_volatile_functions((Node *) targets) || contain_volatile_functions((Node *) quals);
	errors = vexec_expr_may_raise((Node *) targets) || vexec_expr_may_raise((Node *) quals);
	may_raise = native ? native->may_raise : adapter ? adapter->may_raise : !columns;
	ordered = vexec_fdw_single_read(caps ? caps->flags : 0, may_raise, effects, errors);
	calls = ceil(demand / (ordered ? 1.0 : (double) vexec_batch_rows));
	cost.rows = demand;
	fraction = child->plan_rows > 0 ? demand / child->plan_rows : 1;
	cost.row_startup = child->startup_cost;
	cost.row_total = cost.row_startup + fraction * (child->total_cost - cost.row_startup);
	/* V1 still transposes Datum arrays into executor vectors. Slots also
	 * require row extraction. Native buffers enter the kernel directly. */
	cost.convert_in = native || adapter ? 0 : vexec_convert_cost * list_length(ctx.input) *
		cost.rows * (columns ? 0.5 : 1.0);
	cost.rowout = batch_parent && !steps.lazy ? 0 : vexec_convert_cost * list_length(targets) * cost.rows;
	savings = (1 - vexec_cpu_operator_factor) * cpu_operator_cost * steps.kernel * cost.rows;
	if (ordered)
		savings = -cpu_tuple_cost * cost.rows;
	else if (batch_parent && !steps.lazy)
		savings += (1 - vexec_cpu_tuple_factor) * cpu_tuple_cost * cost.rows;
	/* Pay for each source call and for the scalar work that remains
	 * between batches. The row plan already pays for the functions. */
	cost.convert_in += cpu_operator_cost * calls;
	if (caps && (caps->flags & VEXEC_FDW_DEFERRED_DECODE) && (effects || errors))
		cost.convert_in += vexec_convert_cost * cost.rows;
	if (steps.lazy)
		cost.rowout += vexec_convert_cost * cost.rows * steps.lazy;
	cost.startup = child->startup_cost + vexec_batch_setup_cost + steps.startup;
	cost.total = Max(cost.startup, cost.row_total + vexec_batch_setup_cost + steps.startup +
					 cost.convert_in + cost.rowout - savings);
	vexec_alt_costed(ps, alt, &cost, ordered ? "ordered foreign reads" :
					 caps && effects ? "batch reads with ordered evaluation" :
					 native ? "native FDW buffers" : adapter ? adapter->name : columns ? "FDW Datum arrays" : "foreign scan slots");
	if (ps->mode == VEXEC_MODE_EXPLAIN ||
		(ps->mode != VEXEC_MODE_FORCE && cost.total >= cost.row_total))
		return;

	batch = makeNode(CustomScan);
	plan = &batch->scan.plan;
	*plan = *child;
	plan->type = T_CustomScan;
	plan->parallel_aware = false;	/* DSM belongs to the underlying scan */
	plan->plan_node_id = glob->lastPlanNodeId++;
	plan->startup_cost = cost.startup;
	plan->total_cost = child->total_cost + cost.total - cost.row_total;
	if (limit)
	{
		limit->plan.startup_cost += vexec_batch_setup_cost + steps.startup;
		limit->plan.total_cost += cost.total - cost.row_total;
	}
	plan->targetlist = targets;
	plan->qual = quals;
	child->qual = NIL;
	outerPlan(plan) = child;
	batch->custom_scan_tlist = copyObject(ctx.input);
	batch->methods = vexec_foreign_methods();
	if (limit)
		batch_bounds(batch, limit, window);
	child->targetlist = ctx.input;
	*link = plan;
	if (sort_slot)
		*sort_slot = vexec_build_sort_from_sort(castNode(Sort, *sort_slot));
	if (window)
		vexec_foreign_windows(&stmt->planTree, sort_slot ? *sort_slot : plan, &glob->lastPlanNodeId,
								  bounded, ps->mode == VEXEC_MODE_FORCE);
	ps->npossible++;
}
