/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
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
	const char *bbox;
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
	line->bbox = (flags & 4) ? data : NULL;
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

/* Search two trees against the current aggregate bound. Exhausting the work
 * budget is inconclusive, as is any edge pair that could improve the bound. */
typedef struct RouteCandidate
{
	uint32		first_a, last_a;
	uint32		first_b, last_b;
} RouteCandidate;

typedef struct RouteSearch
{
	double		limit2;
	int			remaining;
	VexecRouteStats *stats;
	FunctionCallInfo probe;
	double		minimum;
	int			calls_left;
	bool		tie;
	bool		overlap;
	double		crossing_margin;
	bool		crossed;
	const VexecRouteTree *left;
	int			ncandidates;
	RouteCandidate candidates[4];
} RouteSearch;

static inline double
box_distance2(const VexecBox2D *x, const VexecBox2D *y)
{
	double		dx = Max(0.0, Max(x->xmin - y->xmax, y->xmin - x->xmax));
	double		dy = Max(0.0, Max(x->ymin - y->ymax, y->ymin - x->ymax));

	return dx * dx + dy * dy;
}

static inline VexecBox2D
edge_box(const RouteLine *line, uint32 index)
{
	double		xy[4];

	memcpy(xy, line->xy + index * 16, sizeof(xy));
	return (VexecBox2D) {Min(xy[0], xy[2]), Max(xy[0], xy[2]),
						 Min(xy[1], xy[3]), Max(xy[1], xy[3])};
}

/* Stack-backed GSERIALIZED v2 XY point or LineString. The parent box
 * encloses the fragment. Keeping it preserves the whole pair's choice
 * of distance algorithm in PostGIS 3.7.0 (lw_dist2d_recursive). */
typedef struct RouteFragment
{
	int32		vl_len_;
	uint8		srid[3];
	uint8		flags;
	float		bbox[4];
	uint32		type;
	uint32		count;
	double		xy[2 * (ROUTE_LEAF_SEGMENTS + 1)];
} RouteFragment;

static void
fragment(RouteFragment *out, const RouteLine *line, uint32 first, uint32 last)
{
	uint32		n = last - first + 1;

	StaticAssertStmt(offsetof(RouteFragment, xy) == 32, "unexpected geometry layout");
	Assert(n <= ROUTE_LEAF_SEGMENTS + 1);
	SET_VARSIZE(out, 32 + n * 16);
	memcpy(out->srid, line->srid, 3);
	out->flags = 0x44;
	memcpy(out->bbox, line->bbox, sizeof(out->bbox));
	out->type = n == 1 ? 1 : 2;
	out->count = n;
	memcpy(out->xy, line->xy + 16 * first, 16 * n);
}

static bool
probe_distance(RouteSearch *search, RouteFragment *a, RouteFragment *b, double *distance)
{
	FunctionCallInfo fc = search->probe;
	Datum		value;

	if (--search->calls_left < 0)
		return false;
	fc->args[0] = (NullableDatum) {PointerGetDatum(a), false};
	fc->args[1] = (NullableDatum) {PointerGetDatum(b), false};
	fc->isnull = false;
	value = FunctionCallInvoke(fc);
	if (fc->isnull)
		return false;
	*distance = DatumGetFloat8(value);
	return isfinite(*distance) && *distance >= 0;
}

/* With disjoint boxes PostGIS 3.7.0 seeds the search with a vertex pair,
 * then tests selected edges in either direction (lw_dist2d_pre_seg_seg).
 * Point vs chain visits every stored edge. Check both orientations and
 * both roles, plus possible point seeds. A smaller value in ANY check
 * requires the original whole lines, even for a single ULP difference. */
static bool
vertices_excluded(RouteSearch *search, const RouteLine *a, uint32 first, uint32 last,
				  const RouteLine *b, uint32 start, uint32 end, bool seeds)
{
	RouteFragment point, chain, seed;
	double		d;

	fragment(&chain, b, start, end);
	for (int reverse = 0; reverse < 2; reverse++)
	{
		if (reverse)
			for (uint32 j = 0; j < chain.count; j++)
				memcpy(chain.xy + 2 * j, b->xy + 16 * (end - j), 16);
		for (uint32 i = first; i <= last; i++)
		{
			fragment(&point, a, i, i);
			if (!probe_distance(search, &point, &chain, &d) || d < search->minimum)
				return false;
			search->tie |= d == search->minimum;
			if (!seeds || reverse)
				continue;
			for (uint32 j = 0; j < chain.count; j++)
			{
				double		dx = point.xy[0] - chain.xy[2 * j];
				double		dy = point.xy[1] - chain.xy[2 * j + 1];

				if (dx * dx + dy * dy > search->limit2)
					continue;
				fragment(&seed, b, start + j, start + j);
				if (!probe_distance(search, &point, &seed, &d) || d < search->minimum)
					return false;
				search->tie |= d == search->minimum;
			}
		}
	}
	return true;
}

/* For overlapping parent boxes PostGIS compares every pair of segments
 * in storage order. Preserve argument order even after swapping tree
 * levels. A fragment can disprove exclusion, never supply a new minimum. */
static bool
candidate_excluded(RouteSearch *search, const VexecRouteTree *a, uint32 first, uint32 last,
				   const VexecRouteTree *b, uint32 start, uint32 end)
{
	RouteFragment x, y;
	double		d;

	if (!search->probe)
		return false;
	if (a != search->left)
		return candidate_excluded(search, b, start, end, a, first, last);
	if (!search->overlap)
	{
		/* Dense ties on disjoint lines favor the whole-line fast path.
		 * Defer the expensive point checks until we know the pair is sparse. */
		if (search->ncandidates == lengthof(search->candidates))
			return false;
		search->candidates[search->ncandidates++] = (RouteCandidate) {first, last, start, end};
		return true;
	}
	fragment(&x, &a->line, first, last);
	fragment(&y, &b->line, start, end);
	if (!probe_distance(search, &x, &y, &d) || d < search->minimum)
		return false;
	search->tie |= d == search->minimum;
	return true;
}

/* Reject uncertain orientation signs, including endpoint and collinear
 * contacts. This filter only selects candidates for a native zero check. */
static int
side(const double *line, const double *point, double margin)
{
	double		det = (line[2] - line[0]) * (point[1] - line[1]) -
		(line[3] - line[1]) * (point[0] - line[0]);

	return det > margin ? 1 : (det < -margin ? -1 : 0);
}

static bool
proper_crossing(RouteSearch *search, const VexecRouteTree *a, uint32 i,
				const VexecRouteTree *b, uint32 j)
{
	double		x[4], y[4];
	double		margin = search->crossing_margin;
	RouteFragment left, right;
	double		d;

	memcpy(x, a->line.xy + 16 * i, sizeof(x));
	memcpy(y, b->line.xy + 16 * j, sizeof(y));
	if (side(x, y, margin) * side(x, y + 2, margin) >= 0 ||
		side(y, x, margin) * side(y, x + 2, margin) >= 0)
		return false;

	/* The boxes overlap. The whole-line brute-force path will inspect
	 * these exact segments in this order, or find an earlier zero. */
	fragment(&left, &a->line, i, i + 1);
	fragment(&right, &b->line, j, j + 1);
	return probe_distance(search, &left, &right, &d) && d == 0;
}

static bool
separated_by_normal(const double *x, const double *y, double limit2)
{
	double		dx = x[2] - x[0];
	double		dy = x[3] - x[1];
	double		length2 = dx * dx + dy * dy;
	double		bound, p, q;

	/* Project both endpoints onto the normal of x. A common strict
	 * separation bounds the entire segment, including either endpoint.
	 * Keep the scale slack in limit2 and decline ill-scaled normals. */
	if (length2 * limit2 < DBL_MIN)
		return false;
	bound = sqrt(length2 * limit2);
	p = dx * (y[1] - x[1]) - dy * (y[0] - x[0]);
	q = dx * (y[3] - x[1]) - dy * (y[2] - x[0]);
	return (p > bound && q > bound) || (p < -bound && q < -bound);
}

static bool
leaves_excluded(RouteSearch *search, const VexecRouteTree *a, uint32 i,
				const VexecRouteTree *b, uint32 j)
{
	uint32		begin_a = leaf_start(a, i - a->leaves);
	uint32		end_a = leaf_start(a, i - a->leaves + 1);
	uint32		begin_b = leaf_start(b, j - b->leaves);
	uint32		end_b = leaf_start(b, j - b->leaves + 1);

	search->stats->leaf_tests++;
	for (uint32 s = begin_a; s < end_a; s++)
	{
		VexecBox2D	x = edge_box(&a->line, s);

		if (box_distance2(&x, &b->boxes[j]) > search->limit2)
			continue;
		for (uint32 t = begin_b; t < end_b; t++)
		{
			VexecBox2D	y = edge_box(&b->line, t);

			if (box_distance2(&x, &y) > search->limit2)
				continue;
			if (search->crossing_margin > 0)
			{
				search->crossed = a == search->left ?
					proper_crossing(search, a, s, b, t) : proper_crossing(search, b, t, a, s);
				if (search->crossed || search->calls_left <= 0)
					return false;
			}
			else
			{
				/* Long oblique edges can have very loose boxes. Refine
				 * them before scheduling costly disjoint point checks. */
				if (search->probe && !search->overlap)
				{
					double		u[4], v[4];

					memcpy(u, a->line.xy + 16 * s, sizeof(u));
					memcpy(v, b->line.xy + 16 * t, sizeof(v));
					if (separated_by_normal(u, v, search->limit2) ||
						separated_by_normal(v, u, search->limit2))
						continue;
				}
				return candidate_excluded(search, a, begin_a, end_a, b, begin_b, end_b);
			}
		}
	}
	return true;
}

/* The caller has already checked the node pair. Split the side with more
 * leaves left, visiting the nearer child first to find counterexamples
 * quickly. Depth is at most twice log2(ROUTE_MAX_SEGMENTS / 16). */
static bool
nodes_excluded(RouteSearch *search, const VexecRouteTree *a, uint32 i,
			   const VexecRouteTree *b, uint32 j)
{
	uint32		first, second;
	double		near2, far2;

	if (--search->remaining < 0)
		return false;
	if ((search->remaining & 255) == 0)
		CHECK_FOR_INTERRUPTS();
	if (i >= a->leaves && j >= b->leaves)
		return leaves_excluded(search, a, i, b, j);
	if (i * b->leaves > j * a->leaves)
	{
		const VexecRouteTree *tmp = a;
		uint32		index = i;

		a = b;
		i = j;
		b = tmp;
		j = index;
	}
	first = 2 * i;
	second = first + 1;
	near2 = box_distance2(&a->boxes[first], &b->boxes[j]);
	far2 = box_distance2(&a->boxes[second], &b->boxes[j]);
	if (near2 > far2)
	{
		double		tmp = near2;

		near2 = far2;
		far2 = tmp;
		first++;
		second--;
	}
	return (near2 > search->limit2 || nodes_excluded(search, a, first, b, j)) &&
		(far2 > search->limit2 || nodes_excluded(search, a, second, b, j));
}

bool
vexec_route_tree_excluded(const VexecRouteTree *a, const VexecRouteTree *b,
						  double minimum, FunctionCallInfo probe, VexecRouteStats *stats)
{
	double		scale = Max(a->scale, b->scale);
	double		limit;
	RouteSearch	search = {0};

	if (!isfinite(minimum) || minimum < 0 ||
		memcmp(a->line.srid, b->line.srid, sizeof(a->line.srid)) != 0)
		return false;
	if (minimum == 0)
		return true;
	if (scale > 1e48 || minimum > 1e48)
		return false;
	limit = minimum + 128 * DBL_EPSILON * scale;
	search.limit2 = limit * limit;
	search.remaining = 32768;
	search.stats = stats;
	search.minimum = minimum;
	search.calls_left = 256;
	search.left = a;
	if (box_distance2(&a->boxes[1], &b->boxes[1]) > search.limit2)
		return true;
	if (probe && a->line.bbox && b->line.bbox)
	{
		float		x[4], y[4];

		memcpy(x, a->line.bbox, sizeof(x));
		memcpy(y, b->line.bbox, sizeof(y));
		/* Large overlapping tracks can have many near misses. */
		search.overlap = x[0] <= y[1] && y[0] <= x[1] && x[2] <= y[3] && y[2] <= x[3];
		if (search.overlap)
			search.calls_left = 4096;
		search.probe = probe;
	}
	if (!nodes_excluded(&search, a, 1, b, 1))
		return false;
	for (int i = 0; i < search.ncandidates; i++)
	{
		RouteCandidate *p = &search.candidates[i];

		if (!vertices_excluded(&search, &a->line, p->first_a, p->last_a,
							   &b->line, p->first_b, p->last_b, true) ||
			!vertices_excluded(&search, &b->line, p->first_b, p->last_b,
							   &a->line, p->first_a, p->last_a, false))
			return false;
	}
	if (search.tie)
		stats->ties++;
	return true;
}

/* A zero needs no incumbent. Visit only overlapping nodes and stop at
 * the first certified crossing. An exhausted search proves nothing. */
bool
vexec_route_crosses(const VexecRouteTree *a, const VexecRouteTree *b,
					FunctionCallInfo probe, VexecRouteStats *stats)
{
	double		scale = Max(a->scale, b->scale);
	RouteSearch	search = {0};

	if (a == b || !a->line.bbox || !b->line.bbox || scale > 1e48 ||
		memcmp(a->line.srid, b->line.srid, sizeof(a->line.srid)) != 0 ||
		box_distance2(&a->boxes[1], &b->boxes[1]) > 0)
		return false;
	search.stats = stats;
	search.left = a;
	search.probe = probe;
	search.remaining = 32768;
	search.calls_left = 8;
	search.crossing_margin = 128 * DBL_EPSILON * scale * scale;
	(void) nodes_excluded(&search, a, 1, b, 1);
	if (search.crossed)
		stats->crossings++;
	return search.crossed;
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
