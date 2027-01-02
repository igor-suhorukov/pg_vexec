/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * paths.c
 *	  PostgreSQL's planner: the statement's gates and the vector
 *	  alternatives, at the hooks it already has (pg_vector_executor.md
 *	  §3.3.3).
 *
 *	planner_setup_hook		the statement's gates, into the planner's
 *							global extension state
 *	set_rel_pathlist_hook	VecScan, for a table's sequential scan; VecIngest,
 *							for vexec.ingest_stream()'s function scan
 *							(ingest.c)
 *	join_path_setup_hook	Discourage repeated scans at hashable joins
 *	set_join_pathlist_hook	VecHashJoin, for a hash-joinable join (join.c)
 *	create_upper_paths_hook	VecAgg (GROUP_AGG, agg.c), VecSort (ORDERED,
 *							sort.c), VecInsert (FINAL, insert.c)
 *	planner_shutdown_hook	the plan check, and the reasons into the plan
 *
 * With vexec.mode = off, every hook calls the one it took the place of and
 * adds nothing, so plans are PostgreSQL's (§1.2).  In explain mode the
 * alternatives are costed and recorded but never added, so plans are
 * PostgreSQL's still.  In auto mode a VecScan path -- and its partial path,
 * for a parallel plan (V4) -- VecHashJoin's paths of a join relation
 * (join.c), VecAgg's paths of a grouped relation (agg.c) and VecSort's
 * path of the ordered relation (sort.c) compete with the relation's other
 * paths in add_path, by cost; in force mode they replace them, wherever
 * the oracle accepts them.
 *
 * The scan hook works before it calls the hook it took the place of, so
 * that on a cluster's coordinator gp_core's hook, which empties the path
 * list of a table whose rows are on the segments, removes what it adds
 * (pg19/modules/gp_core/gp_scan.c:1668-1708).
 *
 * Traps (from the Route B research): add_path frees the paths it rejects,
 * so nothing is keyed by a Path *; GEQO builds join relations in a
 * short-lived context, so records go into the planning context; the join
 * hook's extra and its sjinfo do not outlive the call.
 *
 * ORCA plans reach none of these hooks: gp_orca's planner_hook returns its
 * plan without standard_planner (§2.1).  Its front end is the gp_orca API,
 * from V1.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/stratnum.h"
#include "access/sysattr.h"
#include "access/table.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_opfamily_d.h"
#include "catalog/pg_proc_d.h"
#include "utils/fmgroids.h"
#include "commands/explain_state.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "catalog/pg_am_d.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/extendplan.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planmain.h"
#include "optimizer/planner.h"
#include "optimizer/prep.h"
#include "optimizer/restrictinfo.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "utils/acl.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "vexec.h"
#include "batch/batch.h"
#include "exec/exec.h"
#include "exec/device.h"
#include "expr/intlike.h"
#include "expr/kernel.h"
#include "plan/plan.h"
#include "plan/feedback.h"
#include "source/source.h"

static int	planner_id = -1;

/* "1 hash clause", "2 hash clauses" */
static const char *
count_of(int n, const char *one, const char *many)
{
	return psprintf("%d %s", n, n == 1 ? one : many);
}

/* ", 1 declared call": kernel packs' declarations (§3.17), where there are */
static const char *
declared_of(int n)
{
	return n == 0 ? "" : psprintf(", %s", count_of(n, "declared call", "declared calls"));
}

static planner_setup_hook_type prev_planner_setup = NULL;
static planner_shutdown_hook_type prev_planner_shutdown = NULL;
static set_rel_pathlist_hook_type prev_set_rel_pathlist = NULL;
static set_join_pathlist_hook_type prev_set_join_pathlist = NULL;
static join_path_setup_hook_type prev_join_path_setup = NULL;
static create_upper_paths_hook_type prev_create_upper_paths = NULL;

static void vexec_planner_setup(PlannerGlobal *glob, Query *parse,
								const char *query_string, int cursorOptions,
								double *tuple_fraction, ExplainState *es);
static void vexec_planner_shutdown(PlannerGlobal *glob, Query *parse,
								   const char *query_string, PlannedStmt *pstmt);
static void vexec_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel,
								   Index rti, RangeTblEntry *rte);
static void vexec_join_path_setup(PlannerInfo *root, RelOptInfo *joinrel,
								  RelOptInfo *outerrel, RelOptInfo *innerrel,
								  JoinType jointype, JoinPathExtraData *extra);
static void vexec_set_join_pathlist(PlannerInfo *root, RelOptInfo *joinrel,
									RelOptInfo *outerrel, RelOptInfo *innerrel,
									JoinType jointype, JoinPathExtraData *extra);
static void vexec_create_upper_paths(PlannerInfo *root, UpperRelationKind stage,
									 RelOptInfo *input_rel, RelOptInfo *output_rel,
									 void *extra);

void
vexec_planner_install(void)
{
	planner_id = GetPlannerExtensionId("vexec");
	vexec_hash_model_install();

	prev_planner_setup = planner_setup_hook;
	planner_setup_hook = vexec_planner_setup;
	prev_planner_shutdown = planner_shutdown_hook;
	planner_shutdown_hook = vexec_planner_shutdown;
	prev_set_rel_pathlist = set_rel_pathlist_hook;
	set_rel_pathlist_hook = vexec_set_rel_pathlist;
	prev_join_path_setup = join_path_setup_hook;
	join_path_setup_hook = vexec_join_path_setup;
	prev_set_join_pathlist = set_join_pathlist_hook;
	set_join_pathlist_hook = vexec_set_join_pathlist;
	prev_create_upper_paths = create_upper_paths_hook;
	create_upper_paths_hook = vexec_create_upper_paths;
}

/* vexec's planner extension id, for state kept beside the planner's. */
int
vexec_planner_extension_id(void)
{
	return planner_id;
}

/* The statement's state, or NULL: vexec is off, or the gates are closed. */
VexecPlanState *
vexec_plan_state(PlannerInfo *root)
{
	VexecPlanState *ps;

	if (planner_id < 0)
		return NULL;
	ps = GetPlannerGlobalExtensionState(root->glob, planner_id);
	if (ps == NULL || !ps->gate_open)
		return NULL;
	return ps;
}

/*
 * The statement's gates (§3.3.3, §3.3.7).  A statement gets no vector
 * alternative where EvalPlanQual, WHERE CURRENT OF or row locks need a row
 * node:
 *
 *	- row marks: EvalPlanQual re-fetches the row into the scan node's slot
 *	  through the access method (PG19:src/backend/executor/execMain.c:2914-2918);
 *	- UPDATE, DELETE, MERGE and INSERT ... ON CONFLICT DO UPDATE: their
 *	  plans are below ModifyTable, whose EvalPlanQual needs the same;
 *	- a cursor (CURSOR_OPT_FAST_PLAN, which DECLARE and PL/pgSQL's cursors
 *	  set): WHERE CURRENT OF reads a scan's slot through Result, Limit,
 *	  SubqueryScan and Append (PG19:src/backend/executor/execCurrent.c:
 *	  319-400), and which of a cursor's plans could be its target is not
 *	  known while it is planned.
 */
const char *
vexec_statement_gate(Query *parse, int cursorOptions)
{
	if (parse->rowMarks != NIL)
		return "row marks: FOR UPDATE or FOR SHARE";
	if (parse->hasModifyingCTE)
		return "a data-modifying WITH, below whose ModifyTable EvalPlanQual runs";
	switch (parse->commandType)
	{
		case CMD_UPDATE:
			return "UPDATE";
		case CMD_DELETE:
			return "DELETE";
		case CMD_MERGE:
			return "MERGE";
		case CMD_INSERT:
			if (parse->onConflict != NULL &&
				parse->onConflict->action == ONCONFLICT_UPDATE)
				return "INSERT ... ON CONFLICT DO UPDATE";
			break;
		default:
			break;
	}
	if (cursorOptions & CURSOR_OPT_FAST_PLAN)
		return "a cursor, whose scan WHERE CURRENT OF may read";
	return NULL;
}

/* Metadata views expand into catalog relations. Forcing their scans and
 * joins can remove selective index probes and put a selective type lookup
 * after several wide joins. Retain cost-based selection at every query
 * level of a catalog-only SELECT, including SQL planned through SPI. */
static bool
noncatalog_walker(Node *node, bool *seen)
{
	if (!node)
		return false;
	if (IsA(node, Query))
	{
		Query *query = (Query *) node;
		ListCell *lc;

		foreach(lc, query->rtable)
		{
			RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);

			/* A rewritten view's retained RTE describes permissions, not
			 * a table read; its expanded subquery supplies the inputs. */
			if (rte->rtekind == RTE_RELATION && rte->relkind != RELKIND_VIEW)
			{
				if (get_rel_namespace(rte->relid) != PG_CATALOG_NAMESPACE)
					return true;
				*seen = true;
			}
		}
		return query_tree_walker(query, noncatalog_walker, seen, 0);
	}
	return expression_tree_walker(node, noncatalog_walker, seen);
}

/* LIMIT's parser-inserted int4 -> int8 coercion has not been folded at
 * planner setup. Inspect only that built-in cast, without evaluating SQL. */
static bool
limit_one(Node *node)
{
	if (node && IsA(node, FuncExpr) && ((FuncExpr *) node)->funcid == F_INT8_INT4)
		node = linitial(((FuncExpr *) node)->args);
	if (!node || !IsA(node, Const) || ((Const *) node)->constisnull)
		return false;
	return (((Const *) node)->consttype == INT8OID &&
			DatumGetInt64(((Const *) node)->constvalue) == 1) ||
		(((Const *) node)->consttype == INT4OID &&
			DatumGetInt32(((Const *) node)->constvalue) == 1);
}

static bool
plain_operand(Node *n)
{
	while (n && (IsA(n, RelabelType) || IsA(n, CollateExpr)))
		n = IsA(n, RelabelType) ? (Node *) ((RelabelType *) n)->arg :
			(Node *) ((CollateExpr *) n)->arg;
	return n && (IsA(n, Var) || IsA(n, Const) || IsA(n, Param));
}

static bool
plain_filter(Node *n)
{
	ListCell *lc;

	if (!n || plain_operand(n))
		return true;
	if (IsA(n, BoolExpr))
	{
		foreach(lc, ((BoolExpr *) n)->args)
			if (!plain_filter(lfirst(lc)))
				return false;
		return true;
	}
	if (IsA(n, NullTest))
		return plain_operand((Node *) ((NullTest *) n)->arg);
	if (IsA(n, OpExpr) || IsA(n, ScalarArrayOpExpr))
	{
		List *args = IsA(n, OpExpr) ? ((OpExpr *) n)->args : ((ScalarArrayOpExpr *) n)->args;
		bool var = false;

		foreach(lc, args)
		{
			Node *arg = lfirst(lc);

			if (!plain_operand(arg))
				return false;
			/* A wholly constant STABLE operator is an invariant candidate. */
			var |= IsA(arg, Var) || IsA(arg, RelabelType) || IsA(arg, CollateExpr);
		}
		return var;
	}
	return false;
}

/* Flat projections and elementary filters have no join, aggregate, window
 * or invariant rewrite candidate. Decide this once, before the independent
 * rewrite passes walk/copy the same tree. Scan/path costing still runs. */
static bool
plain_select(Query *q)
{
	ListCell *lc;

	if (q->commandType != CMD_SELECT || q->hasAggs || q->hasWindowFuncs ||
		q->hasSubLinks || q->hasRowSecurity || q->cteList ||
		q->setOperations || q->groupClause || q->groupingSets || q->havingQual ||
		q->windowClause || !q->jointree || list_length(q->jointree->fromlist) != 1 ||
		!IsA(linitial(q->jointree->fromlist), RangeTblRef) || list_length(q->rtable) != 1 ||
		linitial_node(RangeTblEntry, q->rtable)->rtekind != RTE_RELATION)
		return false;
	/* A bare set-returning projection such as ST_Subdivide(geom) needs
	 * only core's ProjectSet above the costed scan. Do not look through
	 * nested expressions or change the selective index probe shortcut. */
	if (q->hasTargetSRFs)
	{
		Expr *expr;

		if (q->jointree->quals || list_length(q->targetList) != 1)
			return false;
		expr = linitial_node(TargetEntry, q->targetList)->expr;
		if (!IsA(expr, FuncExpr) || !((FuncExpr *) expr)->funcretset)
			return false;
		foreach(lc, ((FuncExpr *) expr)->args)
			if (!plain_operand(lfirst(lc)))
				return false;
		return true;
	}
	foreach(lc, q->targetList)
		if (!plain_operand((Node *) lfirst_node(TargetEntry, lc)->expr))
			return false;
	return plain_filter(q->jointree->quals);
}

/* A scalar aggregate over elementary arithmetic has none of the structural
 * rewrite candidates either. Return -1 for an expression needing a rewrite
 * inspection, 0 for a literal and 1 for a row-dependent expression. A wholly
 * constant operator is deliberately not plain: it may be a costly STABLE
 * invariant. Functions, CASE, subqueries and aggregate FILTERs with complex
 * expressions retain the full passes. */
static int
plain_aggregate_expr(Node *n)
{
	ListCell *lc;
	bool row = false;

	check_stack_depth();
	if (!n)
		return 0;
	if (IsA(n, Var))
		return 1;
	if (IsA(n, Const) || IsA(n, Param))
		return 0;
	if (IsA(n, TargetEntry))
		return plain_aggregate_expr((Node *) ((TargetEntry *) n)->expr);
	if (IsA(n, RelabelType))
		return plain_aggregate_expr((Node *) ((RelabelType *) n)->arg);
	if (IsA(n, CollateExpr))
		return plain_aggregate_expr((Node *) ((CollateExpr *) n)->arg);
	if (IsA(n, Aggref))
	{
		Aggref *agg = (Aggref *) n;

		if (!plain_filter((Node *) agg->aggfilter))
			return -1;
		foreach(lc, agg->args)
			if (plain_aggregate_expr(lfirst(lc)) < 0)
				return -1;
		foreach(lc, agg->aggdirectargs)
			if (plain_aggregate_expr(lfirst(lc)) < 0)
				return -1;
		return 1;
	}
	if (!IsA(n, OpExpr))
		return -1;
	foreach(lc, ((OpExpr *) n)->args)
	{
		int kind = plain_aggregate_expr(lfirst(lc));

		if (kind < 0)
			return -1;
		row |= kind > 0;
	}
	return row ? 1 : -1;
}

static bool
plain_aggregate(Query *q)
{
	ListCell *lc;

	if (q->commandType != CMD_SELECT || !q->hasAggs || q->hasWindowFuncs ||
		q->hasTargetSRFs || q->hasSubLinks || q->hasRowSecurity || q->cteList ||
		q->setOperations || q->groupClause || q->groupingSets || q->havingQual ||
		q->windowClause || !q->jointree || list_length(q->jointree->fromlist) != 1 ||
		!IsA(linitial(q->jointree->fromlist), RangeTblRef) || list_length(q->rtable) != 1 ||
		linitial_node(RangeTblEntry, q->rtable)->rtekind != RTE_RELATION ||
		!plain_filter(q->jointree->quals))
		return false;
	foreach(lc, q->targetList)
		if (plain_aggregate_expr(lfirst(lc)) < 0)
			return false;
	return true;
}

static void
partial_group_projections(Query *parse, PlannerGlobal *glob)
{
	const VexecKernelRegistry *registry;
	const GpCoreApi *core;
	ListCell *lc;

	if (!vexec_enable_agg || !glob->parallelModeOK || max_parallel_workers == 0 ||
		parse->commandType != CMD_SELECT || !parse->hasAggs || !parse->groupClause ||
		parse->groupingSets || parse->hasRowSecurity || parse->hasWindowFuncs)
		return;
	registry = vexec_find_kernel_registry();
	if (!registry || registry->npacks == 0)
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	foreach(lc, parse->targetList)
	{
		TargetEntry *target = lfirst_node(TargetEntry, lc);

		if (!IsA(target->expr, FuncExpr))
			continue;
		for (int i = 0; i < registry->npacks; i++)
		{
			const VexecKernelPack *pack = registry->packs[i];
			Oid original = InvalidOid;
			Expr *projection;
			PlannerInfo dependencies = {.glob = glob};

			if (pack->minor < 20 || !VEXEC_KERNEL_PACK_HAS(pack, partial_group_projection) ||
				!pack->partial_group_projection)
				continue;
			projection = pack->partial_group_projection(target->expr, &original);
			if (projection)
			{
				record_plan_function_dependency(&dependencies, original);
				glob->dependsOnRole = true;
				target->expr = projection;
				break;
			}
		}
	}
}

static void
vexec_planner_setup(PlannerGlobal *glob, Query *parse, const char *query_string,
					int cursorOptions, double *tuple_fraction, ExplainState *es)
{
	if (vexec_mode != VEXEC_MODE_OFF)
	{
		VexecPlanState *ps = palloc0(sizeof(VexecPlanState));
		bool single_insert = parse->commandType == CMD_INSERT &&
			!parse->hasSubLinks && !parse->hasTargetSRFs && parse->cteList == NIL &&
			parse->jointree && parse->jointree->fromlist == NIL;
		bool single_probe = false;

		ps->mcxt = CurrentMemoryContext;
		ps->mode = vexec_mode;
		ps->record = vexec_mode == VEXEC_MODE_EXPLAIN || vexec_explain_requested(es);
		if ((ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE) &&
			parse->commandType == CMD_SELECT)
		{
			bool seen = false;
			bool existence = limit_one(parse->limitCount) &&
				!parse->limitOffset && !parse->hasAggs && !parse->hasWindowFuncs &&
				!parse->hasRowSecurity &&
				!parse->hasTargetSRFs && !parse->hasSubLinks && !parse->setOperations &&
				parse->cteList == NIL && parse->sortClause == NIL &&
				parse->distinctClause == NIL && parse->groupClause == NIL &&
				!parse->havingQual && parse->jointree && !parse->jointree->quals &&
				list_length(parse->jointree->fromlist) == 1 &&
				IsA(linitial(parse->jointree->fromlist), RangeTblRef) &&
				rt_fetch(linitial_node(RangeTblRef, parse->jointree->fromlist)->rtindex,
						 parse->rtable)->rtekind == RTE_RELATION;

			/* A bare LIMIT 1 probe needs the first tuple, not the first
			 * batch. Retain startup-cost selection also for extension tables
			 * queried through SPI. Filtered scans still compete as usual. */
			if (existence && ps->mode == VEXEC_MODE_FORCE &&
				rt_fetch(linitial_node(RangeTblRef, parse->jointree->fromlist)->rtindex,
						 parse->rtable)->relkind == RELKIND_FOREIGN_TABLE)
				existence = false;
			if (ps->mode == VEXEC_MODE_FORCE &&
				(existence || (!noncatalog_walker((Node *) parse, &seen) && seen)))
				ps->mode = VEXEC_MODE_AUTO;
			single_probe = existence;
		}
		ps->gate_reason = vexec_statement_gate(parse, cursorOptions);
		if (!ps->gate_reason && single_probe &&
			(!ps->record || vexec_mode == VEXEC_MODE_FORCE))
			ps->gate_reason = "an unfiltered single-row probe";
		/* SPI often plans thousands of INSERT ... VALUES statements. No
		 * rewrite can improve this single input row. Auto cannot offer an
		 * insert below min_rows either: avoid opening its target and walking
		 * its indexes/partitions just to rediscover that. EXPLAIN retains
		 * the detailed alternative, and force retains its test coverage. */
		if (!ps->gate_reason && single_insert && !ps->record &&
			ps->mode == VEXEC_MODE_AUTO && vexec_min_rows > 1)
			ps->gate_reason = "a single-row INSERT below vexec.min_rows";
		ps->gate_open = ps->gate_reason == NULL;
		/* The UPDATE itself remains behind the EPQ gate. A standalone
		 * target permits only independent pair-count InitPlans below it.
		 * Inheritance/partition targets need a broader dependency audit. */
		if (parse->commandType == CMD_UPDATE && ps->gate_reason &&
			strcmp(ps->gate_reason, "UPDATE") == 0 && parse->resultRelation > 0)
		{
			RangeTblEntry *target = rt_fetch(parse->resultRelation, parse->rtable);

			if (target->rtekind == RTE_RELATION && target->relkind == RELKIND_RELATION &&
				!has_subclass(target->relid) && !has_superclass(target->relid))
				ps->count_update_target = target->relid;
		}
		if (ps->gate_open && !single_insert && !plain_select(parse) && !plain_aggregate(parse) &&
			(vexec_mode == VEXEC_MODE_AUTO || vexec_mode == VEXEC_MODE_FORCE))
		{
			partial_group_projections(parse, glob);
			vexec_infer_temporal_index_qual(parse, glob);
			vexec_defer_group_casts(parse);
			vexec_fold_filter_casts(parse, glob);
			vexec_pivot_groups(parse);
			vexec_adjacent_ranks(parse);
			if (vexec_enable_window && vexec_enable_agg)
				vexec_route_window_udfs(parse, glob);
			vexec_share_dimensions(parse);
			vexec_share_fact_measures(parse);
			vexec_share_aggregate_input(parse, glob);
			vexec_count_membership(parse);
			vexec_cascade_rollups(parse);
			vexec_filter_shared_cte(parse);
			vexec_route_aggregates(parse);
			vexec_merge_counts(parse, true);
			vexec_split_fact_join(parse);
			vexec_rewrite_correlated(parse);
			vexec_rewrite_scalar_aggregates(parse);
			if (glob->parallelModeOK)
				vexec_batch_membership(parse);
			vexec_rewrite_membership(parse);
			vexec_filter_bridge(parse, ps, glob);
			vexec_transfer_predicates(parse);
			vexec_hoist_invariants(parse);
			vexec_share_filter_expressions(parse);
			if (vexec_join_feedback && ps->mode == VEXEC_MODE_AUTO && !glob->boundParams)
				vexec_feedback_plan(parse, ps);
		}
		ps->layout = vexec_layout_config();
		if (ps->gate_open)
			ps->statement = vexec_device_asked_token();
		vexec_planning_mark(ps);
		SetPlannerGlobalExtensionState(glob, planner_id, ps);
	}

	if (prev_planner_setup)
		prev_planner_setup(glob, parse, query_string, cursorOptions, tuple_fraction, es);
}

static void
vexec_planner_shutdown(PlannerGlobal *glob, Query *parse, const char *query_string,
					   PlannedStmt *pstmt)
{
	VexecPlanState *ps = planner_id >= 0 ? GetPlannerGlobalExtensionState(glob, planner_id) : NULL;
	int			nodes = -1;

	/*
	 * VecHashJoin's and VecSort's scan tuples, in the form ORCA's plans have
	 * them (join.c)
	 */
	if (ps != NULL && (ps->joins_built || ps->sorts_built))
		vexec_join_finish_plan(pstmt);
	if (ps != NULL)
		vexec_insert_finish_plan(pstmt);

	if (vexec_enable_adaptive_join && ps && ps->gate_open && ps->mode == VEXEC_MODE_AUTO)
		vexec_adaptive_finish_plan(parse, pstmt);

	if (vexec_enable_asof_join && ps && ps->gate_open &&
		(ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE))
		vexec_asof_finish_plan(glob, parse, pstmt);

	if (ps && ps->gate_open && (ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE))
		vexec_trajectory_finish_plan(glob, parse, pstmt);

	if (ps && ps->gate_open && parse->commandType == CMD_SELECT)
		vexec_foreign_finish_plan(glob, parse, pstmt, ps);

	if (vexec_debug_check_plans || vexec_debug_require_vector)
		nodes = vexec_check_plan(pstmt, ps ? ps->mode : VEXEC_MODE_OFF);

	if (ps && ps->bridge_key)
		vexec_bridge_finish_plan(pstmt, ps);
	if (ps && ps->feedback_key)
		pstmt->extension_state = lappend(pstmt->extension_state,
										 makeDefElem("vexec_feedback",
													 (Node *) makeString(psprintf(UINT64_FORMAT, ps->feedback_key)), -1));
	if (ps != NULL && ps->record)
		pstmt->extension_state = lappend(pstmt->extension_state,
										 makeDefElem("vexec", vexec_reasons_node(ps), -1));
	/* OT6: the planning's summary, for pg_otel_probe's span, in every mode */
	if (ps != NULL)
		pstmt->extension_state = lappend(pstmt->extension_state,
										 makeDefElem("vexec_summary", vexec_summary_node(ps), -1));

	if (vexec_debug_require_vector && ps != NULL && ps->gate_open &&
		(ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE) &&
		ps->npossible > 0 && nodes == 0)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("the plan has no vector node"),
				 errdetail("vexec.debug_require_vector is on."),
				 errhint("EXPLAIN (VEXEC) shows each vector alternative, and why it was not taken.")));

	if (prev_planner_shutdown)
		prev_planner_shutdown(glob, parse, query_string, pstmt);
}

/* The attribute numbers a relation's scan needs: its quals' and its target's. */
static Bitmapset *
needed_attrs(RelOptInfo *rel)
{
	Bitmapset  *attrs = NULL;
	ListCell   *lc;

	pull_varattnos((Node *) rel->reltarget->exprs, rel->relid, &attrs);
	foreach(lc, rel->baserestrictinfo)
		pull_varattnos((Node *) ((RestrictInfo *) lfirst(lc))->clause, rel->relid, &attrs);
	return attrs;
}

/*
 * VC1: a registered source's estimate of what the scan reads -- the needed
 * attributes' bytes in what the quals leave once the source prunes by them
 * -- which the cost model takes in place of the relation's pages (cost.c).
 * The spec is the one begin_scan() would give (exec/vecscan.c): the
 * attributes in order, the TIDs where ctid is read, the restrictions that
 * may prune -- over the relation's own columns alone, with no parameter,
 * subplan or volatile function -- and a batch's rows.  -1 where the source
 * gives no estimate.
 */
static bool
estimate_prunable_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, Param) || IsA(node, SubPlan) || IsA(node, AlternativeSubPlan))
		return true;
	return expression_tree_walker(node, estimate_prunable_walker, context);
}

/*
 * A source's estimate of a scan of the needed attributes (VC1): the rows
 * its pruning leaves and their columns' bytes, and from minor version 3
 * (estimate_ex(), VC13) the units a serial scan reads and whether
 * aggregate() answers them; -1 for what the source does not give.
 */
static void
source_estimate(RelOptInfo *rel, Relation relation, const VexecSourceRoutine *src, Bitmapset *attrs,
				VexecSourceEstimate *est)
{
	VexecSourceSpec spec;
	TupleDesc	desc = RelationGetDescr(relation);
	AttrNumber *attnums = palloc(sizeof(AttrNumber) * Max(desc->natts, 1));
	bool		whole_row = false;
	bool		need_tid = false;
	List	   *quals = NIL;
	int			n = 0;
	int			i = -1;
	ListCell   *lc;

	while ((i = bms_next_member(attrs, i)) >= 0)
	{
		AttrNumber	attno = i + FirstLowInvalidHeapAttributeNumber;

		if (attno == 0)
			whole_row = true;
		else if (attno == SelfItemPointerAttributeNumber)
			need_tid = true;
		else if (attno > 0)
			attnums[n++] = attno;
	}
	if (whole_row)
	{
		n = 0;
		for (i = 0; i < desc->natts; i++)
			if (!TupleDescAttr(desc, i)->attisdropped)
				attnums[n++] = i + 1;
	}
	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst(lc);

		if (bms_is_subset(rinfo->clause_relids, rel->relids) &&
			!estimate_prunable_walker((Node *) rinfo->clause, NULL) &&
			!contain_volatile_functions((Node *) rinfo->clause))
			quals = lappend(quals, rinfo->clause);
	}

	memset(&spec, 0, sizeof(spec));
	spec.size = sizeof(VexecSourceSpec);
	spec.ncolumns = n;
	spec.attnums = attnums;
	spec.layouts = NULL;
	spec.quals = quals;
	if (src->minor >= (quals ? 26 : 25) &&
		list_length(rel->baserestrictinfo) == list_length(quals) + 1)
		vexec_source_param(&spec, src->minor, rel->baserestrictinfo, rel->relids, NULL);
	spec.max_rows = vexec_batch_rows;
	spec.flags = need_tid ? VEXEC_SRC_TIDS : 0;
	memset(est, 0, sizeof(*est));
	est->size = sizeof(*est);
	est->rows = -1;
	est->bytes = -1;
	if (VEXEC_SOURCE_HAS(src, estimate_ex))
		src->estimate_ex(relation, ActiveSnapshotSet() ? GetActiveSnapshot() : NULL, &spec, est);
	else
		src->estimate(relation, ActiveSnapshotSet() ? GetActiveSnapshot() : NULL, &spec,
					  &est->rows, &est->bytes);
	/* Unsent restrictions must still be evaluated by the scan. */
	if (list_length(quals) != list_length(rel->baserestrictinfo))
		est->flags &= ~VEXEC_EST_COUNT_QUALS;
}

/* Estimate group diversity without summing repeated keys across units. */
double
vexec_scan_unit_distinct(PlannerInfo *root, RelOptInfo *rel, AttrNumber attno)
{
	Relation	relation = table_open(planner_rt_fetch(rel->relid, root)->relid, NoLock);
	const char *how;
	const VexecSourceRoutine *src = vexec_source_for(relation, &how);
	VexecSourceEstimate est = {0};

	if (src && src->minor >= 22 && VEXEC_SOURCE_HAS(src, estimate_ex))
	{
		Bitmapset  *attrs = bms_make_singleton(attno - FirstLowInvalidHeapAttributeNumber);

		source_estimate(rel, relation, src, attrs, &est);
		bms_free(attrs);
	}
	table_close(relation, NoLock);
	return est.max_unit_distinct;
}

/* Cost one index candidate fetched through a registered table source. */
Cost
vexec_index_fetch_cost(PlannerInfo *root, RelOptInfo *rel, Bitmapset *attrs)
{
	Relation relation = table_open(planner_rt_fetch(rel->relid, root)->relid, NoLock);
	const char *how;
	const VexecSourceRoutine *src = vexec_source_for(relation, &how);
	VexecSourceEstimate est = {0};

	if (src && VEXEC_SOURCE_HAS(src, estimate_ex))
		source_estimate(rel, relation, src, attrs, &est);
	table_close(relation, NoLock);
	return Max(est.fetch, 0);
}

/*
 * F21 (§3.38): the share of the scan's granules the condition cache leaves
 * it -- by the relation's figures under its quals' order-free key: the
 * granules scans of the quals saw whole, and of those the ones found none
 * true (vexec_condcache_tally_get()) -- taken off the source's estimate of
 * the rows and bytes the scan reads, which its costs and its workers are
 * priced by: a statement whose quals' granules are nearly all known false
 * plans the few left without workers.  ClickBench's Q19 at 100M rows, a
 * point read, started 16 workers for the granules the cache left it, 11 ms
 * where one process took 3.7.  Only where the cache leaves half the granules
 * or fewer, and where the scans saw about as many granules as the estimate
 * holds -- a granule taken as CACHE_GRANULE_ROWS rows -- so that a table
 * grown or merged since is priced as before -- by the rows of the granules
 * seen where the scans counted them, a device's search of a unit counting
 * none; a statement's first plan has none.
 */
#define CACHE_GRANULE_ROWS	8192.0

static void
cache_left(RelOptInfo *rel, Oid relid, VexecSourceEstimate *est)
{
	List	   *quals = NIL;
	uint64		tkey[2];
	uint64		seen;
	uint64		none;
	uint64		rows;
	double		left;
	ListCell   *lc;

	if (!vexec_condcache_planning || !vexec_condcache_enabled() || est->rows <= 0)
		return;
	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

		if (!rinfo->pseudoconstant)
			quals = lappend(quals, rinfo->clause);
	}
	if (!vexec_condcache_tally_key(quals, rel->relid, tkey) ||
		!vexec_condcache_tally_get(relid, tkey, &seen, &none, &rows))
		return;
	/* the granules seen as many rows as the estimate's, by their rows where counted */
	if (rows > 0 ? ((double) rows < 0.5 * est->rows || (double) rows > 2.0 * est->rows) :
		((double) seen < 0.5 * est->rows / CACHE_GRANULE_ROWS ||
		 (double) seen > 2.0 * est->rows / CACHE_GRANULE_ROWS + 64))
		return;
	left = 1.0 - (double) Min(none, seen) / (double) seen;
	if (left > 0.5)
		return;
	est->rows = Max(est->rows * left, 1.0);
	if (est->bytes > 0)
		est->bytes = Max(est->bytes * left, (double) BLCKSZ);
	if (est->raw > 0)
		est->raw *= left;		/* F28's bytes a row stay its own */
}

/*
 * VC4: the order a serial VecScan path's source would hand its rows in, as
 * the relation's units are now (vexec_source.h's ordering(), minor 4): its
 * attributes, up to max, into attnums, and how many; 0 for a source with
 * none.
 */
int
vexec_scan_path_ordering(PlannerInfo *root, Path *path, int max, AttrNumber *attnums)
{
	RelOptInfo *rel = path->parent;
	Relation	relation;
	const VexecSourceRoutine *src;
	const char *how;
	int			k = 0;

	if (!vexec_is_scan_path(path) || path->parallel_aware || path->param_info != NULL ||
		rel->reloptkind != RELOPT_BASEREL || rel->rtekind != RTE_RELATION)
		return 0;
	relation = table_open(planner_rt_fetch(rel->relid, root)->relid, NoLock);
	src = vexec_source_for(relation, &how);
	if (src != NULL && VEXEC_SOURCE_HAS(src, ordering))
		k = src->ordering(relation, NULL, max, attnums);
	table_close(relation, NoLock);
	return Max(k, 0);
}

/*
 * A system column the scan cannot give: VecScan gives ctid, from each row's
 * TID, and tableoid; xmin and its kind are heap's tuple header.
 */
static bool
reads_other_system_column(Bitmapset *attrs)
{
	int			i = -1;

	while ((i = bms_next_member(attrs, i)) >= 0)
	{
		AttrNumber	attno = i + FirstLowInvalidHeapAttributeNumber;

		if (attno < 0 && attno != SelfItemPointerAttributeNumber &&
			attno != TableOidAttributeNumber)
			return true;
	}
	return false;
}

/* Give each aggregate branch its own physical projection and source estimate. */
Path *
vexec_branch_scan(PlannerInfo *root, Path *path, PathTarget *branch)
{
	RelOptInfo *rel = path->parent;
	PathTarget *target;
	Bitmapset  *attrs = NULL;
	Relation	relation;
	const VexecSourceRoutine *src;
	const char *how;
	VexecSourceEstimate est = {.rows = -1, .bytes = -1};
	VexecSteps	quals = {0};
	VexecSteps	steps = {0};
	VexecCost	cost;
	Path	   *row;
	Path	   *scan;
	ListCell   *lc;

	if (!vexec_is_scan_path(path) || path->param_info ||
		rel->reloptkind != RELOPT_BASEREL || rel->rtekind != RTE_RELATION)
		return path;
	pull_varattnos((Node *) branch->exprs, rel->relid, &attrs);
	if (bms_is_member(-FirstLowInvalidHeapAttributeNumber, attrs))
		return path;
	target = create_empty_pathtarget();
	foreach(lc, path->pathtarget->exprs)
	{
		Var		   *v = lfirst(lc);

		if (!IsA(v, Var) || v->varno != rel->relid || v->varlevelsup || v->varattno <= 0)
			return path;
		if (bms_is_member(v->varattno - FirstLowInvalidHeapAttributeNumber, attrs))
			add_column_to_pathtarget(target, (Expr *) v,
									 get_pathtarget_sortgroupref(path->pathtarget, foreach_current_index(lc)));
	}
	if (target->exprs == NIL || list_length(target->exprs) == list_length(path->pathtarget->exprs))
		return path;
	foreach(lc, rel->baserestrictinfo)
		pull_varattnos((Node *) ((RestrictInfo *) lfirst(lc))->clause, rel->relid, &attrs);
	relation = table_open(planner_rt_fetch(rel->relid, root)->relid, NoLock);
	src = vexec_source_for(relation, &how);
	if (src && (VEXEC_SOURCE_HAS(src, estimate) || VEXEC_SOURCE_HAS(src, estimate_ex)))
		source_estimate(rel, relation, src, attrs, &est);
	table_close(relation, NoLock);
	if (est.bytes < 0)
		return path;
	set_pathtarget_cost_width(root, target);
	vexec_oracle_exprs(root, rel->baserestrictinfo, &quals);
	vexec_oracle_exprs(root, target->exprs, &steps);
	row = create_seqscan_path(root, rel, NULL, path->parallel_workers);
	vexec_cost_scan(root, rel, row, &quals, &steps, bms_num_members(attrs),
					list_length(target->exprs), est.rows, est.bytes, &cost);
	scan = vexec_scan_path(root, rel, row, &cost, quals.lazy != 0);
	scan->pathtarget = target;
	return scan;
}

/* The compressed pages of both branches were priced by the scans. Fixed
 * columns read twice also have to be decoded twice, even when their physical
 * representation is a handful of RLE runs. Price the extra materialization
 * on source rows before the quals, shared by the scan participants. */
Cost
vexec_branch_decode_cost(PlannerInfo *root, Path *scan, PathTarget *left, PathTarget *right)
{
	RelOptInfo *rel = scan->parent;
	Bitmapset  *lcols = NULL;
	Bitmapset  *rcols = NULL;
	Bitmapset  *both;
	Relation	relation;
	const VexecSourceRoutine *src;
	const char *how;
	VexecSourceEstimate est = {.rows = -1, .bytes = -1};
	int			words = 0;
	int			i = -1;
	ListCell   *lc;

	if (!vexec_is_scan_path(scan) || rel->reloptkind != RELOPT_BASEREL || rel->rtekind != RTE_RELATION)
		return 0;
	pull_varattnos((Node *) left->exprs, rel->relid, &lcols);
	pull_varattnos((Node *) right->exprs, rel->relid, &rcols);
	both = bms_intersect(lcols, rcols);
	foreach(lc, rel->baserestrictinfo)
		pull_varattnos((Node *) lfirst_node(RestrictInfo, lc)->clause, rel->relid, &both);
	relation = table_open(planner_rt_fetch(rel->relid, root)->relid, NoLock);
	src = vexec_source_for(relation, &how);
	if (src && VEXEC_SOURCE_HAS(src, estimate_ex))
	{
		while ((i = bms_next_member(both, i)) >= 0)
		{
			int			att = i + FirstLowInvalidHeapAttributeNumber;

			if (att > 0 && att <= RelationGetDescr(relation)->natts)
			{
				int			len = TupleDescAttr(RelationGetDescr(relation), att - 1)->attlen;

				if (len > 0)
					words += (len + sizeof(Datum) - 1) / sizeof(Datum);
			}
		}
		if (words)
			source_estimate(rel, relation, src, both, &est);
	}
	table_close(relation, NoLock);
	return est.bytes > 0 && est.rows > 0 ?
		cpu_operator_cost * words * est.rows / vexec_parallel_divisor(scan) : 0;
}

/*
 * H6's late columns, priced (plan/sort.c): the cost of a VecScan path that
 * reads only the sort keys' columns, its quals' and each row's TID, as a
 * bounded VecSort over it makes it read (vexec_sort_make_late()) -- the
 * same scan, of as many workers, with the source's estimate of those
 * columns' bytes -- and in *fetch what the source prices a fetch by TID of
 * the columns read late at (VexecSourceEstimate.fetch, minor 4, VC16), or 0
 * where it does not; in *threads the threads of its own such a fetch reads
 * them on (fetch_threads, minor 14), or 0.  False where the path is no
 * VecScan of a base
 * relation, or no column of its target would be read late: every entry
 * that is no key must be a Var of the relation, and one at least a column
 * of its own.
 */
bool
vexec_late_scan_cost(PlannerInfo *root, Path *path, List *keys, VexecCost *cost, Cost *fetch, double *threads)
{
	RelOptInfo *rel = path->parent;
	Bitmapset  *attrs = NULL;
	Bitmapset  *late = NULL;
	Relation	relation;
	const VexecSourceRoutine *src;
	const char *how;
	VexecSourceEstimate est = {.rows = -1, .bytes = -1};
	VexecSteps	quals;
	VexecSteps	target;
	Path	   *rowpath;
	bool		any_late = false;
	ListCell   *lc;

	*fetch = 0;
	*threads = 0;
	if (!vexec_is_scan_path(path) || path->param_info != NULL ||
		rel->reloptkind != RELOPT_BASEREL || rel->rtekind != RTE_RELATION)
		return false;
	foreach(lc, path->pathtarget->exprs)
	{
		Var		   *v = lfirst(lc);

		if (list_member(keys, v))
			continue;
		if (!IsA(v, Var) || v->varno != rel->relid || v->varlevelsup != 0 || v->varattno == 0)
			return false;
		if (v->varattno > 0)
		{
			any_late = true;
			late = bms_add_member(late, v->varattno - FirstLowInvalidHeapAttributeNumber);
		}
	}
	if (!any_late)
		return false;

	pull_varattnos((Node *) keys, rel->relid, &attrs);
	foreach(lc, rel->baserestrictinfo)
		pull_varattnos((Node *) ((RestrictInfo *) lfirst(lc))->clause, rel->relid, &attrs);
	attrs = bms_add_member(attrs, SelfItemPointerAttributeNumber - FirstLowInvalidHeapAttributeNumber);

	relation = table_open(planner_rt_fetch(rel->relid, root)->relid, NoLock);
	src = vexec_source_for(relation, &how);
	if (src != NULL && VEXEC_SOURCE_HAS(src, estimate))
		source_estimate(rel, relation, src, attrs, &est);
	/* VC16: a fetch of the late columns alone, where the source prices one */
	if (src != NULL && VEXEC_SOURCE_HAS(src, estimate_ex) && VEXEC_SOURCE_HAS(src, fetch_columns))
	{
		VexecSourceEstimate fest;

		source_estimate(rel, relation, src, late, &fest);
		*fetch = Max(fest.fetch, 0);
		*threads = Max(fest.fetch_threads, 0);
	}
	table_close(relation, NoLock);

	memset(&quals, 0, sizeof(quals));
	memset(&target, 0, sizeof(target));
	vexec_oracle_exprs(root, rel->baserestrictinfo, &quals);
	vexec_oracle_exprs(root, keys, &target);
	rowpath = create_seqscan_path(root, rel, NULL, path->parallel_workers);
	vexec_cost_scan(root, rel, rowpath, &quals, &target, bms_num_members(attrs),
					list_length(keys) + 1, est.rows, est.bytes, cost);
	return true;
}

/*
 * W13 (§3.27): a VecScan path's twin whose units the device reads itself --
 * a parallel one's in one participant, the others handing up none, for a
 * bounded sort above whose participants fetch its rows' late columns
 * together (sort.c) -- reading the attributes `attrs` (pull_varattnos()'s
 * form, ctid among them for a scan of TIDs) and handing up `rows` rows of
 * ncols_out columns, width_out bytes, priced (cost.c,
 * vexec_cost_scan_device()), the one participant's read whole; or
 * NULL where the device may not read it so: vexec.gpu off or no device
 * serving, a source that hands no units -- or, for a scan of TIDs, no TIDs
 * of their rows (vexec_source.h's minor 9) -- an attribute of a type the
 * device does not hold, or a qual of no form its filter takes (W4).  The
 * node decides again as it begins (exec/vecscan.c).
 */
/* a qual's column, as the filter's program would number it: any attribute the units hold */
static int
units_filter_column(void *arg, AttrNumber attnum, Oid typid, Oid collid)
{
	(void) attnum;
	(void) typid;
	(void) collid;
	return (*(int *) arg)++;
}

Path *
vexec_scan_device_variant(PlannerInfo *root, Path *scan, Bitmapset *attrs, double rows, int ncols_out,
						  double width_out)
{
	RelOptInfo *rel = scan->parent;
	RangeTblEntry *rte;
	Relation	relation;
	const VexecSourceRoutine *src;
	const char *how;
	bool		ok;
	bool		tids;
	double		bytes = 0;
	double		per_byte = 1.0;
	VexecCost	cost;
	int			i = -1;

	if (vexec_gpu == VEXEC_GPU_OFF || !vexec_enable_gpu_scan || !vexec_is_scan_path(scan) ||
		scan->param_info != NULL || rel->reloptkind != RELOPT_BASEREL ||
		rel->rtekind != RTE_RELATION || rows > (double) (1 << 20) || vexec_device_ready() == NULL)
		return NULL;
	if (rel->baserestrictinfo != NIL)
	{
		int			counter = 0;
		Size		len;
		const char *why;

		if (vexec_devfilter_build(rel->baserestrictinfo, rel->relid, units_filter_column, &counter, &len,
								  &why) == NULL)
			return NULL;
	}
	tids = bms_is_member(SelfItemPointerAttributeNumber - FirstLowInvalidHeapAttributeNumber, attrs);
	rte = planner_rt_fetch(rel->relid, root);
	relation = table_open(rte->relid, NoLock);
	src = vexec_source_for(relation, &how);
	ok = src != NULL && VEXEC_SOURCE_HAS(src, next_unit) && VEXEC_SOURCE_HAS(src, read_unit) &&
		(!tids || VEXEC_SOURCE_HAS(src, unit_tids));
	while (ok && (i = bms_next_member(attrs, i)) >= 0)
	{
		AttrNumber	a = i + FirstLowInvalidHeapAttributeNumber;
		Form_pg_attribute att;
		VexecType  *type;
		int16		scale;

		if (a == SelfItemPointerAttributeNumber)
			continue;
		if (a <= 0)
		{
			ok = false;			/* a whole row, or another system column */
			break;
		}
		att = TupleDescAttr(RelationGetDescr(relation), a - 1);
		type = vexec_type_make(att->atttypid, att->atttypmod, att->attcollation);
		ok = vexec_dev_type_of(type, &scale) != VEXEC_DEV_NONE;
	}
	table_close(relation, NoLock);
	if (!ok || !vexec_units_bytes(root, rel, attrs, &bytes, &per_byte))
		return NULL;
	vexec_cost_scan_device(root, rel, bytes * per_byte, rows, ncols_out, width_out, &cost);
	return vexec_scan_device_path(scan, &cost, rows);
}

/* Wide varlena values that cannot reference heap pages are copied into
 * the batch. Charge the transferred cache lines as well as the Datum
 * transposition already included by vexec_cost_scan(). */
static Cost
heap_copy_cost(Relation relation, Bitmapset *attrs)
{
	Cost cost = 0;
	int member = -1;

	while ((member = bms_next_member(attrs, member)) >= 0)
	{
		AttrNumber attno = member + FirstLowInvalidHeapAttributeNumber;
		Form_pg_attribute att;
		VexecType *type;
		int width;

		if (attno <= 0)
			continue;
		att = TupleDescAttr(RelationGetDescr(relation), attno - 1);
		if (att->attlen != -1)
			continue;
		type = vexec_type_make(att->atttypid, att->atttypmod, att->attcollation);
		if (type->tclass != VEXEC_TC_VARLENA || type->short_ok)
			continue;
		width = get_attavgwidth(RelationGetRelid(relation), attno);
		cost += vexec_convert_cost * Max(0, width - (int) sizeof(Datum)) / PG_CACHE_LINE_SIZE;
	}
	return cost;
}

/* Restrict expression-based worker sizing to plain aggregates of one heap
 * input with actual argument work. A plain Var/count/bitmap keeps the previous rule.
 * Reuse the configured rows-per-worker budget and vector cost factors;
 * account for filtered output rows and leave source pruning rules alone. */
static int
aggregate_workers(PlannerInfo *root, RelOptInfo *rel, int workers)
{
	List *nodes;
	List *args = NIL;
	List *seen = NIL;
	ListCell *lc;
	VexecSteps steps = {0};
	QualCost expr_cost;
	Cost per_row;
	double work;
	double weight;

	if (!vexec_enable_operator_parallelism || workers <= 0 ||
		vexec_scan_rows_per_worker <= 0 || rel->rel_parallel_workers >= 0 ||
		!root->parse->hasAggs || root->parse->groupClause || root->parse->groupingSets ||
		root->parse->hasWindowFuncs || root->parse->hasSubLinks ||
		list_length(root->parse->jointree->fromlist) != 1 ||
		!IsA(linitial(root->parse->jointree->fromlist), RangeTblRef) ||
		((RangeTblRef *) linitial(root->parse->jointree->fromlist))->rtindex != rel->relid)
		return workers;
	nodes = pull_var_clause((Node *) root->processed_tlist, PVC_INCLUDE_AGGREGATES);
	foreach(lc, nodes)
	{
		Aggref *agg = lfirst(lc);

		if (!IsA(agg, Aggref) || list_member(seen, agg))
			continue;
		if (agg->agglevelsup || agg->aggorder || agg->aggdistinct)
			continue;
		seen = lappend(seen, agg);
		args = list_concat(args, list_copy(agg->args));
		if (agg->aggfilter)
			args = lappend(args, agg->aggfilter);
	}
	vexec_oracle_exprs(root, args, &steps);
	if (steps.refusal || !(steps.kernel || steps.fallback || steps.declared || steps.lazy))
		return workers;
	cost_qual_eval(&expr_cost, args, root);
	per_row = expr_cost.per_tuple - Min(steps.kernel_cost, expr_cost.per_tuple) *
		(1 - vexec_cpu_operator_factor);
	work = per_row * rel->rows;
	/* Baseline scan work supplies a dimensionless row-equivalent weight.
	 * With zero cost settings the old rule remains authoritative. */
	if (cpu_tuple_cost <= 0 || vexec_cpu_tuple_factor <= 0 || rel->tuples <= 0)
		return workers;
	weight = 1 + Max(work, 0) / (cpu_tuple_cost * vexec_cpu_tuple_factor * rel->tuples);
	return Max(workers, (int) Min(floor(rel->tuples * weight / vexec_scan_rows_per_worker),
								(double) max_parallel_workers_per_gather));
}

/* An exact decimal spelling identifies at most one tuple on a unique
 * integer key. Offer the corresponding B-tree probe at core's cost.
 * Keep the LIKE as a recheck, including its cast and permission checks. */
static void
integer_like_probe(PlannerInfo *root, RelOptInfo *rel)
{
	RestrictInfo *ri = linitial_node(RestrictInfo, rel->baserestrictinfo);
	Expr	   *arg;
	void	   *extra;
	VexecIntegerLike *p;
	Var		   *var;
	ListCell   *lc;

	if (ri->pseudoconstant || ri->security_level || !IsA(ri->clause, OpExpr) ||
		((OpExpr *) ri->clause)->opno != OID_TEXT_LIKE_OP ||
		!vexec_integer_like(ri->clause, &arg, &extra) || !IsA(arg, Var))
		return;
	p = extra;
	var = (Var *) arg;
	if (!p->exact || p->negate || p->nranges != 1 ||
		var->varno != rel->relid || var->varattno <= 0 ||
		var->varlevelsup || var->varnullingrels)
		return;

	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *idx = lfirst_node(IndexOptInfo, lc);
		Oid			type = var->vartype;
		Oid			eq, fn;
		int64		value;
		Datum		datum;
		int16		len;
		bool		byval;
		Const	   *bound;
		Expr	   *clause;
		IndexClause *ic;
		IndexPath  *ip;

		if (idx->relam != BTREE_AM_OID || !idx->amhasgettuple || idx->indpred ||
			!idx->unique || !idx->immediate || idx->nkeycolumns != 1 ||
			idx->indexkeys[0] != var->varattno || idx->opcintype[0] != type ||
			idx->opfamily[0] != INTEGER_BTREE_FAM_OID)
			continue;
		eq = get_opfamily_member(INTEGER_BTREE_FAM_OID, type, type, BTEqualStrategyNumber);
		fn = get_opcode(eq);
		if (!OidIsValid(fn) || !vexec_kernel_permitted(fn) ||
			object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
			return;
		/* The parser rejects -0. Subtract before casting for INT64_MIN. */
		value = p->negative ? -(int64) (p->low[0] - 1) - 1 : (int64) p->low[0];
		datum = type == INT2OID ? Int16GetDatum((int16) value) :
			type == INT4OID ? Int32GetDatum((int32) value) : Int64GetDatum(value);
		get_typlenbyval(type, &len, &byval);
		bound = makeConst(type, -1, InvalidOid, len, datum, false, byval);
		clause = make_opclause(eq, BOOLOID, false, arg, (Expr *) bound, InvalidOid, InvalidOid);
		ic = makeNode(IndexClause);
		ic->rinfo = ri;
		ic->indexquals = list_make1(make_simple_restrictinfo(root, clause));
		ic->lossy = true;
		ic->indexcol = 0;
		ip = create_index_path(root, idx, list_make1(ic), NIL, NIL, NIL,
							   ForwardScanDirection, false, NULL, 1.0, false);
		if (!ip->path.disabled_nodes)
			add_path(rel, &ip->path);
	}
}

/*
 * A table's sequential scan, and its vector alternative (§3.3.3, Scans):
 * for a base relation or an appendrel child that is a table, whose access
 * method has a source or the slot path.  A partitioned parent gets none:
 * its paths are rebuilt from its children's, which get theirs.  In auto
 * and force mode the VecScan path is added; in explain mode, and for
 * EXPLAIN (VEXEC), it is recorded with its cost or its refusal.
 */
static void
consider_scan(PlannerInfo *root, RelOptInfo *rel, Index rti, RangeTblEntry *rte,
			  VexecPlanState *ps)
{
	VexecAlt   *alt = NULL;
	Relation	relation;
	const VexecSourceRoutine *src;
	const char *how;
	VexecSteps	quals;
	VexecSteps	target;
	Path	   *rowpath;
	VexecCost	cost;
	Cost		copy_cost = 0;
	VexecSourceEstimate est = {.rows = -1, .bytes = -1};
	double		unsampled_rows = -1;
	Bitmapset  *attrs;
	Relids		required_outer;
	bool		add = ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE;
	const char *refusal = NULL;
	List	   *bitmap_paths = NIL;
	ListCell   *lc;

	/* Foreign scans retain their FDW paths until local work is known. */
	if (rte->rtekind != RTE_RELATION || rte->inh || rte->relkind == RELKIND_FOREIGN_TABLE)
		return;					/* not a table's own scan */
	if (rel->reloptkind != RELOPT_BASEREL && rel->reloptkind != RELOPT_OTHER_MEMBER_REL)
		return;
	if (IS_DUMMY_REL(rel))
		return;					/* proved empty: nothing to scan */
	/* Point reads retain their native index in auto and force. For a plain
	 * SELECT there is no batch work to recover: do not open its table and
	 * compile/cost sequential and bitmap alternatives on every SPI probe.
	 * EXPLAIN (VEXEC) still records the complete alternatives. */
	if ((ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE) &&
		!ps->record && !root->parse->hasTargetSRFs && plain_select(root->parse))
		foreach(lc, rel->pathlist)
		{
			Path *path = lfirst(lc);

			if (IsA(path, IndexPath) && path->rows <= 1 &&
				((IndexPath *) path)->indexclauses != NIL)
				return;
		}

	if (ps->record)
		alt = vexec_alt_record(ps, "VecScan", vexec_relids_names(root, rel->relids), root, NULL);
	if (alt == NULL && !add)
		return;

	/* A highly selective heap driver can distribute index probes among
	 * workers even when the heap is too small for a partial SeqScan.
	 * A serial VecScan may win on its own filter cost, yet gather all
	 * surviving keys in one batch and lose that parallel join work.
	 * Keep the streaming index driver when only a few keys are expected,
	 * but enough to give each participant a key to probe.
	 * Limit this choice to smaller joins: changing base scan costs during
	 * genetic join search can change the order of all the other joins. */
	if (ps->mode == VEXEC_MODE_AUTO && rel->partial_pathlist &&
		rel->reloptkind == RELOPT_BASEREL &&
		rel->rows <= 32 && rel->rows <= rel->tuples / 1024 &&
		(rel->has_eclass_joins || rel->joininfo) &&
		(!enable_geqo || bms_num_members(root->all_baserels) < geqo_threshold) &&
		rte->relkind == RELKIND_RELATION &&
		get_rel_relam(rte->relid) == HEAP_TABLE_AM_OID &&
		compute_parallel_worker(rel, rel->pages, -1, max_parallel_workers_per_gather) == 0)
	{
		foreach(lc, rel->partial_pathlist)
		{
			Path *partial = lfirst(lc);

			if (IsA(partial, IndexPath) && partial->parallel_aware &&
				rel->rows >= partial->parallel_workers + (parallel_leader_participation ? 1 : 0))
			{
				const GpCoreApi *core = vexec_gp_core();

				if (core && !core->is_single_node())
					break;
				vexec_alt_refuse(ps, alt, "a selective join driver with a streaming partial index path");
				return;
			}
		}
	}

	if (rte->relkind != RELKIND_RELATION && rte->relkind != RELKIND_MATVIEW)
		refusal = "not a table";
	else if (rte->tablesample != NULL)
		refusal = "TABLESAMPLE";
	else if (root->rowMarks != NIL)
		refusal = "row marks at its query level: FOR UPDATE or FOR SHARE";
	else if (ps->mode != VEXEC_MODE_FORCE && rel->tuples < vexec_min_rows)
		refusal = psprintf("%.0f rows, fewer than vexec.min_rows", rel->tuples);
	if (refusal != NULL)
	{
		vexec_alt_refuse(ps, alt, refusal);
		return;
	}
	attrs = needed_attrs(rel);
	if (reads_other_system_column(attrs))
	{
		vexec_alt_refuse(ps, alt, "a system column other than ctid and tableoid");
		return;
	}

	memset(&quals, 0, sizeof(quals));
	memset(&target, 0, sizeof(target));
	vexec_oracle_exprs(root, rel->baserestrictinfo, &quals);
	vexec_oracle_exprs(root, rel->reltarget->exprs, &target);
	if (quals.refusal || target.refusal)
	{
		vexec_alt_refuse(ps, alt, quals.refusal ? quals.refusal : target.refusal);
		return;
	}

	relation = table_open(rte->relid, NoLock);
	src = vexec_source_for(relation, &how);
	if (src == NULL && relation->rd_tableam == NULL)
	{
		table_close(relation, NoLock);
		vexec_alt_refuse(ps, alt, how);
		return;
	}
	if (src == NULL && vexec_heap_page_reader && vexec_heap_reader_possible(relation))
	{
		how = "heap's pages";
		copy_cost = heap_copy_cost(relation, attrs);
	}
	if (src != NULL && VEXEC_SOURCE_HAS(src, estimate))
	{
		source_estimate(rel, relation, src, attrs, &est);
		cache_left(rel, rte->relid, &est);	/* F21 */
		if (relation->rd_rel->reltuples < 0)
			unsampled_rows = est.rows;
	}
	table_close(relation, NoLock);

	/*
	 * H9: beside each of the relation's bitmap heap paths, a
	 * VecBitmapHeapScan over the same bitmap, parameterized as it is -- not
	 * a parallel one, whose shared iterator stays PostgreSQL's.  Made before
	 * force mode empties the relation's paths.
	 */
	if (add && vexec_enable_bitmapscan)
	{
		foreach(lc, rel->pathlist)
		{
			Path	   *bp = lfirst(lc);
			BitmapHeapPath *bitmap = NULL;

			if (IsA(bp, BitmapHeapPath) && !bp->parallel_aware)
				bitmap = (BitmapHeapPath *) bp;
			else if (IsA(bp, IndexPath) && !bp->parallel_aware &&
					 PATH_REQ_OUTER(bp) == NULL && (rel->pgs_mask & PGS_BITMAPSCAN))
			{
				IndexPath *ip = (IndexPath *) bp;

				/* A selective IndexScan can dominate core's BitmapHeapPath
				 * before this hook. Keep its indexed access as a vector bitmap
				 * alternative before force removes ordinary scans. Ordering-only
				 * and nearest-neighbour paths are not bitmap restrictions. New
				 * paths are unparameterized (one scan); parameterized bitmap
				 * paths retain core's loop-count costing through the case above.
				 * IndexPaths remain alive when add_path prunes their row paths,
				 * precisely because bitmap paths can reference them. */
				if (ip->indexinfo->amhasgetbitmap && ip->indexclauses != NIL &&
					ip->indexorderbys == NIL)
					bitmap = create_bitmap_heap_path(root, rel, bp, NULL, 1.0, 0);
			}
			if (bitmap != NULL)
				bitmap_paths = lappend(bitmap_paths,
									   vexec_bitmapscan_path(root, rel, bitmap,
															 &quals, &target));
		}
	}

	/*
	 * The sequential scan's own gates.  A bitmap heap scan's are its own,
	 * which core's bitmap heap paths passed: they stand beside it as their
	 * twins stand, in force mode in their place.
	 */
	if (!vexec_enable_scan)
		refusal = "vexec.enable_scan is off";
	else if ((rel->pgs_mask & PGS_SEQSCAN) == 0)
		refusal = "sequential scans are disabled";
	if (refusal != NULL)
	{
		vexec_alt_refuse(ps, alt, refusal);
		if (bitmap_paths != NIL)
		{
			if (ps->mode == VEXEC_MODE_FORCE)
			{
				List	   *keep = NIL;

				foreach(lc, rel->pathlist)
					if (!IsA(lfirst(lc), BitmapHeapPath) || ((Path *) lfirst(lc))->parallel_aware)
						keep = lappend(keep, lfirst(lc));
				rel->pathlist = keep;
			}
			foreach(lc, bitmap_paths)
				add_path(rel, lfirst(lc));
			ps->npossible++;
		}
		return;
	}

	/*
	 * A relation with lateral references has only paths parameterized by
	 * them: a VecScan of it is rescanned for each outer row.
	 */
	required_outer = rel->lateral_relids;
	rowpath = create_seqscan_path(root, rel, required_outer, 0);
	vexec_cost_scan(root, rel, rowpath, &quals, &target,
					bms_num_members(attrs), list_length(rel->reltarget->exprs),
					est.rows, est.bytes, &cost);
	cost.total += copy_cost * rel->tuples;
	if (alt != NULL)
		vexec_alt_costed(ps, alt, &cost,
						 psprintf("source: %s; quals: %s, %s%s; target: %s, %s%s",
								  how,
								  count_of(quals.kernel, "kernel step", "kernel steps"),
								  count_of(quals.fallback, "fallback step", "fallback steps"),
								  declared_of(quals.declared),
								  count_of(target.kernel, "kernel step", "kernel steps"),
								  count_of(target.fallback, "fallback step", "fallback steps"),
								  declared_of(target.declared)));
	if (add)
	{
		Path	   *path = vexec_scan_path(root, rel, rowpath, &cost, quals.lazy != 0);
		bool		index_kept = false;

		/* VC13: a scan of no qual whose source's statistics answer its units */
		if ((est.flags & VEXEC_EST_AGG_EXACT) && rel->baserestrictinfo == NIL && required_outer == NULL)
			vexec_scan_path_set_answers(path, est.units, false);
		/* F36 (§3.38): the source can count rows satisfying all scan restrictions */
		else if ((est.flags & VEXEC_EST_COUNT_QUALS) && vexec_enable_count_under_quals &&
				 rel->baserestrictinfo != NIL && required_outer == NULL)
			vexec_scan_path_set_answers(path, est.units, true);

		/*
		 * Force mode: wherever the oracle accepts it, the vector scan is the
		 * relation's scan -- but for the paths an index orders by a distance
		 * (indexorderbys), a nearest-neighbour search's, which stay for cost
		 * to choose between them and a VecSort over the vector scan
		 * (plan/sort.c): a segment planning the search gp_core sends it keeps
		 * its HNSW, IVFFlat or GiST index.  Where one stays the plan may hold
		 * no vector node, and the vector scan is not counted possible
		 * (vexec.debug_require_vector). Parameterized index probes also stay:
		 * replacing them by full scans repeats both rows and computed keys.
		 * Unparameterized point probes also stay: building a bitmap and
		 * a batch for an estimated single tuple has no amortization. This
		 * is a costing exception, not a claim of uniqueness or an input bound.
		 */
		if (ps->mode == VEXEC_MODE_FORCE)
		{
			List	   *keep = NIL;

			foreach(lc, rel->pathlist)
				if (IsA(lfirst(lc), IndexPath) &&
					(((IndexPath *) lfirst(lc))->indexorderbys != NIL ||
					 PATH_REQ_OUTER((Path *) lfirst(lc)) != NULL ||
					 (((IndexPath *) lfirst(lc))->indexclauses != NIL &&
					  ((Path *) lfirst(lc))->rows <= 1)))
					keep = lappend(keep, lfirst(lc));
			rel->pathlist = keep;
			index_kept = keep != NIL;
		}
		/* kept aside for an ORDER BY's late columns, where add_path() drops it */
		if (rel->reloptkind == RELOPT_BASEREL && required_outer == NULL)
			vexec_sort_keep_scan(ps, path, unsampled_rows);
		add_path(rel, path);

		/*
		 * W13 (§3.27): the device's read of the relation's units, its quals
		 * the units' filter, where the rows they keep are few enough to come
		 * back over the bus: ClickBench's Q19, one row of ten million, took 18
		 * ms on 16 workers.  Not where the query aggregates: a VecAgg the
		 * device takes reads the units itself (agg.c, units_input()), the
		 * groups crossing the bus and not the rows
		 */
		if (rel->reloptkind == RELOPT_BASEREL && required_outer == NULL && !root->parse->hasAggs &&
			root->parse->groupClause == NIL && root->parse->groupingSets == NIL && !root->hasHavingQual)
		{
			Path	   *dpath = vexec_scan_device_variant(root, path, attrs, rowpath->rows,
														  list_length(rel->reltarget->exprs),
														  rel->reltarget->width);

			if (dpath != NULL)
				add_path(rel, dpath);
		}
		foreach(lc, bitmap_paths)
			add_path(rel, lfirst(lc));
		if (!index_kept)
			ps->npossible++;

		/*
		 * And a partial path, where the relation may be scanned in parallel
		 * (V4): a parallel-aware VecScan, of the workers
		 * create_plain_partial_paths() gives the parallel sequential scan
		 * (PG19:src/backend/optimizer/path/allpaths.c), for a Gather, a
		 * Gather Merge or a partial VecAgg above it -- or, for a source's
		 * relation, at least one a vexec.scan_rows_per_worker rows (below).
		 * In force mode it is the relation's only partial path, so that a
		 * plan the planner makes parallel -- as tests that force one ask --
		 * stays parallel.
		 */
		if (rel->consider_parallel && required_outer == NULL)
		{
			int			workers = compute_parallel_worker(rel, rel->pages, -1,
														  max_parallel_workers_per_gather);

			/*
			 * A source's pages are its compressed bytes (a column store's):
			 * PostgreSQL's log3 of them gives 10M rows of ClickBench's hits
			 * 6 workers in ch_table_engines' MergeTree, where heap's 7.2 GB
			 * get 7, and its aggregations and functions run on that many.
			 * ClickHouse reads a table on as many threads as it has, each
			 * at least merge_tree_min_rows_for_concurrent_read rows
			 * (163,840).  Where the source's estimate gives what its pruning
			 * leaves, both rules take it, its bytes' pages and its rows, in
			 * place of the relation's (VC13): a key's range of 81,920 rows of
			 * 10M ran 1.2 to 2.6 times as fast in one process as in 17, each
			 * paying its start of the engine (ch_table_engines.md §3,
			 * "Statistics, workers and null maps").  A parallel_workers
			 * reloption stays the relation's.
			 */
			if (src != NULL && est.bytes >= 0)
				workers = compute_parallel_worker(rel, ceil(est.bytes / BLCKSZ), -1,
												  max_parallel_workers_per_gather);
			if (src != NULL && vexec_scan_rows_per_worker > 0 && rel->rel_parallel_workers < 0)
			{
				double		rows = est.rows >= 0 ? est.rows : rel->tuples;
				double		weight = 1;

				/*
				 * F28 (§3.38): a row counted by the bytes its columns
				 * decode to, where the source tells them -- ClickBench's
				 * Q36, URLs of 82 granules at 100M rows, ran 70 ms on 4
				 * workers and 43 on 16, Q40's integers of as many rows a
				 * millisecond or two slower on 16 -- and no more
				 * participants than the units the source cuts the scan
				 * into (its minor 18): of Q36's 17, the 14 the key's
				 * units left without one read no row -- one worker at
				 * least, the path kept where there is one unit
				 */
				if (vexec_scan_row_bytes > 0 && est.raw > 0 && rows > 0)
					weight = Max(est.raw / rows / vexec_scan_row_bytes, 1.0);
				workers = Max(workers,
							  (int) Min(floor(rows * weight / vexec_scan_rows_per_worker),
										(double) max_parallel_workers_per_gather));
				if (vexec_scan_row_bytes > 0 && est.parallel_units >= 1)
					workers = Min(workers,
								  Max((int) est.parallel_units - (parallel_leader_participation ? 1 : 0), 1));
			}
			if (src == NULL && vexec_enable_operator_parallelism &&
				get_rel_relam(rte->relid) == HEAP_TABLE_AM_OID)
				workers = aggregate_workers(root, rel, workers);

			if (workers > 0)
			{
				Path	   *prowpath = create_seqscan_path(root, rel, NULL, workers);
				VexecCost	pcost;
				Path	   *ppath;

				vexec_cost_scan(root, rel, prowpath, &quals, &target,
								bms_num_members(attrs), list_length(rel->reltarget->exprs),
								est.rows, est.bytes, &pcost);
				pcost.total += copy_cost * rel->tuples / vexec_parallel_divisor(prowpath);
				if (ps->mode == VEXEC_MODE_FORCE)
					rel->partial_pathlist = NIL;
				ppath = vexec_scan_path(root, rel, prowpath, &pcost, quals.lazy != 0);
				if (rel->reloptkind == RELOPT_BASEREL)
					vexec_sort_keep_scan(ps, ppath, unsampled_rows);
				add_partial_path(rel, ppath);
			}
		}
		if (ps->mode == VEXEC_MODE_AUTO && !src && !required_outer &&
			rel->reloptkind == RELOPT_BASEREL && rel->indexlist &&
			list_length(rel->baserestrictinfo) == 1 &&
			root->parse->commandType == CMD_SELECT && !root->parse->hasRowSecurity)
			integer_like_probe(root, rel);
	}
}

static int
path_total_cmp(const ListCell *a, const ListCell *b)
{
	return compare_path_costs(lfirst(a), lfirst(b), TOTAL_COST);
}

/* Cost the table fetch in ordinary parameterized GiST paths too: a
 * parallel nested loop can probe either side of the same spatial join.
 * indextotalcost belongs to the index alone and is used by bitmap scans. */
static void
cost_gist_fetches(PlannerInfo *root, RelOptInfo *rel)
{
	ListCell *lc;
	bool changed = false;

	foreach(lc, rel->pathlist)
	{
		IndexPath *ip = lfirst(lc);
		Bitmapset *attrs;
		ListCell *ic;
		Cost fetch;

		if (!IsA(ip, IndexPath) || ip->path.pathtype != T_IndexScan ||
			!ip->path.param_info || ip->indexinfo->relam != GIST_AM_OID ||
			ip->indexclauses == NIL)
			continue;
		attrs = needed_attrs(rel);
		foreach(ic, ip->indexclauses)
		{
			IndexClause *clause = lfirst_node(IndexClause, ic);

			pull_varattnos((Node *) clause->rinfo->clause, rel->relid, &attrs);
		}
		fetch = vexec_index_fetch_cost(root, rel, attrs);
		if (fetch > 0)
		{
			ip->path.total_cost += clamp_row_est(ip->indexselectivity * rel->tuples) * fetch;
			changed = true;
		}
	}
	if (changed)
		list_sort(rel->pathlist, path_total_cmp);
}

/*
 * Core costs an AlternativeSubPlan using its first (correlated) choice.
 * At plan finalization a large scan can select the prebuilt hashed EXISTS
 * alternative instead. Account for that when the build pays off within
 * the estimated output rows, even before counting rows the scan rejects.
 */
static void
cost_hashed_exists(PlannerInfo *root, RelOptInfo *rel)
{
	const GpCoreApi *core;
	ListCell   *lc;
	double		probes = rel->rows;
	bool		changed = false;

	if (!root->hasAlternativeSubPlans || root->parse->hasRowSecurity ||
		rel->rows < 4096 || rel->indexlist || list_length(rel->pathlist) != 1 ||
		((Path *) linitial(rel->pathlist))->pathtype != T_SeqScan)
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	foreach(lc, rel->partial_pathlist)
	{
		Path	   *partial = lfirst(lc);

		if (partial->pathtype != T_SeqScan || partial->param_info)
			return;
		probes = Min(probes, partial->rows);
	}

	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		QualCost	cost;
		ListCell   *arg;
		bool		hashed = false;

		if (!is_orclause(rinfo->clause) || rinfo->security_level != 0)
			continue;
		cost_qual_eval_node(&cost, (Node *) rinfo, root);
		foreach(arg, castNode(BoolExpr, rinfo->clause)->args)
		{
			Node *node = lfirst(arg);
			AlternativeSubPlan *alts;
			SubPlan    *probe;
			SubPlan    *build;

			if (!IsA(node, AlternativeSubPlan))
				continue;
			alts = castNode(AlternativeSubPlan, node);
			if (list_length(alts->subplans) != 2)
				continue;
			probe = linitial_node(SubPlan, alts->subplans);
			build = lsecond_node(SubPlan, alts->subplans);
			if (probe->subLinkType != EXISTS_SUBLINK || !build->useHashTable ||
				build->disabled_nodes > probe->disabled_nodes ||
				build->startup_cost + probes * build->per_call_cost >=
				probe->startup_cost + probes * probe->per_call_cost)
				continue;
			cost.startup += build->startup_cost - probe->startup_cost;
			cost.per_tuple += build->per_call_cost - probe->per_call_cost;
			hashed = true;
		}
		if (hashed)
		{
			rinfo->eval_cost = cost;
			changed = true;
		}
	}
	if (changed)
	{
		cost_qual_eval(&rel->baserestrictcost, rel->baserestrictinfo, root);
		cost_seqscan(linitial(rel->pathlist), root, rel, NULL);
		foreach(lc, rel->partial_pathlist)
			cost_seqscan(lfirst(lc), root, rel, NULL);
	}
}

/* Only an immediate, unconditional integer key proves that a given lookup
 * cannot be repeated by another participant in the outer scan. */
static bool
unique_probe_key(RelOptInfo *outer, AttrNumber attno)
{
	ListCell *lc;

	foreach(lc, outer->indexlist)
	{
		IndexOptInfo *index = lfirst_node(IndexOptInfo, lc);

		if (index->unique && index->immediate && index->nkeycolumns == 1 &&
			index->indexkeys[0] == attno && index->indpred == NIL &&
			index->relam == BTREE_AM_OID && index->opfamily[0] == INTEGER_BTREE_FAM_OID)
			return true;
	}
	return false;
}

/*
 * Core normally excludes a LIMIT subquery from parallel joins: different
 * participants could observe different subsets. A lateral top-one probe
 * over an outer unique key is special. Exactly one worker visits each outer
 * row, supplies its own nestloop Param and finishes that entire index probe.
 * No worker has to reproduce another worker's LIMIT or read a leader Param.
 * Keep the proof local to a two-input join and the actual ordered index path.
 */
static void
parallel_lateral_probe(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte)
{
	Query *sub = rte->subquery;
	SubqueryScanPath *scan;
	LimitPath *limit;
	IndexPath *probe;
	IndexOptInfo *index;
	IndexClause *clause;
	OpExpr *op;
	Param *param;
	PlannerParamItem *item;
	Var *key;
	RelOptInfo *outer;
	RangeTblEntry *table;
	RangeTblEntry *driver;
	ListCell *lc;
	const GpCoreApi *core;
	int workers;

	if (!vexec_enable_scan || !root->glob->parallelModeOK ||
		root->glob->maxParallelHazard != PROPARALLEL_SAFE ||
		max_parallel_workers_per_gather < 2 || max_parallel_workers < 2 ||
		root->parent_root || root->parse->commandType != CMD_SELECT ||
		root->parse->hasRowSecurity || root->parse->limitCount ||
		bms_num_members(root->all_baserels) != 2 || rte->security_barrier ||
		rel->reloptkind != RELOPT_BASEREL || rel->baserestrictinfo ||
		list_length(rel->pathlist) != 1 || !IsA(linitial(rel->pathlist), SubqueryScanPath) ||
		list_length(rel->subplan_params) != 1 || !rel->subroot || rel->subroot->init_plans ||
		rel->subroot->parse->hasRowSecurity || rte->securityQuals ||
		!limit_one(sub->limitCount) || sub->limitOffset || sub->limitOption != LIMIT_OPTION_COUNT ||
		!sub->sortClause || sub->hasRowSecurity || sub->hasSubLinks ||
		sub->hasTargetSRFs || sub->cteList || sub->rowMarks || list_length(sub->rtable) != 1)
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;

	/* Exclude temporary tables, foreign scans, expressions, and any extra
	 * restrictions. A plain heap index scan has no other worker-local state. */
	table = linitial_node(RangeTblEntry, sub->rtable);
	if (table->rtekind != RTE_RELATION || table->relkind != RELKIND_RELATION ||
		table->tablesample || table->securityQuals ||
		get_rel_persistence(table->relid) == RELPERSISTENCE_TEMP)
		return;
	foreach(lc, sub->targetList)
	{
		Expr *expr = lfirst_node(TargetEntry, lc)->expr;

		if (!IsA(expr, Var) || ((Var *) expr)->varlevelsup || ((Var *) expr)->varattno <= 0)
			return;
	}
	scan = linitial_node(SubqueryScanPath, rel->pathlist);
	if (!IsA(scan->subpath, LimitPath))
		return;
	limit = (LimitPath *) scan->subpath;
	if (!IsA(limit->subpath, IndexPath) || limit->subpath->pathtype != T_IndexScan)
		return;
	probe = (IndexPath *) limit->subpath;
	index = probe->indexinfo;
	if (index->relam != BTREE_AM_OID || index->indpred || index->indexprs ||
		index->opfamily[0] != INTEGER_BTREE_FAM_OID || !probe->path.pathkeys ||
		get_rel_relam(table->relid) != HEAP_TABLE_AM_OID ||
		list_length(probe->path.parent->baserestrictinfo) != 1 ||
		list_length(probe->indexclauses) != 1)
		return;
	clause = linitial_node(IndexClause, probe->indexclauses);
	if (clause->lossy || clause->indexcol != 0 || !IsA(clause->rinfo->clause, OpExpr))
		return;
	op = (OpExpr *) clause->rinfo->clause;
	if (op->opno != Int4EqualOperator || !IsA(linitial(op->args), Var) ||
		!IsA(lsecond(op->args), Param))
		return;
	param = lsecond_node(Param, op->args);
	item = linitial_node(PlannerParamItem, rel->subplan_params);
	if (param->paramkind != PARAM_EXEC || param->paramid != item->paramId || !IsA(item->item, Var))
		return;
	key = (Var *) item->item;
	if (key->varlevelsup || key->varattno <= 0 || key->vartype != INT4OID ||
		!bms_is_member(key->varno, rel->lateral_relids) ||
		bms_membership(rel->lateral_relids) != BMS_SINGLETON)
		return;
	outer = root->simple_rel_array[key->varno];
	driver = planner_rt_fetch(key->varno, root);
	if (!outer || !outer->consider_parallel || outer->reloptkind != RELOPT_BASEREL ||
		driver->rtekind != RTE_RELATION || driver->relkind != RELKIND_RELATION ||
		driver->inh || driver->tablesample || driver->securityQuals ||
		get_rel_relam(driver->relid) != HEAP_TABLE_AM_OID ||
		outer->lateral_relids || outer->rows < 2048 || outer->rel_parallel_workers == 0 ||
		!unique_probe_key(outer, key->varattno))
		return;

	/* The outer heap alone may be well below min_parallel_table_scan_size.
	 * Size the additional path by probes, then let core cost the join and
	 * Gather against its serial plan. Respect explicit table worker counts. */
	if (outer->partial_pathlist == NIL)
	{
		workers = Min(max_parallel_workers_per_gather, max_parallel_workers);
		workers = Min(workers, (int) Min(outer->rows / 512, 8));
		if (outer->rel_parallel_workers > 0)
			workers = Min(workers, outer->rel_parallel_workers);
		add_partial_path(outer, create_seqscan_path(root, outer, NULL, workers));
	}
	rel->consider_parallel = true;
	scan->path.parallel_safe = true;
	limit->path.parallel_safe = true;
	probe->path.parallel_safe = true;
}

static void
vexec_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel, Index rti, RangeTblEntry *rte)
{
	VexecPlanState *ps = vexec_plan_state(root);

	if (ps && (ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE) &&
		rte->rtekind == RTE_SUBQUERY && rte->lateral)
		parallel_lateral_probe(root, rel, rte);
	if (ps != NULL && rte->rtekind == RTE_FUNCTION)
	{
		vexec_consider_ingest(root, rel, rte, ps);
		vexec_consider_series(root, rel, rte, ps);
		vexec_consider_table(root, rel, rte, ps);
	}
	else if (ps != NULL)
	{
		List *reuse_paths = NIL;
		ListCell *lc;

		if ((ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE) &&
			rte->rtekind == RTE_RELATION && !rte->inh && rel->reloptkind == RELOPT_BASEREL)
		{
			cost_hashed_exists(root, rel);
			cost_gist_fetches(root, rel);
			/* Runtime keys already exist even below the batch-size gate.
			 * Save alternatives before force prunes ordinary access paths. */
			foreach(lc, rel->pathlist)
			{
				Path *reuse;

				if (IsA(lfirst(lc), IndexPath) &&
					(reuse = vexec_index_reuse_path(root, rel, lfirst(lc))) != NULL)
					reuse_paths = lappend(reuse_paths, reuse);
			}
		}
		consider_scan(root, rel, rti, rte, ps);
		foreach(lc, reuse_paths)
			add_path(rel, lfirst(lc));
	}

	if (prev_set_rel_pathlist)
		prev_set_rel_pathlist(root, rel, rti, rte);
}

/* The same filtered materialized producer can be rewound many times
 * even when each reference's row estimate is small. */
static bool
same_cte_hash_key(PlannerInfo *root, RestrictInfo *rinfo)
{
	RangeTblEntry *left;
	RangeTblEntry *right;
	RelOptInfo *leftrel;
	RelOptInfo *rightrel;
	OpExpr *op = castNode(OpExpr, rinfo->clause);
	Node *first = strip_implicit_coercions(linitial(op->args));
	Node *second = strip_implicit_coercions(lsecond(op->args));
	Var *a;
	Var *b;

	if (!IsA(first, Var) || !IsA(second, Var))
		return false;
	a = castNode(Var, first);
	b = castNode(Var, second);
	if (a->varattno != b->varattno || a->varattno <= 0 || a->varlevelsup || b->varlevelsup)
		return false;
	left = planner_rt_fetch(a->varno, root);
	right = planner_rt_fetch(b->varno, root);
	if (left->rtekind != RTE_CTE || right->rtekind != RTE_CTE ||
		left->self_reference || right->self_reference || left->ctelevelsup != 0 ||
		right->ctelevelsup != 0 || strcmp(left->ctename, right->ctename) != 0)
		return false;
	leftrel = root->simple_rel_array[a->varno];
	rightrel = root->simple_rel_array[b->varno];
	return leftrel->baserestrictinfo != NIL && rightrel->baserestrictinfo != NIL &&
		leftrel->tuples >= 4096 &&
		leftrel->tuples * (Min(leftrel->reltarget->width, rightrel->reltarget->width) + 64.0) <=
		get_hash_memory_limit();
}

/*
 * A costly join or subquery estimated to return only a few rows can make
 * scanning the other side look inexpensive. Prefer an in-memory build on
 * these joins so repeated scans do not amplify a cardinality error.
 */
static bool
repeated_join_scan(RelOptInfo *smallrel, Path *small, Path *large)
{
	RelOptInfo *scanned = large->parent;
	bool costly_scan = large->rows >= 128 && large->total_cost >= 1024 &&
		scanned->reloptkind == RELOPT_BASEREL && scanned->tuples >= 32768 &&
		scanned->baserestrictinfo != NIL &&
		(large->pathtype == T_SeqScan || vexec_is_scan_path(large));

	return (IS_JOIN_REL(smallrel) || IsA(small, SubqueryScanPath)) &&
		small->rows <= 32 && small->total_cost >= 32768 && (large->rows >= 512 || costly_scan) &&
		large->rows * (large->pathtarget->width + 64.0) <= get_hash_memory_limit() / 4.0;
}

/*
 * Estimates after a selective join over an Append can understate the rows
 * that reach the next dimension. A small, filtered heap input can be
 * hashed once before those rows are read.
 */
static bool
repeated_append_probe(PlannerInfo *root, Path *probe, RelOptInfo *dim, Path *build)
{
	int relid = -1;

	if (!IS_JOIN_REL(probe->parent) || dim->reloptkind != RELOPT_BASEREL ||
		dim->rtekind != RTE_RELATION || dim->indexlist ||
		list_length(dim->baserestrictinfo) < 2 || dim->tuples < 8192 ||
		build->rows < 32 || build->rows > 1024 ||
		probe->rows * build->rows < 16384 ||
		build->rows * (build->pathtarget->width + 64.0) > get_hash_memory_limit() / 4.0 ||
		get_rel_relam(planner_rt_fetch(dim->relid, root)->relid) != HEAP_TABLE_AM_OID)
		return false;
	while ((relid = bms_next_member(probe->parent->relids, relid)) >= 0)
	{
		RelOptInfo *rel = relid < root->simple_rel_array_size ? root->simple_rel_array[relid] : NULL;
		Path *fact = rel ? rel->cheapest_total_path : NULL;

		if (fact && IsA(fact, AppendPath) && fact->rows >= 1000000 && probe->rows * 256 <= fact->rows)
			return true;
	}
	return false;
}

/*
 * Two inputs can reference the same dimension and join on both its key
 * and a dependent key (e.g. the current revision). Independent selectivity
 * estimates then make a full stream of probes look like a handful. Prefer
 * a small in-memory build for a blocking sort, where LIMIT cannot stop
 * the probes early. This is a costing preference, never a row bound.
 */
static bool
repeated_dimension_probe(PlannerInfo *root, Path *probe, Path *build)
{
	RelOptInfo *dim = build->parent;
	Relids inputs = probe->parent->relids;
	ListCell *lc;
	List *keys;

	if (!IS_JOIN_REL(probe->parent) || bms_num_members(inputs) != 2 ||
		dim->reloptkind != RELOPT_BASEREL || dim->rtekind != RTE_RELATION ||
		!IsA(build, Path) || build->pathtype != T_SeqScan ||
		build->total_cost > probe->total_cost || probe->rows > 32 ||
		build->rows < 32 || build->rows * (build->pathtarget->width + 64.0) >
		get_hash_memory_limit() / 4.0)
		return false;
	keys = vexec_hash_path_clauses(probe);
	if (list_length(keys) < 2)
		return false;
	foreach(lc, keys)
	{
		EquivalenceClass *ec = lfirst_node(RestrictInfo, lc)->parent_ec;
		ListCell *cell;
		Index first = 0;

		if (!ec || ec->ec_has_const)
			continue;
		foreach(cell, root->fkey_list)
		{
			ForeignKeyOptInfo *fk = lfirst_node(ForeignKeyOptInfo, cell);
			RelOptInfo *rel;

			if (fk->ref_relid != dim->relid || fk->nkeys != 1 ||
				fk->eclass[0] != ec || !bms_is_member(fk->con_relid, inputs))
				continue;
			rel = root->simple_rel_array[fk->con_relid];
			if (rel->rows < probe->rows * 32 || rel->rows < 1024)
				continue;
			if (first && first != fk->con_relid)
				return true;
			first = fk->con_relid;
		}
	}
	return false;
}

/*
 * Apply the preference to either join orientation and to joins of CTE
 * references that are already part of larger join inputs. The core
 * planner can still choose a merge join or fall back to a nested loop.
 */
static void
vexec_join_path_setup(PlannerInfo *root, RelOptInfo *joinrel, RelOptInfo *outerrel,
					  RelOptInfo *innerrel, JoinType jointype, JoinPathExtraData *extra)
{
	VexecPlanState *ps;
	const GpCoreApi *core;
	Path *outer = outerrel->cheapest_total_path;
	Path *inner = innerrel->cheapest_total_path;
	bool ordinary = root->parse->hasAggs || root->parse->sortClause != NIL;
	bool repeated;
	bool learned;
	bool dimension;
	ListCell *lc;

	if (prev_join_path_setup)
		prev_join_path_setup(root, joinrel, outerrel, innerrel, jointype, extra);
	if ((jointype != JOIN_INNER && jointype != JOIN_LEFT) ||
		root->parse->hasRowSecurity ||
		(!ordinary && root->parse->distinctClause == NIL) ||
		(extra->pgs_mask & (PGS_NESTLOOP_ANY | PGS_HASHJOIN)) !=
		(PGS_NESTLOOP_ANY | PGS_HASHJOIN) ||
		!outer || !inner || IS_GROUPED_REL(joinrel) ||
		PATH_REQ_OUTER(outer) || PATH_REQ_OUTER(inner))
		return;
	ps = vexec_plan_state(root);
	if (!ps || (ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE))
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	repeated = ordinary && (!root->parse->hasAggs || root->parse->groupClause != NIL) &&
		(repeated_join_scan(outerrel, outer, inner) ||
		 (jointype == JOIN_INNER && repeated_join_scan(innerrel, inner, outer)));
	if (jointype == JOIN_INNER && root->parse->distinctClause &&
		!root->parse->hasDistinctOn &&
		(repeated_append_probe(root, outer, innerrel, inner) ||
		 repeated_append_probe(root, inner, outerrel, outer)))
		repeated = true;
	learned = ps->avoid_probes && root->query_level == 1 && jointype == JOIN_INNER &&
		innerrel->reloptkind == RELOPT_BASEREL && innerrel->relid < 32 &&
		(ps->avoid_probes & (1U << innerrel->relid)) && IS_JOIN_REL(outerrel) &&
		inner->rows * (inner->pathtarget->width + 64.0) <= get_hash_memory_limit();
	dimension = jointype == JOIN_INNER && root->parse->sortClause && !outer->pathkeys &&
		!inner->pathkeys && repeated_dimension_probe(root, outer, inner);
	if (!learned && !repeated && !dimension && (!ordinary || jointype != JOIN_INNER || !root->parse->cteList))
		return;

	/* An indexed or otherwise parameterized probe can avoid the rescan. */
	if (repeated)
	{
		foreach(lc, innerrel->pathlist)
		{
			Path *path = lfirst(lc);

			if (PATH_REQ_OUTER(path) &&
				bms_is_subset(PATH_REQ_OUTER(path), outerrel->relids))
			{
				repeated = false;
				break;
			}
		}
	}

	foreach(lc, extra->restrictlist)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

		if (rinfo->can_join && OidIsValid(rinfo->hashjoinoperator) &&
			rinfo->hashjoinoperator < FirstNormalObjectId &&
			clause_sides_match_join(rinfo, outerrel->relids, innerrel->relids) &&
			(jointype == JOIN_INNER || !RINFO_IS_PUSHED_DOWN(rinfo, joinrel->relids)) &&
			(repeated || learned || dimension || (ordinary && jointype == JOIN_INNER && root->parse->cteList &&
						  same_cte_hash_key(root, rinfo))))
		{
			extra->pgs_mask &= ~PGS_NESTLOOP_ANY;
			return;
		}
	}
}

static void
vexec_set_join_pathlist(PlannerInfo *root, RelOptInfo *joinrel, RelOptInfo *outerrel,
						RelOptInfo *innerrel, JoinType jointype, JoinPathExtraData *extra)
{
	VexecPlanState *ps = vexec_plan_state(root);

	if (ps != NULL)
	{
		vexec_consider_spatial(root, joinrel, outerrel, innerrel, jointype, extra, ps);
		vexec_consider_interval(root, joinrel, outerrel, innerrel, jointype, extra, ps);
		vexec_consider_hashjoin(root, joinrel, outerrel, innerrel, jointype, extra, ps);
	}

	if (prev_set_join_pathlist)
		prev_set_join_pathlist(root, joinrel, outerrel, innerrel, jointype, extra);
}

/* An upper stage, named as a subquery's when it is one. */
static const char *
upper_target(PlannerInfo *root, const char *stage)
{
	return root->plan_name ? psprintf("%s (%s)", stage, root->plan_name) : stage;
}

static bool
dependent_count_walker(Node *node, void *context)
{
	if (!node)
		return false;
	if ((IsA(node, Param) && ((Param *) node)->paramkind != PARAM_EXTERN) ||
		(IsA(node, Var) && ((Var *) node)->varlevelsup != 0) ||
		IsA(node, SubPlan) || IsA(node, AlternativeSubPlan) || IsA(node, SubLink))
		return true;
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, dependent_count_walker, context, 0);
	return expression_tree_walker(node, dependent_count_walker, context);
}

static bool
independent_update_count(PlannerInfo *root, VexecPlanState *ps)
{
	Query *query = root->parse;
	ListCell *lc;

	if (!ps || !OidIsValid(ps->count_update_target) || !root->parent_root ||
		query->commandType != CMD_SELECT || query->rowMarks || query->hasModifyingCTE ||
		query->cteList || dependent_count_walker((Node *) query, NULL) ||
		contain_volatile_functions((Node *) query))
		return false;
	foreach(lc, query->rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);

		if (rte->rtekind != RTE_RELATION || rte->relid == ps->count_update_target)
			return false;
	}
	return true;
}

static void
vexec_create_upper_paths(PlannerInfo *root, UpperRelationKind stage,
						 RelOptInfo *input_rel, RelOptInfo *output_rel, void *extra)
{
	VexecPlanState *ps = vexec_plan_state(root);

	if (!ps && stage == UPPERREL_GROUP_AGG && planner_id >= 0)
	{
		VexecPlanState *statement = GetPlannerGlobalExtensionState(root->glob, planner_id);

		if (independent_update_count(root, statement))
			vexec_consider_pair_count(root, input_rel, output_rel,
								 (GroupPathExtraData *) extra, statement);
	}
	if (ps != NULL && stage == UPPERREL_GROUP_AGG)
	{
		vexec_consider_agg(root, input_rel, output_rel, (GroupPathExtraData *) extra, ps,
						   upper_target(root, root->processed_groupClause ? "GROUP BY" : "aggregates"));
		vexec_consider_spatial_count(root, input_rel, output_rel, (GroupPathExtraData *) extra);
		vexec_consider_pair_count(root, input_rel, output_rel, (GroupPathExtraData *) extra, ps);
	}
	else if (ps != NULL && stage == UPPERREL_WINDOW)
	{
		vexec_consider_udf_window(root, output_rel, ps);
		vexec_consider_windows(root, output_rel, ps);
	}
	else if (ps != NULL && stage == UPPERREL_ORDERED)
		vexec_consider_sort(root, input_rel, output_rel, ps, upper_target(root, "ORDER BY"));
	else if (ps != NULL && stage == UPPERREL_FINAL)
		vexec_consider_insert(root, output_rel, ps);

	if (prev_create_upper_paths)
		prev_create_upper_paths(root, stage, input_rel, output_rel, extra);
}
