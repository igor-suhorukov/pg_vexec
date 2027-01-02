/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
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
 * parameters, parallel and pruning-aware appends stay in core. */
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
	return vexec_is_vector_state(ps) ? vexec_node_batchable((VexecNode *) ps) :
		vexec_custom_readable(ps);
}

/* The keys must already be materialized in the exact slot order expected
 * by Limit's equality program. Sort and StreamingWindow resolve child
 * rechecks, including a deferred lane at a window batch boundary. */
static bool
peer_input(PlanState *child)
{
	if (vexec_is_vector_state(child))
	{
		VexecNode  *node = (VexecNode *) child;

		if ((node->kind != VEXEC_NODE_SORT && node->kind != VEXEC_NODE_STREAM_WINDOW) ||
			child->plan->qual || !vexec_node_batchable(node))
			return false;
		foreach_node(TargetEntry, te, child->plan->targetlist)
			if (!IsA(te->expr, Var))
				return false;
		return true;
	}
	return vexec_custom_readable(child);
}

static bool
root_batches(PlanState *ps)
{
	if (IsA(ps, LimitState))
	{
		LimitState *state = (LimitState *) ps;
		Limit	   *plan = (Limit *) ps->plan;
		int64		bound = 0;

		if (plan->limitOption == LIMIT_OPTION_WITH_TIES)
			return !ps->instrument && !ps->plan->initPlan && !ps->plan->qual &&
				state->lstate == LIMIT_INITIAL && state->eqfunction && state->last_slot &&
				constant_bound(plan->limitOffset, &bound) &&
				constant_bound(plan->limitCount, &bound) &&
				peer_input(outerPlanState(ps));
	}
	return batch_inputs(ps);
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
		  root_batches(ps)));
}

/* Keep slice counters and column mappings across pulls. Each branch of
 * a synchronous Append owns its inner offsets and shares the outer ones.
 * The parent never holds a batch past the receiver callback. */
typedef struct EgressLeaf
{
	PlanState  *ps;
	int		   *colmap;
	VexecSlice *slice;
	VexecCustomInput *custom;
	struct EgressLeaf *next;
} EgressLeaf;

typedef struct EgressStream
{
	PlanState  *root;
	DestReceiver *dest;
	EgressLeaf *head;
	EgressLeaf **tail;
	int			ncols;
	LimitState *peers;
	TupleTableSlot *candidate;
	int64		skip;
	int64		take;
	bool		boundary;
	bool		done;
} EgressStream;

static void
collect_leaves(EgressStream *stream, PlanState *ps, int *colmap, VexecSlice *slice)
{
	PlanState  *input;

	check_stack_depth();
	input = projection_input(ps);
	if (input)
	{
		int		   *map = palloc_array(int, Max(stream->ncols, 1));

		for (int i = 0; i < stream->ncols; i++)
		{
			TargetEntry *tle = list_nth_node(TargetEntry, ps->plan->targetlist, colmap[i]);

			map[i] = ((Var *) tle->expr)->varattno - 1;
		}
		collect_leaves(stream, input, map, slice);
	}
	else if (IsA(ps, LimitState))
	{
		Limit	   *limit = (Limit *) ps->plan;
		VexecSlice *local = palloc_object(VexecSlice);

		*local = (VexecSlice) {0, PG_INT64_MAX, slice};
		constant_bound(limit->limitOffset, &local->skip);
		constant_bound(limit->limitCount, &local->take);
		collect_leaves(stream, outerPlanState(ps), colmap, local);
	}
	else if (IsA(ps, AppendState))
	{
		AppendState *a = (AppendState *) ps;

		for (int i = 0; i < a->as_nplans; i++)
			collect_leaves(stream, a->appendplans[i], colmap, slice);
	}
	else
	{
		EgressLeaf *leaf = palloc_object(EgressLeaf);

		*leaf = (EgressLeaf) {.ps = ps, .colmap = colmap, .slice = slice};
		if (!vexec_is_vector_state(ps))
		{
			leaf->custom = vexec_custom_input(ps);
			if (!leaf->custom)
				elog(ERROR, "custom scan batch binding changed after preflight");
		}
		*stream->tail = leaf;
		stream->tail = &leaf->next;
	}
}

static EgressStream *
start_stream(PlanState *root, TupleDesc desc, DestReceiver *dest)
{
	EgressStream *stream = palloc0_object(EgressStream);

	stream->root = root;
	stream->ncols = desc->natts;
	stream->dest = dest;
	stream->tail = &stream->head;
	if (IsA(root, LimitState) && ((Limit *) root->plan)->limitOption == LIMIT_OPTION_WITH_TIES)
	{
		Limit	   *plan = (Limit *) root->plan;
		PlanState  *scan = outerPlanState(root);

		stream->peers = (LimitState *) root;
		stream->candidate = ExecInitExtraTupleSlot(root->state, ExecGetResultType(scan), &TTSOpsVirtual);
		stream->take = PG_INT64_MAX;
		constant_bound(plan->limitOffset, &stream->skip);
		constant_bound(plan->limitCount, &stream->take);
		stream->done = stream->take == 0;
		collect_leaves(stream, scan, result_columns(root->plan, desc->natts), NULL);
	}
	else
		collect_leaves(stream, root, result_columns(root->plan, desc->natts), NULL);
	return stream;
}

/* Save only the keys of the boundary row. ExecCopySlot owns the Datums
 * across source batch resets. Use the executor's equality program for
 * collations, compound keys and grouping semantics of NULLs. */
static void
select_peers(EgressStream *stream, VexecBatch *batch)
{
	LimitState *state = stream->peers;
	Limit	   *plan = (Limit *) state->ps.plan;
	TupleTableSlot *slot = stream->candidate;

	for (int row = 0; row < batch->nrows; row++)
	{
		if (batch->selection && !vexec_bit(batch->selection, row))
			continue;
		if (!stream->done && !stream->skip)
		{
			if (stream->take && --stream->take)
				continue;
			ExecStoreAllNullTuple(slot);
			for (int k = 0; k < plan->uniqNumCols; k++)
			{
				int			j = plan->uniqColIdx[k] - 1;

				slot->tts_values[j] = vexec_vec_datum(batch, &batch->cols[j], row, &slot->tts_isnull[j]);
			}
			if (!stream->boundary)
			{
				ExecCopySlot(state->last_slot, slot);
				stream->boundary = true;
			}
			else
			{
				ExprContext *ecxt = state->ps.ps_ExprContext;

				ecxt->ecxt_innertuple = slot;
				ecxt->ecxt_outertuple = state->last_slot;
				stream->done = !ExecQualAndReset(state->eqfunction, ecxt);
			}
			ExecClearTuple(slot);
			if (!stream->done)
				continue;
		}
		else if (stream->skip)
			stream->skip--;
		if (!batch->selection)
			batch->selection = vexec_bitmap_alloc(batch, batch->nrows, true);
		vexec_bit_clear(batch->selection, row);
	}
}

static int64
next_visible(EgressStream *stream, void **sink, bool reset)
{
	while (stream->head && !stream->done)
	{
		EgressLeaf *leaf = stream->head;
		PlanState  *ps = leaf->ps;
		VexecBatch *batch;
		int64		rows;

		CHECK_FOR_INTERRUPTS();
		if (reset)
			ResetPerTupleExprContext(ps->state);
		if (vexec_slice_done(leaf->slice))
		{
			stream->head = leaf->next;
			continue;
		}
		batch = leaf->custom ? vexec_custom_next(leaf->custom, vexec_batch_rows) :
			vexec_next_batch(ps);
		if (!batch)
		{
			stream->head = leaf->next;
			continue;
		}
		Assert(!sink || !leaf->custom);
		if (stream->peers)
			select_peers(stream, batch);
		rows = sink ?
			vexec_ctas_send(*sink, stream->dest, (VexecNode *) ps, batch, leaf->colmap) :
			vexec_egress_send_batch(stream->dest, leaf->custom ? NULL : (VexecNode *) ps,
									batch, leaf->colmap, leaf->slice);
		if (rows)
			return rows;
	}
	return 0;
}

int64
vexec_egress_pull(void **cursor, PlanState *child, TupleDesc desc, DestReceiver *dest)
{
	EgressStream *stream = *cursor;
	MemoryContext old;
	int64		rows;

	vexec_egress_check_active();
	if (!vexec_egress_is_receiver(dest))
		elog(ERROR, "expected an Arrow egress receiver");
	if (!stream && (!root_batches(child) || child->state->es_use_parallel_mode ||
					!ScanDirectionIsForward(child->state->es_direction)))
		return -1;
	old = MemoryContextSwitchTo(child->state->es_query_cxt);
	if (!stream)
		*cursor = stream = start_stream(child, desc, dest);
	else if (stream->root != child || stream->dest != dest || stream->ncols != desc->natts)
		elog(ERROR, "changed Arrow stream binding");
	rows = next_visible(stream, NULL, false);
	/* Redo and wide columns can leave a partially filled IPC message. */
	dest->rShutdown(dest);
	MemoryContextSwitchTo(old);
	return rows;
}

static void
run_query(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
{
	EState	   *estate;
	PlanState  *ps;
	DestReceiver *dest;
	MemoryContext old;
	bool		parallel;
	EgressStream *stream;
	int64		rows;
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
	stream = start_stream(ps, queryDesc->tupDesc, dest);

	estate->es_direction = direction;
	parallel = queryDesc->plannedstmt->parallelModeNeeded;
	queryDesc->already_executed = true;
	estate->es_use_parallel_mode = parallel;
	if (parallel)
		EnterParallelMode();

	/* A CTAS destination can decline direct heap inserts. It still
	 * needs the CTAS receiver's slot fallback when its sink is NULL. */
	while ((rows = next_visible(stream, ctas ? &sink : NULL, true)) != 0)
		estate->es_processed += rows;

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
