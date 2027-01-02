/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * methods.c
 *	  vexec's CustomScan methods, registered by name (pg_vector_executor.md
 *	  §3.6).
 *
 * One CustomScanMethods table per node kind, registered in _PG_init, so
 * that a plan read back from its text -- by a parallel worker, or by a
 * segment that receives a fragment -- finds its nodes' methods by name
 * (PG19:src/backend/nodes/extensible.c:108-116).  A server without vexec
 * preloaded raises "CustomScanMethods "VecScan" was not registered" there,
 * cleanly (§1.2).
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/transam.h"
#include "nodes/extensible.h"
#include "nodes/plannodes.h"

#include "vexec.h"
#include "vexec_custom.h"
#include "exec/exec.h"

static const CustomScanMethods scan_methods = {
	.CustomName = VEXEC_SCAN_NAME,
	.CreateCustomScanState = vexec_create_scan_state,
};

static const CustomScanMethods result_methods = {
	.CustomName = VEXEC_RESULT_NAME,
	.CreateCustomScanState = vexec_create_result_state,
};

static const CustomScanMethods agg_methods = {
	.CustomName = VEXEC_AGG_NAME,
	.CreateCustomScanState = vexec_create_agg_state,
};

static const CustomScanMethods hashjoin_methods = {
	.CustomName = VEXEC_HASHJOIN_NAME,
	.CreateCustomScanState = vexec_create_hashjoin_state,
};

static const CustomScanMethods bitmapscan_methods = {
	.CustomName = VEXEC_BITMAPSCAN_NAME,
	.CreateCustomScanState = vexec_create_bitmapscan_state,
};

static const CustomScanMethods repart_methods = {
	.CustomName = VEXEC_REPART_NAME,
	.CreateCustomScanState = vexec_create_repart_state,
};

static const CustomScanMethods sort_methods = {
	.CustomName = VEXEC_SORT_NAME,
	.CreateCustomScanState = vexec_create_sort_state,
};

static const CustomScanMethods window_methods = {
	.CustomName = VEXEC_WINDOW_NAME,
	.CreateCustomScanState = vexec_create_window_state,
};

static const CustomScanMethods insert_methods = {
	.CustomName = VEXEC_INSERT_NAME,
	.CreateCustomScanState = vexec_create_insert_state,
};

static const CustomScanMethods ingest_methods = {
	.CustomName = VEXEC_INGEST_NAME,
	.CreateCustomScanState = vexec_create_ingest_state,
};

static const CustomScanMethods motion_send_methods = {
	.CustomName = VEXEC_MOTION_SEND_NAME,
	.CreateCustomScanState = vexec_create_motion_send_state,
};

static const CustomScanMethods motion_recv_methods = {
	.CustomName = VEXEC_MOTION_RECV_NAME,
	.CreateCustomScanState = vexec_create_motion_recv_state,
};

/* a row node, not a vector one: vexec_is_vector_node() says no */
static const CustomScanMethods aggjoin_methods = {
	.CustomName = VEXEC_AGGJOIN_NAME,
	.CreateCustomScanState = vexec_create_aggjoin_state,
};

static bool
builtin_operators(List *ops)
{
	ListCell   *lc;

	foreach(lc, ops)
		if (!OidIsValid(lfirst_oid(lc)) || lfirst_oid(lc) >= FirstNormalObjectId)
			return false;
	return true;
}

/* Let a snapshot coordinator follow the real plan inputs without
 * interpreting private encodings or guessing from CustomName. Exclude
 * hidden fallback plans, late heap accesses and separate device work. */
static bool
inspect_local_plan(CustomScan *scan, List **extra)
{
	Plan	   *p = &scan->scan.plan;

	if (scan->custom_plans || p->parallel_aware)
		return false;
	if (scan->methods == &scan_methods)
		return scan->scan.scanrelid && !outerPlan(p) && !innerPlan(p);
	if (scan->scan.scanrelid || !outerPlan(p))
		return false;
	if (scan->methods == &hashjoin_methods)
	{
		VexecJoinPlan plan;

		vexec_join_plan_decode(scan, &plan);
		return innerPlan(p) && !plan.slot_probe && !plan.device && builtin_operators(plan.hashoperators);
	}
	if (innerPlan(p))
		return false;
	if (scan->methods == &agg_methods)
	{
		VexecAggPlan plan;

		vexec_agg_plan_decode(scan, &plan);
		if (plan.split != AGGSPLIT_SIMPLE || plan.whole_cols || plan.device || !builtin_operators(plan.eqops))
			return false;
		*extra = plan.aggrefs;
		return true;
	}
	if (scan->methods == &sort_methods)
	{
		VexecSortPlan plan;

		vexec_sort_plan_decode(scan, &plan);
		return !plan.late_tidcol && builtin_operators(plan.operators);
	}
	if (scan->methods == &window_methods)
	{
		VexecWindowPlan plan;

		vexec_window_plan_decode(scan, &plan);
		return builtin_operators(plan.parteqops) && builtin_operators(plan.ordops) &&
			builtin_operators(plan.sortops);
	}
	if (scan->methods == vexec_stream_window_methods())
	{
		List	   *spec = list_nth(scan->custom_private, 4);

		/* InvalidOid denotes a pass-through column. The scan tlist
		 * describes each call. Include hidden filters and defaults. */
		foreach_oid(fn, (List *) linitial(spec))
			if (fn >= FirstNormalObjectId)
				return false;
		*extra = list_nth(spec, 4);
		return builtin_operators(lsecond(scan->custom_private));
	}
	return scan->methods == &result_methods || scan->methods == vexec_batch_input_methods();
}

void
vexec_exec_install(void)
{
	static const VexecLocalPlan inspector = {sizeof(VexecLocalPlan), inspect_local_plan};
	const VexecLocalPlan **slot = vexec_local_plan_slot();

	if (*slot && *slot != &inspector)
		elog(ERROR, "duplicate vector plan inspector");
	*slot = &inspector;
	RegisterCustomScanMethods(&scan_methods);
	RegisterCustomScanMethods(&result_methods);
	RegisterCustomScanMethods(&agg_methods);
	RegisterCustomScanMethods(&hashjoin_methods);
	RegisterCustomScanMethods(&sort_methods);
	RegisterCustomScanMethods(&bitmapscan_methods);
	RegisterCustomScanMethods(&repart_methods);
	RegisterCustomScanMethods(&window_methods);
	RegisterCustomScanMethods(&insert_methods);
	RegisterCustomScanMethods(&ingest_methods);
	RegisterCustomScanMethods(vexec_foreign_methods());
	RegisterCustomScanMethods(vexec_batch_input_methods());
	RegisterCustomScanMethods(&motion_send_methods);
	RegisterCustomScanMethods(&motion_recv_methods);
	RegisterCustomScanMethods(&aggjoin_methods);
	RegisterCustomScanMethods(vexec_asof_methods());
	RegisterCustomScanMethods(vexec_interval_methods());
	RegisterCustomScanMethods(vexec_spatial_methods());
	RegisterCustomScanMethods(vexec_extent_methods());
	RegisterCustomScanMethods(vexec_spatial_count_methods());
	RegisterCustomScanMethods(vexec_pair_count_methods());
	RegisterCustomScanMethods(vexec_set_project_methods());
	RegisterCustomScanMethods(vexec_series_methods());
	RegisterCustomScanMethods(vexec_table_methods());
	RegisterCustomScanMethods(vexec_udf_window_methods());
	RegisterCustomScanMethods(vexec_index_reuse_methods());
	RegisterCustomScanMethods(vexec_adaptive_methods());
	RegisterCustomScanMethods(vexec_trajectory_methods());
	RegisterCustomScanMethods(vexec_stream_window_methods());
	RegisterCustomScanMethods(vexec_foreign_window_methods());
}

const CustomScanMethods *
vexec_scan_methods(void)
{
	return &scan_methods;
}

const CustomScanMethods *
vexec_result_methods(void)
{
	return &result_methods;
}

const CustomScanMethods *
vexec_agg_methods(void)
{
	return &agg_methods;
}

const CustomScanMethods *
vexec_hashjoin_methods(void)
{
	return &hashjoin_methods;
}

const CustomScanMethods *
vexec_sort_methods(void)
{
	return &sort_methods;
}

const CustomScanMethods *
vexec_bitmapscan_methods(void)
{
	return &bitmapscan_methods;
}

const CustomScanMethods *
vexec_repart_methods(void)
{
	return &repart_methods;
}

const CustomScanMethods *
vexec_window_methods(void)
{
	return &window_methods;
}

const CustomScanMethods *
vexec_insert_methods(void)
{
	return &insert_methods;
}

const CustomScanMethods *
vexec_ingest_methods(void)
{
	return &ingest_methods;
}

const CustomScanMethods *
vexec_motion_send_methods(void)
{
	return &motion_send_methods;
}

const CustomScanMethods *
vexec_motion_recv_methods(void)
{
	return &motion_recv_methods;
}

const CustomScanMethods *
vexec_aggjoin_methods(void)
{
	return &aggjoin_methods;
}

/* Whether a plan node is one of vexec's vector nodes. */
bool
vexec_is_vector_node(Plan *plan)
{
	CustomScan *cscan;

	if (plan == NULL || !IsA(plan, CustomScan))
		return false;
	cscan = (CustomScan *) plan;
	return cscan->methods == &scan_methods || cscan->methods == &result_methods ||
		cscan->methods == &agg_methods || cscan->methods == &hashjoin_methods ||
		cscan->methods == &sort_methods || cscan->methods == &bitmapscan_methods ||
		cscan->methods == &repart_methods || cscan->methods == &window_methods ||
		cscan->methods == vexec_foreign_methods() ||
		cscan->methods == vexec_batch_input_methods() ||
		cscan->methods == &insert_methods || cscan->methods == &ingest_methods ||
		cscan->methods == &motion_send_methods || cscan->methods == &motion_recv_methods ||
		cscan->methods == vexec_set_project_methods() || cscan->methods == vexec_series_methods() ||
		cscan->methods == vexec_table_methods() || cscan->methods == vexec_udf_window_methods() ||
		cscan->methods == vexec_stream_window_methods();
}

/* Whether a plan state is one of vexec's vector nodes'. */
bool
vexec_is_vector_state(PlanState *ps)
{
	return ps != NULL && IsA(ps, CustomScanState) && vexec_is_vector_node(ps->plan);
}
