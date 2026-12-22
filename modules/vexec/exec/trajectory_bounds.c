/* SPDX-License-Identifier: Apache-2.0 */
/* Conservative lower bounds for MIN(ST_Distance(trajectory, trajectory)).
 * All distances that can contribute to the minimum still come from PostGIS. */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "miscadmin.h"
#include "varatt.h"
#include "vexec_kernels.h"
#include "exec/exec.h"

#define MAX_FRAGMENTS 64
#define SEGMENTS_PER_FRAGMENT 64

typedef struct RouteBounds
{
	uint8		srid[3];
	int			count;
	double		scale;
	VexecBox2D	boxes[MAX_FRAGMENTS];
} RouteBounds;

/* Read only nonempty, plain XY GSERIALIZED v2 LineStrings returned directly
 * by trajectory(). Intermediate vertices belong to both adjacent fragments.
 * Bound the scratch space even for very long routes. */
static bool
route_bounds(Datum value, RouteBounds *bounds)
{
	struct varlena *v = DatumGetPointer(value);
	const char *data;
	Size		len;
	uint32		type, n, stride;
	uint8		flags;

	if (VARATT_IS_EXTENDED(v))
		return false;
	data = VARDATA(v);
	len = VARSIZE(v) - VARHDRSZ;
	if (len < 12)
		return false;
	memcpy(bounds->srid, data, 3);
	flags = (uint8) data[3];
	if (flags != 0x40 && flags != 0x44)
		return false;
	data += 4;
	len -= 4;
	if (flags & 4)
	{
		if (len < 24)
			return false;
		len -= 16;
		data += 16;
	}
	memcpy(&type, data, 4);
	memcpy(&n, data + 4, 4);
	if (type != 2 || n <= SEGMENTS_PER_FRAGMENT || (len - 8) != (uint64) n * 16)
		return false;
	data += 8;

	stride = Max(SEGMENTS_PER_FRAGMENT, (n - 1 + MAX_FRAGMENTS - 1) / MAX_FRAGMENTS);
	bounds->count = 0;
	bounds->scale = 1;
	for (uint32 i = 0; i < n - 1; i += stride)
	{
		VexecBox2D *b = &bounds->boxes[bounds->count++];
		uint32		last = Min(n - 1, i + stride);

		CHECK_FOR_INTERRUPTS();
		*b = (VexecBox2D) {DBL_MAX, -DBL_MAX, DBL_MAX, -DBL_MAX};
		for (uint32 j = i; j <= last; j++)
		{
			double		x, y;

			memcpy(&x, data + j * 16, 8);
			memcpy(&y, data + j * 16 + 8, 8);
			if (!isfinite(x) || !isfinite(y))
				return false;
			b->xmin = Min(b->xmin, x);
			b->xmax = Max(b->xmax, x);
			b->ymin = Min(b->ymin, y);
			b->ymax = Max(b->ymax, y);
		}
		bounds->scale = Max(bounds->scale, Max(fabs(b->xmin), fabs(b->xmax)));
		bounds->scale = Max(bounds->scale, Max(fabs(b->ymin), fabs(b->ymax)));
	}
	return true;
}

bool
vexec_route_min_excluded(Datum left, Datum right, double minimum)
{
	RouteBounds	a, b;
	double		limit;

	if (!isfinite(minimum) || minimum < 0 ||
		!route_bounds(left, &a) || !route_bounds(right, &b) ||
		memcmp(a.srid, b.srid, sizeof(a.srid)) != 0)
		return false;
	if (minimum == 0)
		return true;
	/* Test the cheaper per-axis bound first. Allow slack at floating point
	 * boundaries and pass close calls back to the exact implementation. */
	limit = minimum + 64 * DBL_EPSILON * Max(a.scale, b.scale);
	for (int i = 0; i < a.count; i++)
	{
		const VexecBox2D *x = &a.boxes[i];

		for (int j = 0; j < b.count; j++)
		{
			const VexecBox2D *y = &b.boxes[j];
			double		dx = Max(0.0, Max(x->xmin - y->xmax, y->xmin - x->xmax));
			double		dy = Max(0.0, Max(x->ymin - y->ymax, y->ymin - x->ymax));

			if (dx <= limit && dy <= limit && hypot(dx, dy) <= limit)
				return false;
		}
	}
	return true;
}
