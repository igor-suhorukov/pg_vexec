/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Exact integer deltas for incremental aggregate maintenance.
 * Rows from OLD have direction -1, rows from NEW have direction +1.
 * A zero net count can still have a nonzero sum after an UPDATE. */
#include "postgres.h"

#include "access/htup_details.h"
#include "common/int128.h"
#include "funcapi.h"
#include "libpq/pqformat.h"
#include "utils/fmgrprotos.h"
#include "utils/numeric.h"
#include "varatt.h"

typedef struct SignedTotals
{
	INT128		total;
	int64		count;
	int64		seen;
} SignedTotals;

static SignedTotals *
get_totals(FunctionCallInfo fcinfo)
{
	MemoryContext agg;

	if (!AggCheckCallContext(fcinfo, &agg))
		elog(ERROR, "signed totals require aggregate context");
	if (PG_ARGISNULL(0))
		return MemoryContextAllocZero(agg, sizeof(SignedTotals));
	return (SignedTotals *) PG_GETARG_POINTER(0);
}

PG_FUNCTION_INFO_V1(vexec_matview_signed_step);
Datum
vexec_matview_signed_step(PG_FUNCTION_ARGS)
{
	SignedTotals *state = get_totals(fcinfo);
	int			direction;

	if (PG_ARGISNULL(2) ||
		((direction = PG_GETARG_INT32(2)) != 1 && direction != -1))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("signed totals require a direction of -1 or 1")));
	if (!PG_ARGISNULL(1))
	{
		/* Bounding the number of inputs bounds both the signed count
		 * and the 128-bit total, even for alternating insert/delete. */
		if (state->seen == PG_INT64_MAX)
			ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
							errmsg("too many values in signed totals")));
		state->seen++;
		state->count += direction;
		/* Never negate INT64_MIN in a 64-bit intermediate. */
		if (direction == 1)
			int128_add_int64(&state->total, PG_GETARG_INT64(1));
		else
			int128_sub_int64(&state->total, PG_GETARG_INT64(1));
	}
	PG_RETURN_POINTER(state);
}

PG_FUNCTION_INFO_V1(vexec_matview_signed_combine);
Datum
vexec_matview_signed_combine(PG_FUNCTION_ARGS)
{
	SignedTotals *state = get_totals(fcinfo);

	if (!PG_ARGISNULL(1))
	{
		SignedTotals *other = (SignedTotals *) PG_GETARG_POINTER(1);

		if (other->seen > PG_INT64_MAX - state->seen)
			ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
							errmsg("too many values in signed totals")));
		state->seen += other->seen;
		state->count += other->count;
		int128_add_int128(&state->total, other->total);
	}
	PG_RETURN_POINTER(state);
}

PG_FUNCTION_INFO_V1(vexec_matview_signed_serialize);
Datum
vexec_matview_signed_serialize(PG_FUNCTION_ARGS)
{
	SignedTotals *state = (SignedTotals *) PG_GETARG_POINTER(0);
	StringInfoData buf;

	pq_begintypsend(&buf);
	pq_sendint64(&buf, state->seen);
	pq_sendint64(&buf, state->count);
	pq_sendint64(&buf, PG_INT128_HI_INT64(state->total));
	pq_sendint64(&buf, PG_INT128_LO_UINT64(state->total));
	PG_RETURN_BYTEA_P(pq_endtypsend(&buf));
}

PG_FUNCTION_INFO_V1(vexec_matview_signed_deserialize);
Datum
vexec_matview_signed_deserialize(PG_FUNCTION_ARGS)
{
	bytea	   *bytes = PG_GETARG_BYTEA_PP(0);
	SignedTotals *state = palloc_object(SignedTotals);
	StringInfoData buf;
	int64		hi;
	uint64		lo;

	initReadOnlyStringInfo(&buf, VARDATA_ANY(bytes), VARSIZE_ANY_EXHDR(bytes));
	state->seen = pq_getmsgint64(&buf);
	state->count = pq_getmsgint64(&buf);
	hi = pq_getmsgint64(&buf);
	lo = pq_getmsgint64(&buf);
	pq_getmsgend(&buf);
	if (state->seen < 0 || state->count > state->seen || state->count < -state->seen)
		elog(ERROR, "invalid signed totals state");
	state->total = make_int128(hi, lo);
	PG_RETURN_POINTER(state);
}

/* The SQL result uses numeric only once per group. Keep the common
 * 64-bit case on the direct conversion path. */
static Numeric
exact_total(INT128 total)
{
	char		digits[42];
	char	   *p = &digits[sizeof(digits) - 1];
	bool		negative = int128_sign(total) < 0;

	if (int128_compare(total, make_int128(-1, (uint64) PG_INT64_MIN)) >= 0 &&
		int128_compare(total, make_int128(0, PG_INT64_MAX)) <= 0)
		return int64_to_numeric(int128_to_int64(total));
	*p = '\0';
	while (!int128_is_zero(total))
	{
		int32		remainder;

		int128_div_mod_int32(&total, 10, &remainder);
		*--p = '0' + abs(remainder);
	}
	if (negative)
		*--p = '-';
	return DatumGetNumeric(DirectFunctionCall3(numeric_in, CStringGetDatum(p),
											   ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1)));
}

PG_FUNCTION_INFO_V1(vexec_matview_signed_final);
Datum
vexec_matview_signed_final(PG_FUNCTION_ARGS)
{
	SignedTotals *state = get_totals(fcinfo);
	TupleDesc	desc;
	Datum		values[2];
	bool		nulls[2] = {false, false};

	if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "expected an integer totals result");
	values[0] = Int64GetDatum(state->count);
	values[1] = NumericGetDatum(exact_total(state->total));
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(desc, values, nulls)));
}
