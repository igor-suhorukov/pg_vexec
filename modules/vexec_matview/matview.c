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

PG_MODULE_MAGIC_EXT(.name = "vexec_matview", .version = "1.2");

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
	List	   *sources;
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
		!(sources = vexec_matview_sources(q)) ||
		!(candidates = vexec_matview_candidates(sources, InvalidOid, GetActiveSnapshot())))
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
							(Node *) list_make3(sources, list_make1_oid(chosen), original), -1);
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
			List	   *sources;
			Oid			mv;

			if (strcmp(item->defname, "vexec_matview") != 0)
				continue;
			state = (List *) item->arg;
			sources = linitial(state);
			mv = linitial_oid((List *) lsecond(state));
			if (!enabled || InSecurityRestrictedOperation() ||
				!qd->snapshot || !IsMVCCSnapshot(qd->snapshot) ||
				!vexec_matview_candidates(sources, mv, qd->snapshot))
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
