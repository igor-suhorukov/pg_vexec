/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Batch kernels over the reader's owned values. No PostGIS headers or code. */
#include "postgres.h"
#include <float.h>
#include "nodes/miscnodes.h"
#include "utils/float.h"
#include "decoded.h"


GsOp
gs_operation(const VexecKernelDecl *decl)
{
	static const char *const names[] = {
		"", "geometry_overlaps", "geometry_same", "geometry_contains", "geometry_within",
		"geometry_left", "geometry_overleft", "geometry_below", "geometry_overbelow",
		"geometry_overright", "geometry_right", "geometry_overabove", "geometry_above",
		"st_srid", "st_x", "st_y", "geometry_overlaps_nd", "geometry_contains_nd",
		"geometry_within_nd", "geometry_same_nd", "st_intersects", "st_touches",
		"st_overlaps", "st_crosses", "st_disjoint", "st_contains",
		"st_containsproperly", "st_covers", "st_within", "st_coveredby", "st_equals"
	};

	for (int i = 1; i < lengthof(names); i++)
		if (strcmp(decl->name, names[i]) == 0)
			return (GsOp) i;
	return UNKNOWN;
}

/* The ND operators ignore unshared dimensions and any dimension whose
 * maximum is FLT_MAX (including the padded Z of XYM). Empty inputs always
 * return false, even for equality. This differs from the XY operators. */
bool
gs_nd_test(const GsInfo *a, const GsInfo *b, int op, bool *result)
{
	if (!a->nd_known || !b->nd_known)
		return false;
	*result = false;
	if (a->empty || b->empty)
		return true;
	if (op == 2)
	{
		const GsInfo *tmp = a;
		a = b;
		b = tmp;
	}
	for (int d = 0; d < Min(a->ndims, b->ndims); d++)
	{
		if (a->max[d] == FLT_MAX || b->max[d] == FLT_MAX)
			continue;
		if ((op == 0 && (a->min[d] > b->max[d] || b->min[d] > a->max[d])) ||
			((op == 1 || op == 2) && (a->min[d] > b->min[d] || a->max[d] < b->max[d])) ||
			(op == 3 && (a->min[d] != b->min[d] || a->max[d] != b->max[d])))
			return true;
	}
	*result = true;
	return true;
}

static Datum
nd_prefilter(FunctionCallInfo fcinfo, int op)
{
	GsInfo a, b;
	bool answer;

	gs_read(PG_GETARG_DATUM(0), &a);
	gs_read(PG_GETARG_DATUM(1), &b);
	if (gs_nd_test(&a, &b, op, &answer))
		PG_RETURN_BOOL(answer);
	ereturn(fcinfo->context, (Datum) 0,
			(errcode(ERRCODE_DATA_EXCEPTION), errmsg("geometry requires PostGIS evaluation")));
}

Datum gs_nd_overlaps(PG_FUNCTION_ARGS) { return nd_prefilter(fcinfo, 0); }
Datum gs_nd_contains(PG_FUNCTION_ARGS) { return nd_prefilter(fcinfo, 1); }
Datum gs_nd_within(PG_FUNCTION_ARGS) { return nd_prefilter(fcinfo, 2); }
Datum gs_nd_same(PG_FUNCTION_ARGS) { return nd_prefilter(fcinfo, 3); }

static void
decode(Datum value, void *out)
{
	gs_read(value, out);
}

static bool
supports(const VexecKernelDecl *decl)
{
	return gs_operation(decl) != UNKNOWN;
}

static bool
xy_test(const GsInfo *a, const GsInfo *b, GsOp op, bool *answer)
{
	if (!a->known || !b->known || a->empty || b->empty || !a->has_box || !b->has_box)
		return false;
	switch (op)
	{
		case OVERLAP: *answer = !(a->xmin > b->xmax || b->xmin > a->xmax ||
									 a->ymin > b->ymax || b->ymin > a->ymax); break;
		case SAME: *answer = a->xmin == b->xmin && a->xmax == b->xmax &&
							 a->ymin == b->ymin && a->ymax == b->ymax; break;
		case CONTAINS: *answer = a->xmin <= b->xmin && a->xmax >= b->xmax &&
								 a->ymin <= b->ymin && a->ymax >= b->ymax; break;
		case WITHIN: *answer = a->xmin >= b->xmin && a->xmax <= b->xmax &&
							   a->ymin >= b->ymin && a->ymax <= b->ymax; break;
		case LEFT: *answer = a->xmax < b->xmin; break;
		case OVERLEFT: *answer = a->xmax <= b->xmax; break;
		case BELOW: *answer = a->ymax < b->ymin; break;
		case OVERBELOW: *answer = a->ymax <= b->ymax; break;
		case OVERRIGHT: *answer = a->xmin >= b->xmin; break;
		case RIGHT: *answer = a->xmin > b->xmax; break;
		case OVERABOVE: *answer = a->ymin >= b->ymin; break;
		case ABOVE: *answer = a->ymin > b->ymax; break;
		default: return false;
	}
	return true;
}

/* The same short-circuits as the scalar prefilter. SRID mismatches and
 * every undecided pair retain PostgreSQL's row-ordered evaluation. */
static bool
predicate_test(const GsInfo *a, const GsInfo *b, GsOp op, bool *answer)
{
	bool box;
	GsOp comparison = OVERLAP;

	if (memcmp(a->srid, b->srid, sizeof(a->srid)) != 0)
		return false;
	if (op == EQUALS)
	{
		/* PostGIS 3.7's gbox_same_2d_float only tests the maxima. */
		if (!a->known || !b->known || a->empty || b->empty || !a->has_box || !b->has_box ||
			(a->xmax == b->xmax && a->ymax == b->ymax))
			return false;
	}
	else
	{
		if (op >= ST_CONTAINS && op <= COVERS)
			comparison = CONTAINS;
		else if (op == ST_WITHIN || op == COVEREDBY)
			comparison = WITHIN;
		if (!xy_test(a, b, comparison, &box) || box)
			return false;
	}
	*answer = op == DISJOINT;
	return true;
}

static void
evaluate(const VexecKernelDecl *decl, int nrows, const VexecDecodedView *args,
		 const uint64 *active, NullableDatum *results, uint64 *decided)
{
	GsOp op = gs_operation(decl);

	for (int r = 0; r < nrows; r++)
	{
		const GsInfo *a;
		bool answer = false;
		bool ok = false;

		if (!(active[r >> 6] & (UINT64CONST(1) << (r & 63))))
			continue;
		a = (const GsInfo *) ((const char *) args[0].values + r * args[0].stride);
		results[r].isnull = false;
		if (op == SRID && a->known)
		{
			uint32 srid = ((uint32) a->srid[0] << 16) | ((uint32) a->srid[1] << 8) | a->srid[2];

			if (srid & 0x100000)
				srid |= 0xffe00000;
			results[r].value = Int32GetDatum((int32) srid);
			ok = true;
		}
		else if ((op == X || op == Y) && a->known && a->type == GS_POINT &&
				 (a->empty || a->point_xy))
		{
			results[r].value = Float8GetDatum(op == X ? a->x : a->y);
			results[r].isnull = a->empty;
			ok = true;
		}
		else if (op != SRID && op != X && op != Y)
		{
			const GsInfo *b = (const GsInfo *) ((const char *) args[1].values + r * args[1].stride);

			if (op >= INTERSECTS)
				ok = predicate_test(a, b, op, &answer);
			else if (op >= ND_OVERLAP)
				ok = gs_nd_test(a, b, op - ND_OVERLAP, &answer);
			else
				ok = xy_test(a, b, op, &answer);
			results[r].value = BoolGetDatum(answer);
		}
		if (ok)
			decided[r >> 6] |= UINT64CONST(1) << (r & 63);
	}
}

const VexecDecodedOps gs_decoded_ops = {
	.value_size = sizeof(GsInfo), .decode = decode,
	.supports = supports, .evaluate = evaluate
};

Datum
gs_length_prefilter(PG_FUNCTION_ARGS)
{
	double		length;

	if (gs_length_xy(PG_GETARG_DATUM(0), &length))
		PG_RETURN_FLOAT8(length);
	ereturn(fcinfo->context, (Datum) 0,
			(errcode(ERRCODE_DATA_EXCEPTION), errmsg("geometry requires PostGIS evaluation")));
}

static bool
length_supports(const VexecKernelDecl *decl)
{
	return decl->fn == gs_length_prefilter;
}

static void
length_decode(Datum value, void *out)
{
	double	   *length = out;

	if (!gs_length_xy(value, length))
		*length = get_float8_nan();
}

static void
length_evaluate(const VexecKernelDecl *decl, int nrows, const VexecDecodedView *args,
				const uint64 *active, NullableDatum *results, uint64 *decided)
{
	for (int r = 0; r < nrows; r++)
	{
		uint64		bit = UINT64CONST(1) << (r & 63);
		double		length;

		if (!(active[r >> 6] & bit))
			continue;
		length = *(const double *) ((const char *) args[0].values + r * args[0].stride);
		if (isnan(length))
			continue;
		results[r] = (NullableDatum) {Float8GetDatum(length), false};
		decided[r >> 6] |= bit;
	}
}

const VexecDecodedOps gs_length_ops = {
	.value_size = sizeof(double), .decode = length_decode,
	.supports = length_supports, .evaluate = length_evaluate
};

static void
box_pairs(const VexecKernelDecl *decl, const void *probe, const void *build, int nrows, bool reverse,
		 uint64 *matches, uint64 *known)
{
	const GsInfo *values = build;
	GsOp op = gs_operation(decl);

	*matches = *known = 0;
	for (int i = 0; i < nrows; i++)
	{
		bool answer;
		const GsInfo *a = reverse ? &values[i] : probe;
		const GsInfo *b = reverse ? probe : &values[i];

		if (op >= ND_OVERLAP ? gs_nd_test(a, b, op-ND_OVERLAP, &answer) :
			xy_test(a, b, op, &answer))
		{
			*known |= UINT64CONST(1) << i;
			if (answer)
				*matches |= UINT64CONST(1) << i;
		}
	}
}

VexecDecodedPairs
gs_count_pairs(const VexecKernelDecl *decl)
{
	GsOp op = gs_operation(decl);

	return ((op >= OVERLAP && op <= ABOVE) || (op >= ND_OVERLAP && op <= ND_SAME)) ?
		box_pairs : NULL;
}
