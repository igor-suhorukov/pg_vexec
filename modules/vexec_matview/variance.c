/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include "fmgr.h"
#include "utils/fmgrprotos.h"
#include "utils/numeric.h"

PG_FUNCTION_INFO_V1(vexec_matview_finish_variance);

/*
 * Merge exact numeric moments before division. The sample denominator is
 * n*(n-1), the population denominator n*n. STRICT handles an empty SUM.
 */
Datum
vexec_matview_finish_variance(PG_FUNCTION_ARGS)
{
	Datum		n = PG_GETARG_DATUM(0);
	Datum		sum = PG_GETARG_DATUM(1);
	Datum		squares = PG_GETARG_DATUM(2);
	bool		sample = PG_GETARG_BOOL(3);
	bool		stddev = PG_GETARG_BOOL(4);
	Datum		zero = NumericGetDatum(int64_to_numeric(0));
	Datum		one = NumericGetDatum(int64_to_numeric(1));
	Datum		numerator;
	Datum		denominator;
	Datum		variance;
	Datum		root;
	Datum		scale;

	if (DatumGetBool(DirectFunctionCall2(numeric_le, n, sample ? one : zero)))
		PG_RETURN_NULL();
	numerator = DirectFunctionCall2(numeric_sub,
									DirectFunctionCall2(numeric_mul, n, squares),
									DirectFunctionCall2(numeric_mul, sum, sum));
	if (DatumGetBool(DirectFunctionCall2(numeric_le, numerator, zero)))
		return zero;
	denominator = DirectFunctionCall2(numeric_mul, n,
									 sample ? DirectFunctionCall2(numeric_sub, n, one) : n);
	variance = DirectFunctionCall2(numeric_div, numerator, denominator);
	if (!stddev || numeric_is_nan(DatumGetNumeric(variance)))
		return variance;

	/* The aggregate takes the square root at the division's scale.
	 * Scalar sqrt may supply extra digits. If rounding produced an exact
	 * midpoint from below, avoid rounding up a second time. */
	root = DirectFunctionCall1(numeric_sqrt, variance);
	scale = DirectFunctionCall1(numeric_scale, variance);
	if (DatumGetInt32(DirectFunctionCall1(numeric_scale, root)) > DatumGetInt32(scale))
	{
		Datum		twice = DirectFunctionCall2(numeric_add, root, root);

		if (DatumGetBool(DirectFunctionCall2(numeric_eq, twice,
											 DirectFunctionCall2(numeric_trunc, twice, scale))) &&
			DatumGetBool(DirectFunctionCall2(numeric_gt,
											 DirectFunctionCall2(numeric_mul, root, root), variance)))
			return DirectFunctionCall2(numeric_trunc, root, scale);
		return DirectFunctionCall2(numeric_round, root, scale);
	}
	return root;
}
