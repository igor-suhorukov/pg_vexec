/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include "expr/kernel.h"

static void
binary_float8_rows(VexecKernelCall *kc)
{
	const VexecBinaryFloat8 evaluate = *(const VexecBinaryFloat8 *) kc->call->extra;
	double *values = kc->result->values;

	VEXEC_FOREACH_ROW(kc->active, kc->nrows, row)
	{
		bool isnull;
		Datum left = vexec_vec_datum(kc->work, kc->args[0], row, &isnull);
		Datum right = vexec_vec_datum(kc->work, kc->args[1], row, &isnull);

		if (!evaluate(left, right, &values[row]))
			vexec_bit_set(kc->failed, row);
	}
}

static bool
binary_float8_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *variant)
{
	variant->fn = binary_float8_rows;
	variant->result = (VexecShape) {
		.layout = VEXEC_FIXED,
		.width = sizeof(double),
		.stride = sizeof(double)
	};
	return true;
}

const VexecKernelDef vexec_binary_float8_kernel =
	{"fused_binary_float8", true, NULL, binary_float8_variant};
