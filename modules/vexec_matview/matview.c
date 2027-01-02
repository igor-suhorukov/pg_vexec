/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include "access/parallel.h"
#include "access/table.h"
#include "commands/extension.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "utils/builtins.h"
#include "catalog/namespace.h"
#include "tcop/utility.h"
#include "utils/lsyscache.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/planner.h"
#include "storage/lmgr.h"
#include "utils/guc.h"
#include "utils/snapmgr.h"

#include "matview.h"

PG_MODULE_MAGIC_EXT(.name = "vexec_matview", .version = "1.15");

static bool enabled;
static bool hybrid;
static double iceberg_file_cost;
static explain_per_node_hook_type previous_explain;
static planner_hook_type previous_planner;
static ExecutorStart_hook_type previous_start;
static ProcessUtility_hook_type previous_utility;

static PlannedStmt *
plan_next(Query *q, const char *sql, int options, ParamListInfo params, ExplainState *es)
{
	if (previous_planner)
		return previous_planner(q, sql, options, params, es);
	return standard_planner(q, sql, options, params, es);
}

/* Visit independent SELECT blocks, leaving view expansion, lateral
 * references and security barriers to the normal planner. */
static bool
collect_blocks(Node *node, List **blocks)
{
	Query	   *q;

	if (!node)
		return false;
	if (!IsA(node, Query))
		return expression_tree_walker(node, collect_blocks, blocks);

	q = (Query *) node;
	check_stack_depth();
	if (q->commandType != CMD_SELECT || q->rowMarks || q->hasRowSecurity ||
		q->hasModifyingCTE || q->hasRecursive)
		return false;
	*blocks = lappend(*blocks, q);
	foreach_ptr(RangeTblEntry, rte, q->rtable)
	{
		if (rte->rtekind == RTE_SUBQUERY && !rte->lateral &&
			!rte->security_barrier && !OidIsValid(rte->relid))
			collect_blocks((Node *) rte->subquery, blocks);
	}
	if (q->hasSubLinks || q->cteList)
		query_tree_walker(q, collect_blocks, blocks,
						  QTW_IGNORE_RT_SUBQUERIES | QTW_IGNORE_JOINALIASES);
	return false;
}

typedef struct Replacement
{
	Query	   *block;
	Query	   *rewrite;
} Replacement;

static Node *
replace_block(Node *node, Replacement *change)
{
	if (!node)
		return NULL;
	if (node == (Node *) change->block)
		return (Node *) change->rewrite;
	if (IsA(node, Query))
		return (Node *) query_tree_mutator((Query *) node, replace_block, change, 0);
	return expression_tree_mutator(node, replace_block, change);
}

/* The AM costs pages and rows. Add the cost of opening the remote
 * objects once for this substitution. Use the unfiltered manifest as
 * an upper bound, with no per-object requests in the planner. */
static void
cost_destination(PlannedStmt *alt, Oid mv)
{
	Relation	view = table_open(mv, NoLock);
	const VexecMatviewDestination *d = vexec_matview_destination(view);

	if (d && d->estimate)
	{
		VexecMatviewEstimate stats = {0};
		double		cost;
		List	   *data;

		d->estimate(view, &stats);
		cost = stats.remote ? stats.files * iceberg_file_cost : 0;
		alt->planTree->total_cost += cost;
		data = list_make5(makeString(pstrdup(d->name)), makeInteger(stats.files),
						  makeString(psprintf(INT64_FORMAT, stats.bytes)),
						  makeString(psprintf(INT64_FORMAT, stats.snapshot)),
						  makeFloat(psprintf("%.17g", cost)));
		alt->extension_state = lappend(alt->extension_state,
									  makeDefElem("vexec_matview_cost", (Node *) data, -1));
	}
	table_close(view, NoLock);
}

/* Read the executing root's guard. A cached plan can have switched to
 * its fallback at ExecutorStart, including during EXPLAIN EXECUTE. */
static void
explain_destination(PlanState *ps, List *ancestors, const char *relationship,
					const char *plan_name, ExplainState *es)
{
	PlannedStmt *stmt = ps->state->es_plannedstmt;

	if (previous_explain)
		previous_explain(ps, ancestors, relationship, plan_name, es);
	if (!stmt || ps->plan != stmt->planTree)
		return;
	foreach_ptr(DefElem, item, stmt->extension_state)
	{
		List	   *data;

		if (strcmp(item->defname, "vexec_matview_cost") != 0)
			continue;
		data = (List *) item->arg;
		ExplainPropertyText("Materialized View Storage", strVal(linitial(data)), es);
		ExplainPropertyInteger("Planned Snapshot ID", NULL, pg_strtoint64(strVal(lfourth(data))), es);
		ExplainPropertyInteger("Destination Data Files", NULL, intVal(lsecond(data)), es);
		ExplainPropertyInteger("Destination Data Bytes", NULL, pg_strtoint64(strVal(lthird(data))), es);
		if (es->costs)
			ExplainPropertyFloat("Remote File Open Cost", NULL, floatVal(llast(data)), 2, es);
	}
}

static PlannedStmt *
plan_matview(Query *q, const char *sql, int options, ParamListInfo params, ExplainState *es)
{
	List	   *blocks = NIL;
	List	   *sources = NIL;
	List	   *filters = NIL;
	List	   *chosen_split = NIL;
	PlannedStmt *original = NULL;
	PlannedStmt *best = NULL;
	Oid			chosen = InvalidOid;

	/*
	 * REFRESH itself runs in a security-restricted context. It must always
	 * evaluate the stored query against its actual source.
	 */
	if (!enabled || vexec_matview_checking || creating_extension || InSecurityRestrictedOperation() ||
		IsParallelWorker() || (options & CURSOR_OPT_FAST_PLAN) ||
		!ActiveSnapshotSet() || !IsMVCCSnapshot(GetActiveSnapshot()))
		return plan_next(q, sql, options, params, es);

	/*
	 * Compare complete plans through the same hook chain. Consider one
	 * replacement per alternative to bound growth for nested queries.
	 */
	collect_blocks((Node *) q, &blocks);
	foreach_ptr(Query, block, blocks)
	{
		List	   *inputs = vexec_matview_sources(block);
		List	   *candidates;
		ViewScope	scope = {0};

		if (!inputs)
			continue;
		scope.collect = hybrid;
		scope.filters = make_ands_implicit((Expr *) block->jointree->quals);
		candidates = vexec_matview_candidates(inputs, InvalidOid, GetActiveSnapshot(), &scope);
		foreach_oid(mv, candidates)
		{
			Relation	view = table_open(mv, NoLock);
			Replacement change = {block, vexec_matview_rewrite(block, view)};
			List	   *split = NIL;

			foreach_ptr(List, candidate, scope.splits)
			{
				if (linitial_oid((List *) linitial(candidate)) == mv && change.rewrite)
				{
					split = candidate;
					change.rewrite = vexec_matview_split(change.rewrite, view, linitial_oid(inputs), split);
					break;
				}
			}

			table_close(view, NoLock);
			if (change.rewrite)
			{
				Query	   *rw = (Query *) replace_block((Node *) q, &change);
				PlannedStmt *alt;

				if (!original)
					best = original = plan_next(copyObject(q), sql, options, params, es);
				alt = plan_next(rw, sql, options, params, es);
				cost_destination(alt, mv);
				if (alt->planTree->total_cost < best->planTree->total_cost)
				{
					if (OidIsValid(chosen))
						UnlockRelationOid(chosen, AccessShareLock);
					best = alt;
					chosen = mv;
					sources = inputs;
					filters = scope.filters;
					chosen_split = split;
					continue;
				}
			}
			UnlockRelationOid(mv, AccessShareLock);
		}
	}
	if (!original)
		return plan_next(q, sql, options, params, es);
	if (best != original)
	{
		DefElem    *guard;

		/* Preserve every base lock and column privilege of the fallback. */
		foreach_ptr(RangeTblEntry, rte, original->rtable)
		{
			RangeTblEntry *base;

			if (rte->rtekind != RTE_RELATION)
				continue;
			base = copyObject(rte);
			if (base->perminfoindex)
			{
				RTEPermissionInfo *perm = list_nth(original->permInfos, base->perminfoindex - 1);

				best->permInfos = lappend(best->permInfos, copyObject(perm));
				base->perminfoindex = list_length(best->permInfos);
			}
			best->rtable = lappend(best->rtable, base);
		}
		best->relationOids = list_concat(best->relationOids, original->relationOids);
		best->invalItems = list_concat(best->invalItems, original->invalItems);
		best->dependsOnRole = true;
		best->transientPlan |= original->transientPlan;

		/*
		 * A generic plan can outlive the data on which it was costed. Keep
		 * its fallback inside the copied cached plan, never in global state.
		 */
		guard = makeDefElem("vexec_matview",
							(Node *) list_make5(sources, list_make1_oid(chosen), original,
											copyObject(filters), chosen_split), -1);
		best->extension_state = lappend(best->extension_state, guard);
	}
	return best;
}

static void
start_matview(QueryDesc *qd, int flags)
{
	if (!IsParallelWorker())
	{
		foreach_ptr(DefElem, item, qd->plannedstmt->extension_state)
		{
			List	   *state;
			ViewScope	scope = {0};
			List	   *sources;
			Oid			mv;

			if (strcmp(item->defname, "vexec_matview") != 0)
				continue;
			state = (List *) item->arg;
			sources = linitial(state);
			mv = linitial_oid((List *) lsecond(state));
			scope.filters = lfourth(state);
			if (llast(state))
				scope.splits = list_make1(llast(state));
			if (!enabled || (scope.splits && !hybrid) || InSecurityRestrictedOperation() ||
				!qd->snapshot || !IsMVCCSnapshot(qd->snapshot) ||
				!vexec_matview_candidates(sources, mv, qd->snapshot, &scope))
				qd->plannedstmt = lthird_node(PlannedStmt, state);
			else
				UnlockRelationOid(mv, AccessShareLock);
			break;
		}
	}
	if (previous_start)
		previous_start(qd, flags);
	else
		standard_ExecutorStart(qd, flags);
}

/* Heap swapping would discard the destination's metadata pointer. Route
 * registered snapshot refreshes through the same atomic publication as
 * the SQL API. Keep ordinary materialized views on the utility chain. */
static void
destination_utility(PlannedStmt *pstmt, const char *sql, bool read_only,
					ProcessUtilityContext context, ParamListInfo params,
					QueryEnvironment *env, DestReceiver *dest, QueryCompletion *qc)
{
	if (IsA(pstmt->utilityStmt, RefreshMatViewStmt))
	{
		RefreshMatViewStmt *stmt = (RefreshMatViewStmt *) pstmt->utilityStmt;
		Oid			id = RangeVarGetRelid(stmt->relation, NoLock, true);

		if (OidIsValid(id) && get_rel_relkind(id) == RELKIND_MATVIEW)
		{
			Relation	rel = try_table_open(id, AccessShareLock);
			bool		target = rel && vexec_matview_destination(rel);

			if (rel)
				table_close(rel, target ? NoLock : AccessShareLock);
			if (target)
			{
				int64		rows;
				int			level;

				if (stmt->skipData)
					ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
									errmsg("WITH NO DATA is unavailable for a published destination")));
				level = NewGUCNestLevel();
				RestrictSearchPath();
				rows = vexec_matview_refresh_target(id, stmt->concurrent);
				AtEOXact_GUC(false, level);
				if (qc)
					SetQueryCompletion(qc, CMDTAG_REFRESH_MATERIALIZED_VIEW, rows);
				return;
			}
		}
	}
	if (previous_utility)
		previous_utility(pstmt, sql, read_only, context, params, env, dest, qc);
	else
		standard_ProcessUtility(pstmt, sql, read_only, context, params, env, dest, qc);
}

void
_PG_init(void)
{
	DefineCustomBoolVariable("vexec_matview.enabled",
							 "Consider fresh registered materialized views when planning SELECT.",
							 NULL, &enabled, false, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);
	DefineCustomBoolVariable("vexec_matview.hybrid",
							 "Consider combining unchanged heap groups with freshly computed keys.",
							 NULL, &hybrid, false, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);
	DefineCustomRealVariable("vexec_matview.iceberg_file_cost",
							 "Extra planner cost per remote data file in a materialized destination.",
							 NULL, &iceberg_file_cost, 1.0, 0.0, 1e9, PGC_USERSET, GUC_EXPLAIN,
							 NULL, NULL, NULL);
	vexec_matview_init_providers();
	previous_explain = explain_per_node_hook;
	explain_per_node_hook = explain_destination;
	MarkGUCPrefixReserved("vexec_matview");
	previous_utility = ProcessUtility_hook;
	ProcessUtility_hook = destination_utility;
	previous_planner = planner_hook;
	planner_hook = plan_matview;
	previous_start = ExecutorStart_hook;
	ExecutorStart_hook = start_matview;
}
