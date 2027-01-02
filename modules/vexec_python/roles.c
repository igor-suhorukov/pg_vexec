/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Role-specific SQL entry points built on the public host buffer interfaces. */
#include "postgres.h"
#include "catalog/pg_type_d.h"
#include "nodes/parsenodes.h"
#include "utils/lsyscache.h"
#include "windowapi.h"

#include "bridge.h"
#include "vexec_table.h"
#include "vexec_window.h"

PG_FUNCTION_INFO_V1(vexec_python_final);
PG_FUNCTION_INFO_V1(vexec_python_window);
PG_FUNCTION_INFO_V1(vexec_python_window_frames);
PG_FUNCTION_INFO_V1(vexec_python_table);

static void
finalize(const VexecFinalBatch *states, VexecVectorOutput *out)
{
	VexecVectorBatch batch = {.function = states->function, .collation = states->collation,
		.nrows = states->nrows, .count = states->count, .rows = states->rows};
	BorrowedCall call = {.batch = &batch, .final = states, .output = out, .capacity = batch.nrows};
	FmgrInfo worker;

	vexec_python_check_output(out);
	if (states->state_type == TEXTOID || states->state_type == BYTEAOID)
	{
		/* Toasted values may need fetching. Keep the ordinary inline payload
		 * in place, and create the Python memoryviews after all fetches. */
		call.varlena_states = palloc0_array(struct varlena *, states->nrows);
		for (int i = 0; i < states->count; i++)
		{
			int row = states->rows ? states->rows[i] : i;
			if (!states->states[row].isnull)
				call.varlena_states[row] = PG_DETOAST_DATUM_PACKED(states->states[row].value);
		}
	}
	else
	{
		vexec_python_width(states->state_type);
		if (!get_typbyval(states->state_type))
			elog(ERROR, "Python numeric finalizer requires a pass-by-value state");
	}
	vexec_python_bind(batch.function, PY_FINAL, &worker);
	vexec_python_invoke(&worker, &call, NULL, 0);
}

static const VexecFinalOps final_ops = {finalize, finalize};
VEXEC_FINAL_FUNCTION(vexec_python_final, final_ops)

Datum
vexec_python_final(PG_FUNCTION_ARGS)
{
	VexecFinalBatch states = {.function = fcinfo->flinfo->fn_oid, .collation = PG_GET_COLLATION(),
		.nrows = 1, .count = 1, .states = fcinfo->args};
	VexecVectorOutput out = {0};
	uint64 value = 0, valid = 0;
	Oid *args;
	int n;
	Oid result = get_func_signature(states.function, &args, &n);

	if (n != 1)
		elog(ERROR, "Python finalizer requires exactly one state argument");
	states.state_type = args[0];
	vexec_python_one_output(result, &out, &value, &valid);
	finalize(&states, &out);
	return vexec_python_result(fcinfo, &out);
}

typedef struct PythonWindow
{
	PythonState state;
	int64 position;
} PythonWindow;

static Size
window_size(int options, int preceding)
{
	return sizeof(PythonWindow);
}

static void
window_step(const VexecVectorBatch *batch, int options, int preceding, void *opaque,
			VexecVectorOutput *out)
{
	PythonWindow *window = opaque;
	BorrowedCall call = {.batch = batch, .mode = "stream", .state = &window->state,
		.position = window->position, .preceding = preceding,
		.exclude_current = (options & FRAMEOPTION_EXCLUDE_CURRENT_ROW) != 0,
		.output = out, .capacity = batch->nrows};
	FmgrInfo worker;

	if (!vexec_python_inputs(batch))
		elog(ERROR, "Python window worker requires fixed-width numeric inputs");
	vexec_python_check_output(out);
	window->state.owner = GetMemoryChunkContext(window);
	vexec_python_bind(batch->function, PY_WINDOW, &worker);
	vexec_python_invoke(&worker, &call, NULL, 0);
	window->position += batch->count;
}

static const VexecWindowStreamOps window_ops = {window_size, window_step, window_step};
VEXEC_WINDOW_STREAM_FUNCTION(vexec_python_window, window_ops)

/* WindowAgg supplies the members of one frame after exclusions. A frame may
 * span several batches. The same dictionary survives until its last chunk. */
typedef struct PythonFrame
{
	BorrowedCall call;
	FmgrInfo worker;
	bool seen;
} PythonFrame;

static void
frame_chunk(const VexecWindowBatch *input, void *opaque)
{
	PythonFrame *frame = opaque;

	if (!vexec_python_inputs(&input->input))
		elog(ERROR, "Python window worker requires fixed-width numeric inputs");
	frame->seen = true;
	frame->call.batch = &input->input;
	*frame->call.output->validity = 0;
	vexec_python_invoke(&frame->worker, &frame->call, NULL, 0);
}

Datum
vexec_python_window(PG_FUNCTION_ARGS)
{
	PythonFrame frame = {0};
	PythonState *state;
	MemoryContext memory;
	VexecVectorOutput out = {0};
	VexecWindowSpec spec = {.nvalues = PG_NARGS()};
	uint64 value = 0, valid = 0;
	MemoryContext old;
	Oid *args;
	int nargs;
	Oid result = get_func_signature(fcinfo->flinfo->fn_oid, &args, &nargs);

	if (!WindowObjectIsValid(PG_WINDOW_OBJECT()))
		elog(ERROR, "Python window function requires an OVER clause");
	vexec_python_one_output(result, &out, &value, &valid);
	memory = AllocSetContextCreate(CurrentMemoryContext, "Python window frame", ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(memory);
	state = palloc0(sizeof(*state));
	state->owner = memory;
	frame.call = (BorrowedCall) {.mode = "frame", .output = &out, .capacity = 1, .state = state,
		.position = WinGetCurrentPosition(PG_WINDOW_OBJECT())};
	vexec_python_bind(fcinfo->flinfo->fn_oid, PY_WINDOW, &frame.worker);
	vexec_window_visit(fcinfo, &spec, frame_chunk, &frame);
	if (!frame.seen)
	{
		VexecVectorInput *inputs = palloc0_array(VexecVectorInput, nargs);
		VexecWindowBatch empty = {.input = {.nargs = nargs, .args = inputs,
			.function = fcinfo->flinfo->fn_oid, .collation = PG_GET_COLLATION()}};

		for (int i = 0; i < nargs; i++)
		{
			inputs[i].type = args[i];
			inputs[i].column.layout = VEXEC_FIXED;
			inputs[i].column.width = inputs[i].column.stride = vexec_python_width(args[i]);
			inputs[i].column.values = &value; /* zero-length read-only view */
		}
		frame_chunk(&empty, &frame);
	}
	MemoryContextSwitchTo(old);
	MemoryContextDelete(memory);
	return vexec_python_result(fcinfo, &out);
}

/* The C evaluate callback has no opaque argument. Save the partition
 * position across nested SPI executions, including PostgreSQL errors. */
static int64 frames_position;

static void
evaluate_frames(const VexecVectorBatch *input, const VexecWindowFrame *frames,
				int count, VexecVectorOutput *out)
{
	BorrowedCall call = {.batch = input, .frames = frames, .output = out,
		.capacity = count, .position = frames_position, .mode = "frames"};
	FmgrInfo worker;

	if (!vexec_python_inputs(input))
		elog(ERROR, "Python frame worker requires fixed-width numeric inputs");
	vexec_python_check_output(out);
	vexec_python_bind(input->function, PY_WINDOW, &worker);
	vexec_python_invoke(&worker, &call, NULL, 0);
}

Datum
vexec_python_window_frames(PG_FUNCTION_ARGS)
{
	int64 saved = frames_position;
	Datum result;
	bool evaluated;

	if (!WindowObjectIsValid(PG_WINDOW_OBJECT()))
		elog(ERROR, "Python window function requires an OVER clause");
	frames_position = WinGetCurrentPosition(PG_WINDOW_OBJECT());
	PG_TRY();
	{
		evaluated = vexec_window_evaluate(fcinfo, evaluate_frames, &result);
	}
	PG_FINALLY();
	{
		frames_position = saved;
	}
	PG_END_TRY();
	if (evaluated)
		return result;
	return vexec_python_window(fcinfo);
}

typedef struct PythonTable
{
	PythonState state;
	FmgrInfo worker;
	FunctionCallInfo wrapper;
	int64 position;
} PythonTable;

static void *
table_begin(FunctionCallInfo fcinfo, TupleDesc desc)
{
	PythonTable *table = palloc0(sizeof(*table));

	for (int i = 0; i < desc->natts; i++)
		vexec_python_width(TupleDescAttr(desc, i)->atttypid);
	table->state.owner = CurrentMemoryContext;
	table->wrapper = fcinfo;
	vexec_python_bind(fcinfo->flinfo->fn_oid, PY_TABLE, &table->worker);
	return table;
}

static int
table_next(void *opaque, VexecVectorOutput *out, int ncols, int capacity)
{
	PythonTable *table = opaque;
	FunctionCallInfo wrapper = table->wrapper;
	VexecVectorBatch batch = {.function = wrapper->flinfo->fn_oid, .collation = wrapper->fncollation,
		.count = capacity, .nrows = capacity};
	BorrowedCall call = {.batch = &batch, .outputs = out, .capacity = capacity, .noutputs = ncols,
		.state = &table->state, .position = table->position, .mode = "table"};
	NullableDatum result;
	int n;

	for (int i = 0; i < ncols; i++)
		vexec_python_check_output(&out[i]);
	result = vexec_python_invoke(&table->worker, &call, wrapper->args, wrapper->nargs);
	if (result.isnull)
		ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
						errmsg("Python table worker returned a NULL row count")));
	n = DatumGetInt32(result.value);
	if (n < 0 || n > capacity)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("invalid Python table row count %d for capacity %d", n, capacity)));
	table->position += n;
	return n;
}

static const VexecTableOps table_ops = {table_begin, table_next};
VEXEC_TABLE_FUNCTION(vexec_python_table, table_ops)

Datum
vexec_python_table(PG_FUNCTION_ARGS)
{
	return vexec_table_return(fcinfo, &table_ops);
}
