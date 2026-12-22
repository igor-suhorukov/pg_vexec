/* SPDX-License-Identifier: Apache-2.0 */
/* Conservative lower bounds for MIN(ST_Distance(trajectory, trajectory)).
 * All distances that can contribute to the minimum still come from PostGIS. */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "miscadmin.h"
#include "utils/memutils.h"
#include "varatt.h"
#include "vexec_kernels.h"
#include "exec/exec.h"

#define MAX_FRAGMENTS 64
#define SEGMENTS_PER_FRAGMENT 64

#define ROUTE_LEAF_SEGMENTS 16
#define ROUTE_MAX_SEGMENTS 65536

/* Coordinates belong to the query's immutable copy of trajectory(). */
typedef struct RouteLine
{
	const char *xy;
	uint32		nsegments;
	uint8		srid[3];
} RouteLine;

struct VexecRouteTree
{
	RouteLine	line;
	double		scale;
	uint32		leaves;
	/* Heap order, with the root at 1 and leaves starting at "leaves". */
	VexecBox2D	boxes[FLEXIBLE_ARRAY_MEMBER];
};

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
route_line(Datum value, RouteLine *line)
{
	struct varlena *v = DatumGetPointer(value);
	const char *data;
	Size		len;
	uint32		type, n;
	uint8		flags;

	if (VARATT_IS_EXTENDED(v))
		return false;
	data = VARDATA(v);
	len = VARSIZE(v) - VARHDRSZ;
	if (len < 12)
		return false;
	memcpy(line->srid, data, 3);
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
	line->xy = data + 8;
	line->nsegments = n - 1;
	return true;
}

static bool
range_box(const RouteLine *line, uint32 first, uint32 last, VexecBox2D *box)
{
	*box = (VexecBox2D) {DBL_MAX, -DBL_MAX, DBL_MAX, -DBL_MAX};
	for (uint32 j = first; j <= last; j++)
	{
		double		x, y;

		memcpy(&x, line->xy + j * 16, 8);
		memcpy(&y, line->xy + j * 16 + 8, 8);
		if (!isfinite(x) || !isfinite(y))
			return false;
		box->xmin = Min(box->xmin, x);
		box->xmax = Max(box->xmax, x);
		box->ymin = Min(box->ymin, y);
		box->ymax = Max(box->ymax, y);
	}
	return true;
}

static double
box_scale(const VexecBox2D *b)
{
	return Max(1.0, Max(Max(fabs(b->xmin), fabs(b->xmax)),
						Max(fabs(b->ymin), fabs(b->ymax))));
}

/* Leaves share exactly one endpoint. Splitting segment counts rather
 * than vertex counts keeps every original edge, including the last. */
static uint32
leaf_start(const VexecRouteTree *tree, uint32 leaf)
{
	return leaf * tree->line.nsegments / tree->leaves;
}

VexecRouteTree *
vexec_route_tree(Datum value, Size available)
{
	RouteLine	line;
	VexecRouteTree *tree;
	uint32		leaves = 1;
	Size		size;

	if (!route_line(value, &line) || line.nsegments > ROUTE_MAX_SEGMENTS)
		return NULL;
	while (leaves * ROUTE_LEAF_SEGMENTS < line.nsegments)
		leaves *= 2;
	size = offsetof(VexecRouteTree, boxes) + 2 * leaves * sizeof(VexecBox2D);
	if (size > available)
		return NULL;
	tree = palloc(size);
	if (GetMemoryChunkSpace(tree) > available)
	{
		pfree(tree);
		return NULL;
	}
	tree->line = line;
	tree->leaves = leaves;
	for (uint32 i = 0; i < leaves; i++)
	{
		CHECK_FOR_INTERRUPTS();
		if (!range_box(&line, leaf_start(tree, i), leaf_start(tree, i + 1),
					   &tree->boxes[leaves + i]))
		{
			pfree(tree);
			return NULL;
		}
	}
	for (uint32 i = leaves - 1; i > 0; i--)
	{
		const VexecBox2D *a = &tree->boxes[2 * i];
		const VexecBox2D *b = &tree->boxes[2 * i + 1];

		tree->boxes[i] = (VexecBox2D) {Min(a->xmin, b->xmin), Max(a->xmax, b->xmax),
									   Min(a->ymin, b->ymin), Max(a->ymax, b->ymax)};
	}
	tree->scale = box_scale(&tree->boxes[1]);
	return tree;
}

/* Retain the bounded scratch path for uncached or exceptionally long lines. */
static bool
route_bounds(Datum value, RouteBounds *bounds)
{
	RouteLine	line;
	uint32		stride;

	if (!route_line(value, &line))
		return false;
	memcpy(bounds->srid, line.srid, sizeof(line.srid));
	stride = Max(SEGMENTS_PER_FRAGMENT, (line.nsegments + MAX_FRAGMENTS - 1) / MAX_FRAGMENTS);
	bounds->count = 0;
	bounds->scale = 1;
	for (uint32 i = 0; i < line.nsegments; i += stride)
	{
		VexecBox2D *b = &bounds->boxes[bounds->count++];

		CHECK_FOR_INTERRUPTS();
		if (!range_box(&line, i, Min(line.nsegments, i + stride), b))
			return false;
		bounds->scale = Max(bounds->scale, box_scale(b));
	}
	return true;
}

static bool
boxes_excluded(const VexecBox2D *a, int na, const VexecBox2D *b, int nb, double limit)
{
	for (int i = 0; i < na; i++)
	{
		const VexecBox2D *x = &a[i];

		for (int j = 0; j < nb; j++)
		{
			const VexecBox2D *y = &b[j];
			double		dx = Max(0.0, Max(x->xmin - y->xmax, y->xmin - x->xmax));
			double		dy = Max(0.0, Max(x->ymin - y->ymax, y->ymin - x->ymax));

			if (dx <= limit && dy <= limit && hypot(dx, dy) <= limit)
				return false;
		}
	}
	return true;
}

bool
vexec_route_tree_excluded(const VexecRouteTree *a, const VexecRouteTree *b, double minimum)
{
	uint32		na = Min(MAX_FRAGMENTS, a->leaves);
	uint32		nb = Min(MAX_FRAGMENTS, b->leaves);
	double		limit;

	if (!isfinite(minimum) || minimum < 0 ||
		memcmp(a->line.srid, b->line.srid, sizeof(a->line.srid)) != 0)
		return false;
	if (minimum == 0)
		return true;
	limit = minimum + 64 * DBL_EPSILON * Max(a->scale, b->scale);
	return boxes_excluded(a->boxes + na, na, b->boxes + nb, nb, limit);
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
	return boxes_excluded(a.boxes, a.count, b.boxes, b.count, limit);
}
