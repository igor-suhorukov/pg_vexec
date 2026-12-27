/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include "access/parallel.h"
#include "access/table.h"
#include "commands/extension.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/planner.h"
#include "storage/lmgr.h"
#include "utils/guc.h"
#include "utils/snapmgr.h"

#include "matview.h"

PG_MODULE_MAGIC_EXT(.name = "vexec_matview", .version = "1.0");

static bool enabled;
static planner_hook_type previous_planner;
static ExecutorStart_hook_type previous_start;

static PlannedStmt *
plan_next(Query *q, const char *sql, int options, ParamListInfo params, ExplainState *es)
{
	if (previous_planner)
		return previous_planner(q, sql, options, params, es);
	return standard_planner(q, sql, options, params, es);
}

static PlannedStmt *
plan_matview(Query *q, const char *sql, int options, ParamListInfo params, ExplainState *es)
{
	Oid			source;
	List	   *candidates;
	PlannedStmt *original;
	PlannedStmt *best;
	Oid			chosen = InvalidOid;

	/*
	 * REFRESH itself runs in a security-restricted context. It must always
	 * evaluate the stored query against its actual source.
	 */
	if (!enabled || creating_extension || InSecurityRestrictedOperation() ||
		IsParallelWorker() || (options & CURSOR_OPT_FAST_PLAN) ||
		!ActiveSnapshotSet() || !IsMVCCSnapshot(GetActiveSnapshot()) ||
		!OidIsValid(source = vexec_matview_source(q)) ||
		!(candidates = vexec_matview_candidates(source, InvalidOid, GetActiveSnapshot())))
		return plan_next(q, sql, options, params, es);

	/*
	 * Every alternative goes through the same planner chain. This also gives
	 * an independently installed vexec a chance to cost each plan.
	 */
	original = plan_next(copyObject(q), sql, options, params, es);
	best = original;
	foreach_oid(mv, candidates)
	{
		Relation	view = table_open(mv, NoLock);
		Query	   *rw = vexec_matview_rewrite(q, view);

		table_close(view, NoLock);
		if (rw)
		{
			PlannedStmt *alt = plan_next(rw, sql, options, params, es);

			if (alt->planTree->total_cost < best->planTree->total_cost)
			{
				best = alt;
				chosen = mv;
			}
		}
	}
	foreach_oid(mv, candidates)
	{
		if (mv != chosen)
			UnlockRelationOid(mv, AccessShareLock);
	}

	if (best != original)
	{
		RangeTblEntry *base = copyObject(linitial_node(RangeTblEntry, q->rtable));
		RTEPermissionInfo *perm = copyObject(linitial_node(RTEPermissionInfo, q->rteperminfos));
		DefElem    *guard;

		/*
		 * Retain the base relation lock, column privileges and both plans'
		 * invalidation dependencies, including indexes of the fallback.
		 */
		best->permInfos = lappend(best->permInfos, perm);
		base->perminfoindex = list_length(best->permInfos);
		best->rtable = lappend(best->rtable, base);
		best->relationOids = list_concat(best->relationOids, original->relationOids);
		best->invalItems = list_concat(best->invalItems, original->invalItems);
		best->dependsOnRole = true;
		best->transientPlan |= original->transientPlan;

		/*
		 * A generic plan can outlive the data on which it was costed. Keep
		 * its fallback inside the copied cached plan, never in global state.
		 */
		guard = makeDefElem("vexec_matview",
							(Node *) list_make2(list_make2_oid(source, chosen), original), -1);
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
			List	   *ids;
			Oid			mv;

			if (strcmp(item->defname, "vexec_matview") != 0)
				continue;
			state = (List *) item->arg;
			ids = linitial(state);
			mv = lsecond_oid(ids);
			if (!enabled || InSecurityRestrictedOperation() ||
				!qd->snapshot || !IsMVCCSnapshot(qd->snapshot) ||
				!vexec_matview_candidates(linitial_oid(ids), mv, qd->snapshot))
				qd->plannedstmt = lsecond_node(PlannedStmt, state);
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

void
_PG_init(void)
{
	DefineCustomBoolVariable("vexec_matview.enabled",
							 "Consider fresh registered materialized views when planning SELECT.",
							 NULL, &enabled, false, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);
	MarkGUCPrefixReserved("vexec_matview");
	previous_planner = planner_hook;
	planner_hook = plan_matview;
	previous_start = ExecutorStart_hook;
	ExecutorStart_hook = start_matview;
}
