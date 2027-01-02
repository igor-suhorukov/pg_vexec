/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"
#include "common/int.h"
#include "fmgr.h"
#include "port/pg_bitutils.h"
#include "utils/array.h"
#include "utils/guc.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(bit_counts);
PG_FUNCTION_INFO_V1(bit_total_step);
PG_FUNCTION_INFO_V1(bit_total_batch);

#ifdef WITH_CUDA
extern const char *bit_counts_cuda(uint32 *values, size_t n, bool optional, bool *used, uint64 *sum);
#endif

/* PostgreSQL stores non-NULL int4 values contiguously in the array. For the
 * scalar UDF the caller supplies a writable copy, for the aggregate a sum. */
static void
count_array(ArrayType *arr, uint64 *sum)
{
	uint32	   *values = (uint32 *) ARR_DATA_PTR(arr);
	size_t		n = (VARSIZE(arr) - ARR_DATA_OFFSET(arr)) / sizeof(*values);
	const char *mode = GetConfigOption("vexec.gpu", false, false);
	bool		used = false;

	if (n && strcmp(mode, "off") != 0)
	{
#ifdef WITH_CUDA
		const char *error = bit_counts_cuda(values, n, strcmp(mode, "auto") == 0, &used, sum);

		if (error)
			ereport(ERROR, (errmsg("CUDA bit count failed: %s", error)));
#else
		if (strcmp(mode, "force") == 0)
			ereport(ERROR, (errmsg("build vexec_bits with WITH_CUDA=1 to use CUDA")));
#endif
	}
	if (used)
		return;
	if (sum)
	{
		for (size_t i = 0; i < n; i++)
			*sum += pg_popcount32(values[i]);
	}
	else
		for (size_t i = 0; i < n; i++)
			values[i] = pg_popcount32(values[i]);
}

Datum
bit_counts(PG_FUNCTION_ARGS)
{
	ArrayType  *out = PG_GETARG_ARRAYTYPE_P_COPY(0);

	count_array(out, NULL);
	PG_RETURN_ARRAYTYPE_P(out);
}

static int64
add_bits(int64 state, int64 bits)
{
	int64		result;

	if (pg_add_s64_overflow(state, bits, &result))
		ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("bigint out of range")));
	return result;
}

Datum
bit_total_step(PG_FUNCTION_ARGS)
{
	PG_RETURN_INT64(add_bits(PG_GETARG_INT64(0), pg_popcount32((uint32) PG_GETARG_INT32(1))));
}

Datum
bit_total_batch(PG_FUNCTION_ARGS)
{
	uint64		sum = 0;

	count_array(PG_GETARG_ARRAYTYPE_P(1), &sum);
	PG_RETURN_INT64(add_bits(PG_GETARG_INT64(0), (int64) sum));
}
