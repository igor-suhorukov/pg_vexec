/* SPDX-License-Identifier: Apache-2.0 */
/*-------------------------------------------------------------------------
 *
 * run.c
 *	  ExecutorRun for a result that goes to the egress's receiver from a
 *	  vector node at the top of its plan: the node's batches go out as they
 *	  are made, with no row formed (pg_vector_executor.md §3.15, V10).
 *
 * PostgreSQL's executor hands a receiver a row a call
 * (PG19:src/backend/executor/execMain.c:1687-1797, ExecutePlan).  A vector
 * node hands a vector parent batches instead (exec/node.c,
 * vexec_next_batch), and the egress's receiver is such a parent: where the
 * statement's receiver is the egress's and its top node can hand up
 * batches, this hook runs the loop ExecutePlan would, a batch at a time.
 * It keeps what standard_ExecutorRun keeps around that loop -- the query's
 * memory context, its instrumentation, the receiver's startup and shutdown,
 * es_processed and es_total_processed, parallel mode, the nodes' shutdown
 * (execMain.c:318-398, 1687-1797) -- so that a portal, pg_stat_statements
 * and EXPLAIN ANALYZE see the statement as they see any other.
 *
 * For Arrow receivers this includes synchronous Append over eligible
 * children and nested constant Limits with optional OFFSET. The receiver
 * applies each slice to the visible rows of its own subtree. Runtime pruning and asynchronous or parallel
 * append scheduling remain with PostgreSQL.
 *
 * Everything else goes to the hook it took the place of, or to
 * standard_ExecutorRun: another receiver; a top node that hands up rows
 * only (VecAgg, a node with a lazy qual or target); a portal fetched a
 * count of rows at a time, or backward.  Hooks loaded after vexec's wrap
 * this one and run as usual; for the batches, those loaded before it are
 * passed over. Large text results from Gather and bitmap scans can use a
 * specialized destination while standard_ExecutorRun drives the statement.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/parallel.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "nodes/plannodes.h"

#include "vexec.h"
#include "vexec_resource.h"
#include "plan/feedback.h"
#include "egress/egress.h"
#include "exec/exec.h"
#include "exec/vector_udf.h"

static ExecutorRun_hook_type prev_executor_run = NULL;
static ExecutorStart_hook_type prev_executor_start;
static ExecutorFinish_hook_type prev_executor_finish;
static QueryDesc *running_query;

/* Include allocations in BeginCustomScan, nested SPI and the direct
 * egress loop regardless of preload order. The scope only identifies the
 * executing portal. Providers admit work lazily and own its lifetime. */
static inline const VexecLocalResources *
enter_resources(QueryDesc *query)
{
	const VexecLocalResources *local = vexec_local_resources();

	return local && local->enter(query) ? local : NULL;
}

static void
vexec_executor_start(QueryDesc *query, int eflags)
{
	const VexecLocalResources *local = enter_resources(query);

	if (!local)
	{
		prev_executor_start(query, eflags);
		return;
	}
	PG_TRY();
	{
		prev_executor_start(query, eflags);
	}
	PG_FINALLY();
	{
		local->leave();
	}
	PG_END_TRY();
}

static void
vexec_executor_finish(QueryDesc *query)
{
	const VexecLocalResources *local = enter_resources(query);

	if (!local)
	{
		prev_executor_finish(query);
		return;
	}
	PG_TRY();
	{
		prev_executor_finish(query);
	}
	PG_FINALLY();
	{
		local->leave();
	}
	PG_END_TRY();
}

PlanState *
vexec_running_plan(void)
{
	return running_query ? running_query->planstate : NULL;
}

/*
 * The result's columns in the top node's output, junk left out: the
 * receiver's tuple descriptor is the target list's without its junk
 * columns (execMain.c, InitPlan's junk filter).
 */
static int *
result_columns(Plan *plan, int ncols)
{
	int		   *colmap = palloc(sizeof(int) * Max(ncols, 1));
	ListCell   *lc;
	int			i = 0;
	int			k = 0;

	foreach(lc, plan->targetlist)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, lc);

		if (!tle->resjunk)
		{
			if (k >= ncols)
				elog(ERROR, "vexec egress: the top node has more result columns than its result");
			colmap[k++] = i;
		}
		i++;
	}
	if (k != ncols)
		elog(ERROR, "vexec egress: the top node has %d result columns, its result %d", k, ncols);
	return colmap;
}

/* Only bypass passthrough nodes with no executor-time decisions. Bind
 * parameters, WITH TIES, parallel and pruning-aware appends stay in core. */
static bool
constant_bound(Node *expr, int64 *value)
{
	if (!expr)
		return true;
	if (!IsA(expr, Const) || ((Const *) expr)->consttype != INT8OID)
		return false;
	if (!((Const *) expr)->constisnull)
		*value = DatumGetInt64(((Const *) expr)->constvalue);
	return *value >= 0;
}

/* Reorder and repeat output columns by composing slot indexes. A
 * SubqueryScan uses its own scanrelid, a Result uses OUTER_VAR. Never
 * bypass an expression, a filter or a one-time qualification. */
static PlanState *
projection_input(PlanState *ps)
{
	PlanState  *child;
	int			source;
	TupleDesc	desc;

	if (ps->instrument || ps->plan->qual || ps->plan->initPlan)
		return NULL;
	if (IsA(ps, ResultState) && !((Result *) ps->plan)->resconstantqual)
	{
		child = outerPlanState(ps);
		source = OUTER_VAR;
	}
	else if (IsA(ps, SubqueryScanState))
	{
		child = ((SubqueryScanState *) ps)->subplan;
		source = ((SubqueryScan *) ps->plan)->scan.scanrelid;
	}
	else
		return NULL;
	if (!child)
		return NULL;
	desc = ExecGetResultType(child);
	foreach_ptr(TargetEntry, tle, ps->plan->targetlist)
	{
		Var		   *v = (Var *) tle->expr;
		Form_pg_attribute attr;

		if (!IsA(v, Var) || v->varno != source || v->varlevelsup ||
			v->varattno < 1 || v->varattno > desc->natts)
			return NULL;
		attr = TupleDescAttr(desc, v->varattno - 1);
		if (attr->attisdropped || attr->atttypid != v->vartype || attr->atttypmod != v->vartypmod)
			return NULL;
	}
	return child;
}

static bool
batch_inputs(PlanState *ps)
{
	PlanState  *input;

	check_stack_depth();
	input = projection_input(ps);
	if (input)
		return batch_inputs(input);
	if (IsA(ps, LimitState))
	{
		Limit	   *limit = (Limit *) ps->plan;
		int64		bound = 0;

		if (ps->instrument || limit->limitOption != LIMIT_OPTION_COUNT ||
			!constant_bound(limit->limitOffset, &bound) || !constant_bound(limit->limitCount, &bound))
			return false;
		return batch_inputs(outerPlanState(ps));
	}
	if (IsA(ps, AppendState))
	{
		AppendState *a = (AppendState *) ps;

		if (ps->instrument || a->as_nasyncplans || a->as_prune_state ||
			ps->plan->parallel_aware || a->as_pstate || a->as_begun)
			return false;
		for (int i = 0; i < a->as_nplans; i++)
		{
			PlanState  *child = a->appendplans[i];

			if (!batch_inputs(child) ||
				list_length(child->plan->targetlist) != list_length(ps->plan->targetlist))
				return false;
		}
		return true;
	}
	return vexec_is_vector_state(ps) && vexec_node_batchable((VexecNode *) ps);
}

/* Whether this run goes a batch at a time. */
static bool
runs_batches(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
{
	PlanState  *ps = queryDesc->planstate;

	return (vexec_egress_is_receiver(queryDesc->dest) || vexec_ctas_pending(queryDesc)) &&
		queryDesc->operation == CMD_SELECT &&
		ScanDirectionIsForward(direction) && count == 0 &&
		!queryDesc->already_executed &&
		(vexec_is_vector_state(ps) ? vexec_node_batchable((VexecNode *) ps) :
		 (vexec_egress_is_receiver(queryDesc->dest) && !queryDesc->plannedstmt->parallelModeNeeded &&
		  batch_inputs(ps)));
}

static void
send_tree(QueryDesc *query, PlanState *ps, int *colmap, VexecSlice *slice, void **sink)
{
	EState	   *estate = query->estate;
	DestReceiver *dest = query->dest;
	PlanState  *input;

	check_stack_depth();
	input = projection_input(ps);
	if (input)
	{
		int			n = query->tupDesc->natts;
		int		   *map = palloc_array(int, Max(n, 1));

		for (int i = 0; i < n; i++)
		{
			TargetEntry *tle = list_nth_node(TargetEntry, ps->plan->targetlist, colmap[i]);

			map[i] = ((Var *) tle->expr)->varattno - 1;
		}
		send_tree(query, input, map, slice, sink);
		pfree(map);
	}
	else if (IsA(ps, LimitState))
	{
		Limit	   *limit = (Limit *) ps->plan;
		VexecSlice local = {0, PG_INT64_MAX, slice};

		constant_bound(limit->limitOffset, &local.skip);
		constant_bound(limit->limitCount, &local.take);
		send_tree(query, outerPlanState(ps), colmap, &local, sink);
	}
	else if (IsA(ps, AppendState))
	{
		AppendState *a = (AppendState *) ps;

		for (int i = 0; i < a->as_nplans && !vexec_slice_done(slice); i++)
			send_tree(query, a->appendplans[i], colmap, slice, sink);
	}
	else
	{
		while (!vexec_slice_done(slice))
		{
			VexecBatch *batch;

			ResetPerTupleExprContext(estate);
			batch = vexec_next_batch(ps);
			if (batch == NULL)
				break;
			estate->es_processed += sink ?
				vexec_ctas_send(*sink, dest, (VexecNode *) ps, batch, colmap) :
				vexec_egress_send_batch(dest, (VexecNode *) ps, batch, colmap, slice);
		}
	}
}

static void
run_query(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
{
	EState	   *estate;
	PlanState  *ps;
	DestReceiver *dest;
	MemoryContext old;
	bool		parallel;
	int		   *colmap;
	bool ctas;
	void *sink = NULL;

	if (!runs_batches(queryDesc, direction, count))
	{
		if (prev_executor_run)
			prev_executor_run(queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);
		return;
	}

	estate = queryDesc->estate;
	ps = queryDesc->planstate;
	dest = queryDesc->dest;
	ctas = vexec_ctas_pending(queryDesc);
	Assert(!(estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY));

	old = MemoryContextSwitchTo(estate->es_query_cxt);
	if (queryDesc->query_instr)
		InstrStart(queryDesc->query_instr);
	estate->es_processed = 0;
	if (ctas) sink = vexec_ctas_begin(dest, queryDesc->tupDesc);
	else dest->rStartup(dest, CMD_SELECT, queryDesc->tupDesc);
	colmap = result_columns(ps->plan, queryDesc->tupDesc->natts);

	estate->es_direction = direction;
	parallel = queryDesc->plannedstmt->parallelModeNeeded;
	queryDesc->already_executed = true;
	estate->es_use_parallel_mode = parallel;
	if (parallel)
		EnterParallelMode();

	/* A CTAS destination can decline direct heap inserts. It still
	 * needs the CTAS receiver's slot fallback when its sink is NULL. */
	send_tree(queryDesc, ps, colmap, NULL, ctas ? &sink : NULL);

	if (!(estate->es_top_eflags & EXEC_FLAG_BACKWARD))
		ExecShutdownNode(ps);
	if (parallel)
		ExitParallelMode();

	estate->es_total_processed += estate->es_processed;
	if (ctas) vexec_ctas_end(sink);
	dest->rShutdown(dest);
	if (queryDesc->query_instr)
		InstrStop(queryDesc->query_instr);
	MemoryContextSwitchTo(old);
}

/* A WINDOW entry point can look up its public WindowAgg plan. Nested SPI
 * and error unwinding must restore the caller's query. */
static void
vexec_executor_run(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
{
	QueryDesc  *saved = running_query;
	DestReceiver *dest = queryDesc->dest;
	const VexecLocalResources *local = enter_resources(queryDesc);

	running_query = queryDesc;
	PG_TRY();
	{
		/* Only replace the receiver immediately above standard_ExecutorRun.
		 * An earlier hook may require the original receiver's private state. */
		if (!prev_executor_run && !saved && dest && count == 0 && ScanDirectionIsForward(direction) &&
			(vexec_mode == VEXEC_MODE_AUTO || vexec_mode == VEXEC_MODE_FORCE) &&
			(dest->mydest == DestRemote || dest->mydest == DestRemoteExecute))
			queryDesc->dest = vexec_remote_receiver(queryDesc);
		if ((vexec_join_feedback || vexec_enable_bridge_feedback) && !saved &&
			vexec_mode == VEXEC_MODE_AUTO && queryDesc->operation == CMD_SELECT &&
			count == 0 && ScanDirectionIsForward(direction) && !queryDesc->already_executed)
		{
			VexecBridgeSample *bridge = vexec_enable_bridge_feedback ?
				vexec_bridge_begin(queryDesc) : NULL;

			if (vexec_join_feedback)
				vexec_feedback_sample(queryDesc, true);
			run_query(queryDesc, direction, count);
			if (bridge)
				vexec_bridge_end(bridge);
			if (vexec_join_feedback)
				vexec_feedback_sample(queryDesc, false);
		}
		else
			run_query(queryDesc, direction, count);
	}
	PG_FINALLY();
	{
		if (!prev_executor_run)
			queryDesc->dest = dest;
		running_query = saved;
		if (local)
			local->leave();
	}
	PG_END_TRY();
}

void
vexec_egress_run_install(void)
{
	prev_executor_start = ExecutorStart_hook ? ExecutorStart_hook : standard_ExecutorStart;
	ExecutorStart_hook = vexec_executor_start;
	prev_executor_finish = ExecutorFinish_hook ? ExecutorFinish_hook : standard_ExecutorFinish;
	ExecutorFinish_hook = vexec_executor_finish;
	prev_executor_run = ExecutorRun_hook;
	ExecutorRun_hook = vexec_executor_run;
	vexec_ctas_install();
}
