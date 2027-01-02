/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"
#include "common/int.h"
#include "fmgr.h"
#include "port/pg_bitutils.h"
#include "utils/guc.h"
#include "extension/vexec/vexec_vector.h"
#include "vector_bits.h"
#ifdef HAVE_VEXEC_WINDOW
#include "extension/vexec/vexec_window.h"
#endif

PG_FUNCTION_INFO_V1(vector_bit_count);
PG_FUNCTION_INFO_V1(vector_bit_step);

Datum
vector_bit_count(PG_FUNCTION_ARGS)
{
	PG_RETURN_INT32(pg_popcount32((uint32) PG_GETARG_INT32(0)));
}

static int64
add_bits(int64 state, int64 count)
{
	int64 result;

	if (pg_add_s64_overflow(state, count, &result))
		ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
	return result;
}

Datum
vector_bit_step(PG_FUNCTION_ARGS)
{
	PG_RETURN_INT64(add_bits(PG_GETARG_INT64(0), pg_popcount32((uint32) PG_GETARG_INT32(1))));
}

static bool
on_device(const VexecVectorBatch *batch, uint32 *output, VexecVectorGroups *groups)
{
	const char *mode = GetConfigOption("vexec.gpu", false, false);

	if (strcmp(mode, "off") == 0)
		return false;
#ifdef WITH_CUDA
	{
		const VexecVectorInput *input = &batch->args[0];
		VectorBits	call = {0};
		const char *error;
		bool		used = false;

		call.values = vexec_vector_values(input)->values;
		call.nvalues = input->column.encoding == VEXEC_DICT ?
			input->column.ndictionary : input->length;
		call.count = batch->count;
		call.first = batch->first;
		call.rows = batch->rows;
		call.constant = input->column.encoding == VEXEC_CONST;
		call.nrows = batch->nrows;
		call.output = output;
		if (input->row_index || input->column.encoding == VEXEC_DICT)
		{
			int		   *slots = palloc_array(int, batch->count);

			for (int i = 0; i < batch->count; i++)
				slots[i] = vexec_vector_slot(input, vexec_vector_row(batch, i));
			call.slots = slots;
		}
		if (groups)
		{
			call.ngroups = groups->count;
			call.groups = groups->ids;
			call.sums = palloc_array(uint64, groups->count);
		}
		error = vector_bits_cuda(&call, strcmp(mode, "auto") == 0, &used);
		if (error)
			ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_RESOURCES),
							errmsg("CUDA vector bit count failed: %s", error)));
		if (used && groups)
			for (int i = 0; i < groups->count; i++)
				groups->states[i].value = Int64GetDatum(add_bits(
					DatumGetInt64(groups->states[i].value), (int64) call.sums[i]));
		return used;
	}
#else
	if (strcmp(mode, "force") == 0)
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_RESOURCES),
						errmsg("build vexec_bits with WITH_CUDA=1 to use CUDA")));
	return false;
#endif
}

static bool
count_column(const VexecVectorBatch *batch, VexecVectorOutput *out)
{
	const VexecVectorInput *input = &batch->args[0];
	const uint32 *values = vexec_vector_values(input)->values;
	bool		gpu = on_device(batch, out->values, NULL);

	for (int i = 0; i < batch->count; i++)
	{
		int			row = vexec_vector_row(batch, i);

		if (!gpu)
			((int32 *) out->values)[row] = pg_popcount32(values[vexec_vector_slot(input, row)]);
		vexec_vector_valid(out, row);
	}
	return true;
}

static bool
sum_column(const VexecVectorBatch *batch, VexecVectorGroups *groups)
{
	const VexecVectorInput *input = &batch->args[0];
	const uint32 *values = vexec_vector_values(input)->values;

	if (!on_device(batch, NULL, groups))
		for (int i = 0; i < batch->count; i++)
		{
			int			row = vexec_vector_row(batch, i);
			int			group = groups->ids ? groups->ids[i] : 0;
			int32		bits = pg_popcount32(values[vexec_vector_slot(input, row)]);

			groups->states[group].value = Int64GetDatum(add_bits(
				DatumGetInt64(groups->states[group].value), bits));
		}
	return true;
}

/* int4's physical representation is the same in both formats. */
static const VexecVectorOps counts = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{count_column, NULL, 0}, {count_column, NULL, 0}};
static const VexecVectorOps totals = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{NULL, sum_column, 0}, {NULL, sum_column, 0}};

VEXEC_VECTOR_FUNCTION(vector_bit_count, counts)
VEXEC_VECTOR_FUNCTION(vector_bit_step, totals)

#ifdef HAVE_VEXEC_WINDOW
/* Reuse the same strict CPU/CUDA transition on each distinct frame batch.
 * The frame visitor supplies the values in order, including a single NULL. */
static void
sum_distinct_frame(const VexecWindowBatch *frame, void *state)
{
	VexecVectorBatch batch = frame->input;
	VexecVectorGroups group = {.count = 1, .states = state};
	int		   *rows = NULL;

	if (batch.args[0].column.validity || batch.args[0].row_index)
	{
		rows = palloc_array(int, batch.count);
		batch.rows = rows;
		batch.count = 0;
		for (int i = 0; i < frame->input.count; i++)
		{
			int			row = vexec_vector_row(&frame->input, i);

			if (vexec_vector_slot(&batch.args[0], row) >= 0)
				rows[batch.count++] = row;
		}
	}
	if (batch.count)
		sum_column(&batch, &group);
	if (rows)
		pfree(rows);
}

PG_FUNCTION_INFO_V1(vector_bit_distinct_window);

Datum
vector_bit_distinct_window(PG_FUNCTION_ARGS)
{
	const VexecWindowSpec spec = {1, true, 0, NULL};
	NullableDatum state = {.value = Int64GetDatum(0)};

	vexec_window_visit(fcinfo, &spec, sum_distinct_frame, &state);
	return state.value;
}
#endif
