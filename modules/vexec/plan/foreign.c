/* SPDX-License-Identifier: Apache-2.0 */
/* A foreign scan chosen by the FDW below a blocking vector aggregate.
 * The aggregate path already prices slot conversion. Keep the FDW's
 * projection and remote restrictions, including recheck expressions. */
#include "postgres.h"

#include "foreign/foreign.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"

#include "vexec.h"
#include "vexec_fdw.h"
#include "exec/exec.h"
#include "plan/plan.h"

Plan *
vexec_foreign_input(PlannerInfo *root, Plan *child)
{
	ForeignScan *scan;
	RangeTblEntry *rte;
	CustomScan *batch;
	Plan	   *plan;
	List	   *input;
	Index		rti;
	bool		move_quals = false;

	if (!child || !IsA(child, ForeignScan) || child->parallel_aware || child->async_capable ||
		outerPlan(child) || innerPlan(child) || root->parse->commandType != CMD_SELECT ||
		root->rowMarks || root->parse->hasRowSecurity || root->parse->hasModifyingCTE)
		return child;
	scan = (ForeignScan *) child;
	rti = scan->scan.scanrelid;
	if (!rti || scan->operation != CMD_SELECT || scan->fdw_scan_tlist || scan->fsSystemCol)
		return child;
	rte = planner_rt_fetch(rti, root);
	if (rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_FOREIGN_TABLE ||
		rte->securityQuals || rte->lateral)
		return child;
	foreach_ptr(TargetEntry, tle, child->targetlist)
	{
		Var		   *v = (Var *) tle->expr;

		if (!IsA(v, Var) || v->varno != rti || v->varattno <= 0 || v->varlevelsup)
			return child;
	}

	input = copyObject(child->targetlist);
	if (child->qual)
	{
		ForeignServer *server;
		const char *name;

		if (contain_volatile_functions((Node *) child->qual) ||
			vexec_expr_may_raise((Node *) child->qual))
			return child;
		/* Only lift local quals from wrappers known to allow additional
		 * projected columns. Other FDWs still execute their own plan. */
		server = GetForeignServer(GetForeignTable(rte->relid)->serverid);
		name = GetForeignDataWrapper(server->fdwid)->fdwname;
		move_quals = strcmp(name, "file_fdw") == 0 || strcmp(name, "postgres_fdw") == 0 ||
			vexec_fdw_lookup(GetFdwRoutineByRelId(rte->relid)) != NULL;
		if (move_quals)
		{
			List	   *vars = pull_var_clause((Node *) child->qual, 0);

			foreach_ptr(Var, v, vars)
			{
				if (v->varno != rti || v->varattno <= 0 || v->varlevelsup)
					return child;
				if (!tlist_member((Expr *) v, input))
					input = lappend(input, makeTargetEntry((Expr *) copyObject(v),
														  list_length(input) + 1, NULL, false));
			}
		}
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
