/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* The FDW owns the remote cursor for both the column and slot interfaces. */
#include "postgres.h"

#include "commands/explain_format.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "optimizer/optimizer.h"
#include "plan/plan.h"

#include "vexec.h"
#include "vexec_custom.h"
#include "exec/fdw_adapter.h"
#include "batch/batch.h"
#include "exec/exec.h"

typedef struct ForeignBatchState
{
	VexecNode	node;
	PlanState  *child;
	const VexecFdwRoutine *reader;
	const VexecFdwRoutineV2 *native;
	VexecCustomInput *custom;
	const VexecFdwAdapter *adapter;
	MemoryContext adapter_context;
	void	   *adapter_state;
	VexecFdwRequest *request;
	uint64		borrowed;
	uint64		batches;
	uint64		rows;
	uint64		declines;
	uint64		dictionaries;
	uint64		selections;
	int64		remaining;
	int64		initial_demand;
	int64		calls;
	int64		ordered_batches;
	int64		peer_reads;
	int			max_request;
	const VexecFdwCapabilities *caps;
	bool		ordered;
	bool		single;
	bool		started;
	bool		done;
} ForeignBatchState;

/* Consumers refine selections in place (e.g. for OFFSET). The producer
 * may reuse a shared, immutable visibility bitmap for several readers. */
static void
import_selection(VexecBatch *in, const uint64 *visible)
{
	int			n = in->nrows;

	in->selection = NULL;
	if (visible && n)
	{
		in->selection = vexec_bits_copy(in, visible, n);
		if (n % 64)
			in->selection[n / 64] &= (UINT64CONST(1) << (n % 64)) - 1;
	}
}

static void
import_column(VexecBatch *in, VexecVec *v, const VexecColumn *c, int n)
{
	VexecShape	shapes[VEXEC_NUM_LAYOUTS];
	int			num = vexec_type_shapes(v->type, shapes, lengthof(shapes));
	bool		ok = false;

	v->shape.layout = c->layout;
	v->shape.arrow_values = c->arrow_values;
	v->shape.scale = c->scale;
	v->shape.width = c->width;
	v->shape.stride = c->stride;
	for (int i = 0; i < num; i++)
		if (vexec_shape_equal(&shapes[i], &v->shape))
		{
			v->shape = shapes[i];
			ok = true;
			break;
		}
	if (!ok || c->encoding > VEXEC_DICT || c->flags)
		elog(ERROR, "invalid foreign column layout for type %u", v->type->typid);
	v->encoding = c->encoding;
	v->nvalues = c->encoding == VEXEC_CONST ? 1 : n;
	v->validity = (uint64 *) c->validity;
	if (c->encoding == VEXEC_DICT)
	{
		if (!c->dictionary || c->dictionary->encoding != VEXEC_FLAT ||
			!c->codes || c->ndictionary <= 0)
			elog(ERROR, "invalid foreign dictionary");
		for (int i = 0; i < n; i++)
			if ((uint32) c->codes[i] >= c->ndictionary)
				elog(ERROR, "invalid foreign dictionary index");
		v->codes = (int32 *) c->codes;
		v->dictionary = vexec_batch_alloc0(in, sizeof(VexecVec));
		v->dictionary->type = v->type;
		import_column(in, v->dictionary, c->dictionary, c->ndictionary);
		v->shape = v->dictionary->shape;
		if (v->dictionary->validity)
			for (int i = 0; i < c->ndictionary; i++)
				if (!vexec_bit(v->dictionary->validity, i))
					elog(ERROR, "NULL foreign dictionary entry");
		return;
	}
	if (!c->values || c->nbuffers < 0 ||
		(c->nbuffers && !c->buffers) ||
		(c->layout == VEXEC_OFFSETS && (c->nbuffers != 1 || !c->buffer_sizes)) ||
		(c->layout == VEXEC_VIEW && c->nbuffers && !c->buffer_sizes))
		elog(ERROR, "invalid foreign column buffers");
	if (c->layout == VEXEC_OFFSETS)
	{
		const int32 *offset = c->values;

		if (offset[0] < 0 || offset[v->nvalues] > c->buffer_sizes[0] ||
			(offset[v->nvalues] && !c->buffers[0]))
			elog(ERROR, "invalid foreign byte buffer");
		for (int i = 0; i < v->nvalues; i++)
			if (offset[i] > offset[i + 1])
				elog(ERROR, "invalid foreign column offsets");
	}
	v->values = (void *) c->values;
	v->buffers = (char **) c->buffers;
	v->buffer_sizes = (int64 *) c->buffer_sizes;
	v->nbuffers = c->nbuffers;
	v->datums = (Datum *) c->datums;
}

/* A registered CustomScan owns its complete result. Keep the same
 * layout validation, instrumentation and buffer lifetime as FDW v2,
 * without interpreting its private state as a foreign scan. */
struct VexecCustomInput
{
	PlanState  *child;
	const VexecCustomRoutine *reader;
	VexecFdwRequest *request;
	VexecBatch *batch;
	uint64		borrowed;
};

static VexecCustomInput *
bind_custom_input(PlanState *ps, bool probe)
{
	const VexecCustomRoutine *reader = vexec_custom_lookup(ps->plan);
	TupleDesc	desc;
	VexecCustomInput *input;
	VexecType **types;

	if (!reader || !IsA(ps, CustomScanState) || ps->plan->parallel_aware ||
		ps->plan->async_capable || ps->plan->qual || ps->plan->initPlan)
		return NULL;
	desc = ExecGetResultType(ps);
	input = palloc0_object(VexecCustomInput);
	input->child = ps;
	input->reader = reader;
	input->request = palloc0_array(VexecFdwRequest, Max(desc->natts, 1));
	types = palloc_array(VexecType *, Max(desc->natts, 1));
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(desc, i);
		VexecShape	shapes[VEXEC_NUM_LAYOUTS];
		int			n;

		if (attr->attisdropped)
			return NULL;
		types[i] = vexec_type_make(attr->atttypid, attr->atttypmod, attr->attcollation);
		n = vexec_type_shapes(types[i], shapes, lengthof(shapes));
		input->request[i].attnum = i + 1;
		for (int j = 0; j < n; ++j)
			input->request[i].layouts |= 1U << shapes[j].layout;
	}
	if (!reader->available((CustomScanState *) ps, desc->natts, input->request))
		return NULL;
	if (!probe)
		input->batch = vexec_batch_create(CurrentMemoryContext, desc->natts, types);
	return input;
}

VexecCustomInput *
vexec_custom_input(PlanState *ps)
{
	return bind_custom_input(ps, false);
}

/* Preflight all branches of an Append before taking the first row. */
bool
vexec_custom_readable(PlanState *ps)
{
	MemoryContext tmp;
	MemoryContext old;
	bool		ok;

	if (!vexec_custom_lookup(ps->plan))
		return false;
	tmp = AllocSetContextCreate(CurrentMemoryContext, "Custom scan batch probe", ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(tmp);
	ok = bind_custom_input(ps, true) != NULL;
	MemoryContextSwitchTo(old);
	MemoryContextDelete(tmp);
	return ok;
}

VexecBatch *
vexec_custom_next(VexecCustomInput *input, int room)
{
	PlanState  *ps = input->child;
	VexecBatch *in = input->batch;
	VexecSourceBatch batch = {0};
	MemoryContext old;
	int			n;

	CHECK_FOR_INTERRUPTS();
	if (ps->chgParam)
		ExecReScan(ps);
	vexec_batch_reset(in);
	if (ps->instrument)
		InstrStartNode(ps->instrument);
	old = MemoryContextSwitchTo(in->mcxt);
	batch.columns = palloc0_array(VexecColumn, Max(in->ncols, 1));
	n = input->reader->next((CustomScanState *) ps, room, in->ncols, input->request, &batch);
	MemoryContextSwitchTo(old);
	if (n < 0 || n > room || !batch.columns)
		elog(ERROR, "invalid custom scan batch size %d", n);
	if (ps->instrument)
		InstrStopNode(ps->instrument, n);
	if (!n)
		return NULL;
	if (batch.owner)
		input->borrowed++;
	in->nrows = n;
	import_selection(in, batch.visible);
	for (int i = 0; i < in->ncols; i++)
		import_column(in, &in->cols[i], &batch.columns[i], n);
	return in;
}

static void
end_adapter(ForeignBatchState *s)
{
	if (s->adapter_state && s->adapter->end)
		s->adapter->end(s->adapter_state);
	s->adapter_state = NULL;
	if (s->adapter_context)
		MemoryContextReset(s->adapter_context);
}

static void
notify_demand(ForeignBatchState *s, int room)
{
	if (s->caps && s->caps->set_demand)
	{
		VexecFdwDemand demand = {
			.room = room, .ordered = s->ordered,
			.defer_decode = s->ordered && (s->caps->flags & VEXEC_FDW_DEFERRED_DECODE),
			.remaining = s->remaining
		};

		s->caps->set_demand((ForeignScanState *) s->child, s->adapter_state, &demand);
	}
}

static bool
read_native(ForeignBatchState *s, VexecBatch *in, int room)
{
	PlanState  *child = s->child;
	VexecSourceBatch batch = {0};
	MemoryContext old;
	int			count;

	if (child->chgParam)
		ExecReScan(child);
	CHECK_FOR_INTERRUPTS();
	if (child->instrument)
		InstrStartNode(child->instrument);
	old = MemoryContextSwitchTo(in->mcxt);
	batch.columns = palloc0_array(VexecColumn, Max(in->ncols, 1));
	if (s->adapter)
	{
		if (!s->adapter_state)
		{
			MemoryContextSwitchTo(s->adapter_context);
			s->adapter_state = s->adapter->begin((ForeignScanState *) child, in->ncols, s->request);
			MemoryContextSwitchTo(in->mcxt);
		}
		if (s->adapter_state)
			notify_demand(s, room);
		count = s->adapter_state ? s->adapter->next(s->adapter_state, room, &batch) : -1;
	}
	else
	{
		notify_demand(s, room);
		count = s->native->next((ForeignScanState *) child, room, in->ncols,
								s->request, &batch);
	}
	MemoryContextSwitchTo(old);
	if (child->instrument)
		InstrStopNode(child->instrument, Max(0, count));
	if (count == -1 && !s->started)
	{
		s->declines++;
		end_adapter(s);
		s->adapter = NULL;
		s->native = NULL;
		s->caps = NULL;
		return false;
	}
	if (count < 0 || count > room || !batch.columns)
		elog(ERROR, "invalid native foreign batch");
	if (batch.owner)
		s->borrowed++;
	in->nrows = count;
	import_selection(in, batch.visible);
	if (count && batch.visible)
		s->selections++;
	for (int i = 0; count && i < in->ncols; i++)
	{
		import_column(in, &in->cols[i], &batch.columns[i], count);
		if (batch.columns[i].encoding == VEXEC_DICT)
			s->dictionaries++;
	}
	return true;
}

static bool
read_columns(ForeignBatchState *s, VexecBatch *in)
{
	PlanState  *child = s->child;
	VexecFdwColumn *cols;
	MemoryContext old;
	int			count;
	int			index = 0;

	if (child->chgParam)
		ExecReScan(child);
	CHECK_FOR_INTERRUPTS();
	if (child->instrument)
		InstrStartNode(child->instrument);
	old = MemoryContextSwitchTo(in->mcxt);
	cols = palloc0_array(VexecFdwColumn, Max(1, in->ncols));
	foreach_ptr(TargetEntry, tle, child->plan->targetlist)
	{
		VexecFdwColumn *col = &cols[index++];

		col->attnum = castNode(Var, tle->expr)->varattno;
		col->values = palloc_array(Datum, in->room);
		col->nulls = palloc0_array(bool, in->room);
	}
	notify_demand(s, in->room);
	count = s->reader->next((ForeignScanState *) child, in->room, in->ncols, cols);
	MemoryContextSwitchTo(old);
	if (child->instrument)
		InstrStopNode(child->instrument, Max(count, 0));
	if (count == -1 && !s->started)
	{
		s->declines++;
		s->reader = NULL;
		s->caps = NULL;
		return false;
	}
	if (count < 0 || count > in->room)
		elog(ERROR, "invalid foreign batch size %d", count);
	for (int j = 0; j < in->ncols; ++j)
	{
		VexecVec   *v = &in->cols[j];

		for (int i = 0; i < count; ++i)
			vexec_vec_write_build(in, v, i, &cols[j].values[i], cols[j].nulls[i]);
		v->nvalues = count;
	}
	in->nrows = count;
	return true;
}

/* The parent Limit has evaluated these already. Never invoke a parameter
 * hook, volatile count or subplan again. Use single rows for opaque bounds. */
static bool
bound_value(Node *b, EState *estate, int64 *value)
{
	if (!b)
		return true;
	if (IsA(b, Const))
	{
		Const	   *c = (Const *) b;

		if (!c->constisnull)
			*value = DatumGetInt64(c->constvalue);
		return true;
	}
	if (IsA(b, Param))
	{
		int			id = ((Param *) b)->paramid;
		ParamListInfo params = estate->es_param_list_info;

		if (params && !params->paramFetch && id > 0 && id <= params->numParams)
		{
			ParamExternData *p = &params->params[id - 1];

			if (p->ptype != INT8OID)
				return false;
			if (!p->isnull)
				*value = DatumGetInt64(p->value);
			return true;
		}
	}
	return false;
}

static int64
fetch_budget(VexecNode *node)
{
	List	   *bounds = castNode(CustomScan, node->css.ss.ps.plan)->custom_private;
	EState	   *estate = node->css.ss.ps.state;
	int64		count = PG_INT64_MAX;
	int64		offset = 0;

	if (!bounds)
		return count;
	if (!bound_value(linitial(bounds), estate, &count) ||
		!bound_value(lsecond(bounds), estate, &offset))
		return 0;
	if (count < 0 || offset < 0 || count > PG_INT64_MAX - offset)
		return PG_INT64_MAX;
	return count + offset;
}

static bool
foreign_fetch(VexecNode *node)
{
	ForeignBatchState *s = (ForeignBatchState *) node;
	VexecBatch *in = node->in;

	int			room;

	if (s->done)
		return false;
	if (!s->started)
		s->remaining = s->initial_demand = fetch_budget(node);
	/* After reaching a known bound, a Limit can ask for further
	 * peers. A reader that already fetched a whole frame can hand us
	 * its remaining lanes without advancing beyond that frame. */
	room = Min(vexec_batch_rows, Max(INT64CONST(1), s->remaining));
	if (s->single)
		room = 1;
	else if (!s->remaining && s->initial_demand > 0 && s->custom && !s->ordered &&
			 vexec_custom_whole_frames(s->custom->reader))
	{
		s->peer_reads++;
		room = vexec_batch_rows;
	}
	s->calls++;
	s->max_request = Max(room, s->max_request);
	if (s->custom)
	{
		if (!vexec_custom_next(s->custom, room))
		{
			s->done = true;
			return false;
		}
		goto ready;
	}
	vexec_batch_reset(in);
	if ((s->native || s->adapter) && read_native(s, in, room))
		goto ready;
	if (!s->native && !s->adapter && s->declines && s->ordered)
	{
		s->single = true;
		room = 1;
	}
	vexec_batch_begin_rows_limit(in, room);
	if (!s->reader || !read_columns(s, in))
	{
		if (s->ordered && s->declines)
		{
			s->single = true;
			in->room = 1;
		}
		while (in->nrows < in->room)
		{
			TupleTableSlot *slot = ExecProcNode(s->child);

			if (TupIsNull(slot))
			{
				s->done = true;
				break;
			}
			slot_getallattrs(slot);
			vexec_batch_add_values(in, slot->tts_values, slot->tts_isnull);
		}
	}
ready:
	s->started = true;
	if (!in->nrows)
	{
		s->done = true;
		return false;
	}
	/* A streaming window can consume batches directly. Count physical
	 * lanes conservatively, including filtered rows. */
	if (list_length(castNode(CustomScan, node->css.ss.ps.plan)->custom_private) == 3)
		s->remaining = Max(0, s->remaining - in->nrows);
	if (s->ordered && in->nrows > 1)
		s->ordered_batches++;
	s->rows += in->nrows;
	s->batches++;
	if (s->custom || s->native || s->adapter)
		node->in_kept = vexec_batch_apply_config_keep_bytes(in, &node->layout);
	else
		vexec_batch_apply_config(in, &node->layout);
	return true;
}

static void
foreign_begin(CustomScanState *css, EState *estate, int eflags)
{
	ForeignBatchState *s = (ForeignBatchState *) css;
	VexecNode  *node = &s->node;
	Plan	   *plan = css->ss.ps.plan;
	TupleDesc	desc = css->ss.ss_ScanTupleSlot->tts_tupleDescriptor;
	VexecType **types = palloc_array(VexecType *, Max(1, desc->natts));

	vexec_node_begin(node, estate);
	s->child = ExecInitNode(outerPlan(plan), estate, eflags);
	outerPlanState(css) = s->child;
	if (IsA(s->child, CustomScanState))
		s->custom = vexec_custom_input(s->child);
	else if (!s->child->plan->qual)
	{
		FdwRoutine *fdw = castNode(ForeignScanState, s->child)->fdwroutine;

		s->native = vexec_fdw_lookup_v2(fdw);
		s->reader = vexec_fdw_lookup(fdw);
		if (!s->native && !s->reader)
			s->adapter = vexec_fdw_adapter(fdw);
		s->caps = vexec_reader_capabilities(fdw, s->adapter);
		if (s->adapter)
			s->adapter_context = AllocSetContextCreate(node->mcxt, "foreign batch adapter",
													 ALLOCSET_SMALL_SIZES);
		s->request = palloc0_array(VexecFdwRequest, Max(1, desc->natts));
	}
	node->label = IsA(s->child, CustomScanState) ? "Vec Batch Input" : "Vec Foreign Scan";
	node->fetch = foreign_fetch;
	node->input_varno = INDEX_VAR;
	node->ninput = desc->natts;
	node->input_attnos = palloc_array(AttrNumber, Max(1, desc->natts));
	for (int i = 0; i < desc->natts; ++i)
	{
		Form_pg_attribute att = TupleDescAttr(desc, i);

		types[i] = vexec_type_make(att->atttypid, att->atttypmod, att->attcollation);
		node->input_attnos[i] = i + 1;
		if (s->native || s->adapter)
		{
			VexecShape	shapes[VEXEC_NUM_LAYOUTS];
			int			n = vexec_type_shapes(types[i], shapes, lengthof(shapes));
			TargetEntry *tle = list_nth_node(TargetEntry, s->child->plan->targetlist, i);

			s->request[i].attnum = castNode(Var, tle->expr)->varattno;
			for (int j = 0; j < n; j++)
				s->request[i].layouts |= 1U << shapes[j].layout;
		}
	}
	node->input_slot = css->ss.ss_ScanTupleSlot;
	node->in = s->custom ? s->custom->batch : vexec_batch_create(node->mcxt, desc->natts, types);
	vexec_node_compile(node, plan->qual, plan->targetlist);
	{
		bool		effects = contain_volatile_functions((Node *) plan->qual) ||
			contain_volatile_functions((Node *) plan->targetlist);
		bool		errors = vexec_expr_may_raise((Node *) plan->qual) ||
			vexec_expr_may_raise((Node *) plan->targetlist);
		bool		may_raise = s->native ? s->native->may_raise : s->adapter ? s->adapter->may_raise : !s->reader;

		s->ordered = effects || errors;
		s->single = vexec_fdw_single_read(s->caps ? s->caps->flags : 0, may_raise, effects, errors);
	}
	if (s->ordered)
		node->adaptive = false;
}

static TupleTableSlot *
foreign_exec(CustomScanState *css)
{
	ForeignBatchState *s = (ForeignBatchState *) css;
	TupleTableSlot *slot = vexec_node_exec(&s->node);

	if (!TupIsNull(slot) && s->remaining > 0)
		s->remaining--;
	return slot;
}

static void
foreign_rescan(CustomScanState *css)
{
	ForeignBatchState *s = (ForeignBatchState *) css;

	vexec_batch_reset(s->node.in);
	end_adapter(s);
	if (!s->child->chgParam)
		ExecReScan(s->child);
	s->done = s->started = false;
	vexec_node_rescan(&s->node);
}

static void
foreign_end(CustomScanState *css)
{
	ForeignBatchState *s = (ForeignBatchState *) css;

	vexec_batch_reset(s->node.in);
	end_adapter(s);
	ExecEndNode(s->child);
	vexec_node_end(&s->node);
}

static void
foreign_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	ForeignBatchState *s = (ForeignBatchState *) css;

	vexec_node_explain(&s->node, ancestors, es);
	if (IsA(s->child, CustomScanState))
	{
		ExplainPropertyText("Custom Input", s->custom ? "columns" : "slots", es);
		if (es->analyze)
		{
			ExplainPropertyUInteger("Input Batches", NULL, s->batches, es);
			ExplainPropertyUInteger("Input Rows Read", NULL, s->rows, es);
			if (s->custom)
			{
				ExplainPropertyUInteger("Borrowed Batches", NULL, s->custom->borrowed, es);
				if (vexec_custom_whole_frames(s->custom->reader) && es->verbose)
					ExplainPropertyInteger("Peer frame reads", NULL, s->peer_reads, es);
			}
		}
		return;
	}
	ExplainPropertyText("Foreign Input", s->native || s->adapter || s->reader ? "FDW columns" : "FDW slots", es);
	if (s->ordered)
		ExplainPropertyBool("Ordered Foreign Evaluation", true, es);
	if (s->caps && (s->caps->flags & VEXEC_FDW_SAFE_READAHEAD))
		ExplainPropertyBool("Safe Read Ahead", true, es);
	if (s->caps && (s->caps->flags & VEXEC_FDW_EXACT_DEMAND))
		ExplainPropertyBool("Exact Foreign Demand", true, es);
	if (s->caps && (s->caps->flags & VEXEC_FDW_DEFERRED_DECODE))
		ExplainPropertyBool("Deferred Decode", s->ordered, es);
	if (s->caps && (s->caps->flags & VEXEC_FDW_ORDERED_ERRORS))
		ExplainPropertyBool("Ordered Source Errors", true, es);
	if (s->single)
		ExplainPropertyBool("Ordered Foreign Reads", true, es);
	if (es->analyze)
	{
		if (s->started && s->initial_demand < PG_INT64_MAX)
			ExplainPropertyInteger("Initial Foreign Demand", NULL, s->initial_demand, es);
		ExplainPropertyInteger("Foreign Fetch Calls", NULL, s->calls, es);
		if (s->ordered)
			ExplainPropertyInteger("Ordered Multirow Batches", NULL, s->ordered_batches, es);
		ExplainPropertyUInteger("Foreign Batches", NULL, s->batches, es);
		ExplainPropertyUInteger("Foreign Rows Read", NULL, s->rows, es);
		ExplainPropertyInteger("Maximum Fetch Rows", NULL, s->max_request, es);
		if (s->declines)
			ExplainPropertyUInteger("Batch Reader Declines", NULL, s->declines, es);
		if (s->dictionaries)
			ExplainPropertyUInteger("Dictionary Columns", NULL, s->dictionaries, es);
		if (s->selections)
			ExplainPropertyUInteger("Selection Batches", NULL, s->selections, es);
	}
	if (es->analyze && s->borrowed)
		ExplainPropertyUInteger("Borrowed Batches", NULL, s->borrowed, es);
	if (s->adapter)
		ExplainPropertyText("Foreign Adapter", s->adapter->name, es);
	if (s->native || s->adapter || s->reader)
		ExplainPropertyInteger("Foreign Batch API", NULL, s->reader && !s->native ? 1 : 2, es);
}

const CustomExecMethods *
vexec_foreign_exec_methods(void)
{
	static const CustomExecMethods methods = {
		.CustomName = VEXEC_FOREIGN_NAME,
		.BeginCustomScan = foreign_begin,
		.ExecCustomScan = foreign_exec,
		.ReScanCustomScan = foreign_rescan,
		.EndCustomScan = foreign_end,
		.ExplainCustomScan = foreign_explain,
	};

	return &methods;
}

const CustomExecMethods *
vexec_batch_input_exec_methods(void)
{
	static const CustomExecMethods methods = {
		.CustomName = VEXEC_CUSTOM_INPUT_NAME,
		.BeginCustomScan = foreign_begin,
		.ExecCustomScan = foreign_exec,
		.ReScanCustomScan = foreign_rescan,
		.EndCustomScan = foreign_end,
		.ExplainCustomScan = foreign_explain,
	};

	return &methods;
}

static Node *
create_foreign_state(CustomScan *scan)
{
	ForeignBatchState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->node.kind = VEXEC_NODE_INGEST;
	s->node.css.methods = scan->methods == vexec_batch_input_methods() ?
		vexec_batch_input_exec_methods() : vexec_foreign_exec_methods();
	return (Node *) s;
}

const CustomScanMethods *
vexec_batch_input_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = VEXEC_CUSTOM_INPUT_NAME,
		.CreateCustomScanState = create_foreign_state,
	};

	return &methods;
}

const CustomScanMethods *
vexec_foreign_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = VEXEC_FOREIGN_NAME,
		.CreateCustomScanState = create_foreign_state,
	};

	return &methods;
}
