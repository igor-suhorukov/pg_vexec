/* SPDX-License-Identifier: Apache-2.0 */
/* Direct UDF ABI fixtures. No vexec executor structures are used here. */
#include "postgres.h"
#include "fmgr.h"
#include "nodes/parsenodes.h"
#include "catalog/pg_type_d.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "varatt.h"

#include "vexec_vector.h"
#include "vexec_window.h"
#include "batch/arrow_abi.h"

PG_FUNCTION_INFO_V1(vexec_test_vector_tag);
PG_FUNCTION_INFO_V1(vexec_test_vector_roll);

Datum
vexec_test_vector_tag(PG_FUNCTION_ARGS)
{
	text	   *src = PG_GETARG_TEXT_PP(0);
	int			n = VARSIZE_ANY_EXHDR(src);
	text	   *out = palloc(VARHDRSZ + n + 1);

	SET_VARSIZE(out, VARHDRSZ + n + 1);
	memcpy(VARDATA(out), VARDATA_ANY(src), n);
	VARDATA(out)[n] = '!';
	PG_RETURN_TEXT_P(out);
}

static const char *
tag_input(const VexecVectorInput *input, int row, int *n)
{
	const VexecColumn *c = vexec_vector_values(input);
	int			slot = vexec_vector_slot(input, row);

	switch (c->layout)
	{
		case VEXEC_DATUM:
			{
				text	   *t = DatumGetTextPP(((const Datum *) c->values)[slot]);

				*n = VARSIZE_ANY_EXHDR(t);
				return VARDATA_ANY(t);
			}
		case VEXEC_OFFSETS:
			{
				const int32 *offsets = c->values;

				*n = offsets[slot + 1] - offsets[slot];
				return (const char *) c->buffers[0] + offsets[slot];
			}
		case VEXEC_VIEW:
			{
				const VexecVectorView *v = &((const VexecVectorView *) c->values)[slot];

				*n = v->inlined.size;
				return *n <= 12 ? v->inlined.data :
					(const char *) c->buffers[v->ref.buffer_index] + v->ref.offset;
			}
		default:
			elog(ERROR, "unexpected text column layout");
	}
}

static bool
write_tags(const VexecVectorBatch *batch, VexecVectorOutput *out)
{
	const VexecVectorInput *input = &batch->args[0];
	Size		bytes = 0;
	char	   *data = NULL;
	int			offset = 0;
	int			next = 0;

	if (out->layout == VEXEC_OFFSETS || out->layout == VEXEC_VIEW)
	{
		for (int i = 0; i < batch->count; i++)
		{
			int			n;

			(void) tag_input(input, vexec_vector_row(batch, i), &n);
			if (out->layout == VEXEC_OFFSETS || n + 1 > 12)
				bytes += n + 1;
		}
		data = out->reserve_bytes(out, bytes);
	}
	for (int i = 0; i < batch->count; i++)
	{
		int			row = vexec_vector_row(batch, i);
		int			n;
		const char *p = tag_input(input, row, &n);
		char	   *dest;

		if (n == 4 && memcmp(p, "redo", 4) == 0)
			return false;		/* exercise replay after partial writes */
		if (out->layout == VEXEC_DATUM)
		{
			text	   *value = MemoryContextAlloc(out->memory, VARHDRSZ + n + 1);

			SET_VARSIZE(value, VARHDRSZ + n + 1);
			((Datum *) out->values)[row] = PointerGetDatum(value);
			dest = VARDATA(value);
		}
		else if (out->layout == VEXEC_OFFSETS)
		{
			while (next <= row)
				((int32 *) out->values)[next++] = offset;
			dest = data + offset;
			offset += n + 1;
		}
		else
		{
			VexecVectorView *v = &((VexecVectorView *) out->values)[row];

			v->inlined.size = n + 1;
			if (n + 1 <= 12)
				dest = v->inlined.data;
			else
			{
				memcpy(v->ref.prefix, p, 4);
				v->ref.offset = offset;
				v->ref.buffer_index = 0;
				dest = data + offset;
				offset += n + 1;
			}
		}
		memcpy(dest, p, n);
		dest[n] = '!';
		vexec_vector_valid(out, row);
	}
	if (out->layout == VEXEC_OFFSETS)
		while (next <= batch->nrows)
			((int32 *) out->values)[next++] = offset;
	return true;
}

/* The C Data descriptors must point to the physical input buffers. The SQL
 * check counts handled rows so a scalar retry cannot hide a bad view. */
static bool
arrow_tags(const VexecVectorBatch *batch, VexecVectorOutput *out)
{
	const VexecVectorInput *input = &batch->args[0];
	const VexecColumn *c = vexec_vector_values(input);
	struct ArrowSchema schema;
	struct ArrowArray array;

	if (c->layout == VEXEC_VIEW || c->layout == VEXEC_OFFSETS)
	{
		const struct ArrowArray *payload;

		if (!input->borrow_arrow(input, &schema, &array))
			elog(ERROR, "expected borrowed Arrow data");
		payload = array.dictionary ? array.dictionary : &array;
		if (payload->buffers[1] != c->values ||
			(c->nbuffers && payload->buffers[2] != c->buffers[0]))
			elog(ERROR, "Arrow UDF buffers were copied");
		array.release(&array);
		schema.release(&schema);
	}
	return write_tags(batch, out);
}

static uint64
roll(NullableDatum state, NullableDatum x, NullableDatum y)
{
	return (state.isnull ? 0 : (uint64) DatumGetInt64(state.value)) * 31 +
		(x.isnull ? 9 : (uint64) DatumGetInt64(x.value)) +
		(y.isnull ? 7 : (uint64) DatumGetInt32(y.value));
}

Datum
vexec_test_vector_roll(PG_FUNCTION_ARGS)
{
	PG_RETURN_INT64((int64) roll(fcinfo->args[0], fcinfo->args[1], fcinfo->args[2]));
}

static bool
roll_columns(const VexecVectorBatch *batch, VexecVectorGroups *groups)
{
	const VexecVectorInput *x = &batch->args[0];
	const VexecVectorInput *y = &batch->args[1];
	const int64 *xs = vexec_vector_values(x)->values;
	const int32 *ys = vexec_vector_values(y)->values;
	MemoryContext context;

	if (!AggCheckCallContext(groups->fcinfo, &context) || context != groups->memory)
		elog(ERROR, "expected PostgreSQL aggregate context");
	for (int i = 0; i < batch->count; i++)
	{
		int			slot = vexec_vector_slot(y, vexec_vector_row(batch, i));

		if (slot >= 0 && ys[slot] == -1)
			return false;
	}
	for (int i = 0; i < batch->count; i++)
	{
		int			row = vexec_vector_row(batch, i);
		int			sx = vexec_vector_slot(x, row);
		int			sy = vexec_vector_slot(y, row);
		NullableDatum dx = {sx < 0 ? 0 : Int64GetDatum(xs[sx]), sx < 0};
		NullableDatum dy = {sy < 0 ? 0 : Int32GetDatum(ys[sy]), sy < 0};
		NullableDatum *s = &groups->states[groups->ids ? groups->ids[i] : 0];

		s->value = Int64GetDatum((int64) roll(*s, dx, dy));
		s->isnull = false;
	}
	return true;
}

static const VexecVectorOps tags = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{write_tags, NULL, 0}, {arrow_tags, NULL, 0}};
static const VexecVectorOps rolls = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{NULL, roll_columns, VEXEC_VECTOR_TRANSITION_NEVER_RAISES},
	{NULL, roll_columns, VEXEC_VECTOR_TRANSITION_NEVER_RAISES}};

/* Companion for vexec_test_agg_child_trans and its existing FINALFUNC. */
static bool
internal_sum(const VexecVectorBatch *batch, VexecVectorGroups *groups)
{
	const VexecVectorInput *x = &batch->args[0];
	const int32 *values = vexec_vector_values(x)->values;

	for (int i = 0; i < batch->count; i++)
	{
		int			slot = vexec_vector_slot(x, vexec_vector_row(batch, i));
		NullableDatum *state = &groups->states[groups->ids ? groups->ids[i] : 0];
		uint64	   *sum;

		if (slot < 0)
			continue;
		if (state->isnull)
		{
			sum = MemoryContextAllocZero(groups->memory, sizeof(*sum));
			state->value = PointerGetDatum(sum);
			state->isnull = false;
		}
		else
			sum = (uint64 *) DatumGetPointer(state->value);
		*sum += (uint64) (int64) values[slot];
	}
	return true;
}

static const VexecVectorOps internal_sums = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{NULL, internal_sum, 0}, {NULL, internal_sum, 0}};

VEXEC_VECTOR_FUNCTION(vexec_test_vector_tag, tags)
VEXEC_VECTOR_FUNCTION(vexec_test_vector_roll, rolls)
VEXEC_VECTOR_FUNCTION(vexec_test_agg_child_trans, internal_sums)

/* External consumer of the public window interface. Compare its frames to
 * count(*) OVER ... and expose the number of multi-output invocations. */
static int	frame_calls;
PG_FUNCTION_INFO_V1(vexec_test_frame_size);
PG_FUNCTION_INFO_V1(vexec_test_frame_calls);

static void
frame_sizes(const VexecVectorBatch *input, const VexecWindowFrame *frames,
			int count, VexecVectorOutput *out)
{
	frame_calls++;
	for (int i = 0; i < count; i++)
	{
		int64		size = 0;

		for (int j = 0; j < frames[i].nspans; j++)
			size += frames[i].spans[j].end - frames[i].spans[j].start;
		((int64 *) out->values)[i] = size;
		vexec_vector_valid(out, i);
	}
}

static void
count_frame_rows(const VexecWindowBatch *batch, void *state)
{
	*((int64 *) state) += batch->input.count;
}

Datum
vexec_test_frame_size(PG_FUNCTION_ARGS)
{
	const VexecWindowSpec spec = {1, false, 0, NULL};
	Datum			result;
	int64			rows = 0;

	if (vexec_window_evaluate(fcinfo, frame_sizes, &result))
		return result;
	vexec_window_visit(fcinfo, &spec, count_frame_rows, &rows);
	PG_RETURN_INT64(rows);
}

Datum
vexec_test_frame_calls(PG_FUNCTION_ARGS)
{
	PG_RETURN_INT32(frame_calls);
}


static void
collect_pairs(const VexecWindowBatch *frame, void *state)
{
	ArrayBuildState **array = state;

	for (int i = 0; i < frame->input.count; i++)
		for (int arg = 0; arg < 2; arg++)
		{
			bool		isnull;
			Datum		value = frame->datum(frame, arg, i, &isnull);

			*array = accumArrayResult(*array, value, isnull, INT4OID, CurrentMemoryContext);
		}
}

PG_FUNCTION_INFO_V1(vexec_test_frame_pairs);

Datum
vexec_test_frame_pairs(PG_FUNCTION_ARGS)
{
	const VexecWindowOrder order[] = {{1, true, true}, {0, false, false}};
	const VexecWindowSpec spec = {2, true, 2, order};
	ArrayBuildState *array = NULL;

	vexec_window_visit(fcinfo, &spec, collect_pairs, &array);
	if (!array)
		PG_RETURN_NULL();
	return makeArrayResult(array, CurrentMemoryContext);
}

/* Emit a variable number of two-column rows for each LATERAL invocation. */
#include "vexec_table.h"
typedef struct TestRange { int left, n; } TestRange;

static void *
range_begin(FunctionCallInfo fcinfo, TupleDesc desc)
{
	TestRange *r = palloc0(sizeof(*r));
	r->left = PG_GETARG_INT32(0);
	return r;
}

static int
range_next(void *state, VexecVectorOutput *cols, int ncols, int capacity)
{
	TestRange *r = state;
	int n = Max(0, Min(capacity, r->left));

	for (int i = 0; i < n; i++)
	{
		int x = ++r->n;
		((int32 *) cols[0].values)[i] = x;
		vexec_vector_valid(&cols[0], i);
		if (x % 3)
		{
			((int64 *) cols[1].values)[i] = (int64) x * x;
			vexec_vector_valid(&cols[1], i);
		}
	}
	r->left -= n;
	return n;
}
static const VexecTableOps range_ops = {range_begin, range_next};
PG_FUNCTION_INFO_V1(vexec_test_range);
VEXEC_TABLE_FUNCTION(vexec_test_range, range_ops)
Datum
vexec_test_range(PG_FUNCTION_ARGS)
{
	return vexec_table_return(fcinfo, &range_ops);
}

static void
finish_internal_sum(const VexecFinalBatch *batch, VexecVectorOutput *out)
{
	for (int i = 0; i < batch->count; i++)
	{
		int r = batch->rows ? batch->rows[i] : i;

		if (batch->states[r].isnull)
			elog(ERROR, "strict finalizer received a NULL state");
		((int64 *) out->values)[r] = *(int64 *) DatumGetPointer(batch->states[r].value);
		vexec_vector_valid(out, r);
	}
}

static const VexecFinalOps sum_finals = {finish_internal_sum, finish_internal_sum};
VEXEC_FINAL_FUNCTION(vexec_test_agg_child_final, sum_finals)

static Size
frame_counter_size(int options, int preceding)
{
	return sizeof(int64);
}

static void
stream_frame_sizes(const VexecVectorBatch *input, int options, int preceding,
				   void *state, VexecVectorOutput *out)
{
	int64 *count = state;

	for (int i = 0; i < input->count; i++)
	{
		int row = vexec_vector_row(input, i);
		int64 size = ++*count;

		if (preceding >= 0)
			size = Min(size, (int64) preceding + 1);
		if (options & FRAMEOPTION_EXCLUDE_CURRENT_ROW)
			size--;
		((int64 *) out->values)[row] = size;
		vexec_vector_valid(out, row);
	}
}

static const VexecWindowStreamOps stream_sizes = {
	frame_counter_size, stream_frame_sizes, stream_frame_sizes
};
VEXEC_WINDOW_STREAM_FUNCTION(vexec_test_frame_size, stream_sizes)
