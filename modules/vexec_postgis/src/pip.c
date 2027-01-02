/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* A query-local Y interval index over the edges of a constant polygon.
 * Holes and components keep their serialized order. Uncertain signs stay
 * undecided; another point-set member may still prove a predicate's answer. */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "access/detoast.h"
#include "varatt.h"
#include "pip.h"

typedef struct XY
{
	double x, y;
} XY;

typedef struct EdgeRange
{
	double ymin, ymax;
	float xmin, xmax;
	uint16 first, last;
	int next;	/* first entry after this subtree */
} EdgeRange;

/* The 1 MiB limit includes the header, so vertex indices fit in 16 bits. */
StaticAssertDecl(GS_PREPARED_LIMIT / sizeof(XY) <= PG_UINT16_MAX + 1, "vertex index too narrow");

typedef struct Ring
{
	const char *points;
	int root;
	int stride;
	bool exterior;
} Ring;

struct GsPolygon
{
	Ring *rings;
	EdgeRange *ranges;
	int nrings, nranges;
};

struct GsShell
{
	GsPolygon *polygon;
	uint8 srid[3];
	double xmin, xmax, ymin, ymax;
	double sum_min, sum_max, diff_min, diff_max;
};

static const char *point_body(struct varlena *v, const uint8 srid[3],
							  const char **end, int *stride);

static uint32
read_count(const char *at)
{
	uint32 n;

	memcpy(&n, at, sizeof(n));
	return n;
}

static XY
vertex(const char *points, int i, int stride)
{
	XY p;

	memcpy(&p, points + (Size) i * stride, sizeof(p));
	return p;
}

/* Keep dimensional header parsing out of the hot XY point path. */
static pg_noinline bool
general_point_xy(Datum value, const uint8 srid[3], double *x, double *y)
{
	struct varlena *v = (struct varlena *) DatumGetPointer(value);
	const char *p, *end;
	int stride;
	XY point;

	if (VARATT_IS_EXTERNAL(v) || VARATT_IS_COMPRESSED(v))
		v = PG_DETOAST_DATUM_SLICE(value, 0, 128);
	p = point_body(v, srid, &end, &stride);
	if (!p || read_count(p) != GS_POINT || read_count(p + 4) != 1 || end - p < 8 + stride)
		return false;
	point = vertex(p + 8, 0, stride);
	*x = point.x;
	*y = point.y;
	return isfinite(*x) && isfinite(*y);
}

/* Inline values, including short varlenas, need no detoasting. */
bool
gs_point_xy(Datum value, const uint8 srid[3], double *x, double *y)
{
	struct varlena *v = (struct varlena *) DatumGetPointer(value);
	const char *p;
	XY point;

	if (VARATT_IS_EXTERNAL(v) || VARATT_IS_COMPRESSED(v) ||
		VARSIZE_ANY_EXHDR(v) != 12 + sizeof(XY))
		goto general;
	p = VARDATA_ANY(v);
	if (p[3] != 0x40 || memcmp(p, srid, 3) ||
		read_count(p + 4) != GS_POINT || read_count(p + 8) != 1)
		goto general;
	point = vertex(p + 12, 0, sizeof(XY));
	*x = point.x;
	*y = point.y;
	return isfinite(*x) && isfinite(*y);
general:
	return general_point_xy(value, srid, x, y);
}

/* A leaf indexes up to 16 successive edges. Store the nodes in preorder
 * so traversal can enter the left child or skip the entire subtree. */
static int
index_edges(GsPolygon *poly, const char *points, int stride, int first, int last)
{
	int id = poly->nranges++;
	EdgeRange *node = &poly->ranges[id];

	node->first = first;
	node->last = last;
	if (last - first <= 16)
	{
		XY a = vertex(points, first, stride);
		double xmin = a.x, xmax = a.x;

		node->ymin = node->ymax = a.y;
		for (int i = first + 1; i <= last; i++)
		{
			XY b = vertex(points, i, stride);

			xmin = Min(xmin, b.x);
			xmax = Max(xmax, b.x);
			node->ymin = Min(node->ymin, b.y);
			node->ymax = Max(node->ymax, b.y);
		}
		/* Keep the same space per node. Round outwards, disabling
		 * pruning on an axis if it exceeds the finite float range. */
		node->xmin = fabs(xmin) > FLT_MAX ? -INFINITY : nextafterf((float) xmin, -INFINITY);
		node->xmax = fabs(xmax) > FLT_MAX ? INFINITY : nextafterf((float) xmax, INFINITY);
	}
	else
	{
		int mid = first + (last - first) / 2;
		int left = index_edges(poly, points, stride, first, mid);
		int right = index_edges(poly, points, stride, mid, last);

		node->xmin = Min(poly->ranges[left].xmin, poly->ranges[right].xmin);
		node->xmax = Max(poly->ranges[left].xmax, poly->ranges[right].xmax);
		node->ymin = Min(poly->ranges[left].ymin, poly->ranges[right].ymin);
		node->ymax = Max(poly->ranges[left].ymax, poly->ranges[right].ymax);
	}
	node->next = poly->nranges;
	return id;
}

/* The description in gserialized.txt pads the ring-count array to an
 * even number of uint32s. Validate the complete buffer before using it. */
GsPolygon *
gs_prepare_polygon(Datum literal, const GsInfo *info)
{
	struct varlena *v;
	const char *p, *end;
	uint32 npolys = 1;
	GsPolygon *poly;
	Size size;
	Size slots;
	int stride;
	uint8 flags;

	if (!info->known || !info->has_box || info->empty ||
		(info->type != GS_POLYGON && info->type != GS_MULTIPOLYGON) ||
		toast_raw_datum_size(literal) > GS_PREPARED_LIMIT)
		return NULL;
	v = PG_DETOAST_DATUM(literal);
	size = VARSIZE(v);
	p = (const char *) v;
	end = p + size;
	if (size < 32)
		return NULL;
	flags = (uint8) p[7];
	stride = (2 + !!(flags & 1) + !!(flags & 2)) * sizeof(double);
	/* gs_read validated the version, planar flags and optional solid bit.
	 * Z/M coordinates occupy bytes but do not affect these XY predicates. */
	p += 8 + ((flags & 0x20) ? 8 : 0) + 2 * (stride / sizeof(double)) * sizeof(float);
	if (end - p < 8)
		return NULL;
	if (info->type == GS_MULTIPOLYGON)
	{
		npolys = read_count(p + 4);
		p += 8;
	}
	poly = palloc0(sizeof(*poly));
	/* A single leaf needs at least four vertices. In a split tree
	 * each leaf has at least eight edges, and L leaves need 2L-1 nodes.
	 * Thus one slot per four vertices bounds both arrays across rings. */
	slots = size / (4 * sizeof(XY));
	poly->ranges = palloc0(sizeof(EdgeRange) * slots);
	for (uint32 part = 0; part < npolys; part++)
	{
		uint32 nrings;
		const char *counts;

		if (end - p < 8 || read_count(p) != GS_POLYGON)
			return NULL;
		nrings = read_count(p + 4);
		p += 8;
		if (nrings == 0 || nrings > (end - p) / 4 ||
			(Size) (end - p) < 4 * ((Size) nrings + (nrings & 1)))
			return NULL;
		/* For one component the exact count is already available. */
		if (part == 0)
			poly->rings = palloc(sizeof(Ring) * (npolys == 1 ? Min(nrings, slots) : slots));
		counts = p;
		p += 4 * ((Size) nrings + (nrings & 1));
		for (uint32 r = 0; r < nrings; r++)
		{
			uint32 n = read_count(counts + r * 4);
			Ring *ring;
			XY start, finish;

			if (n < 4 || n > (Size) (end - p) / stride)
				return NULL;
			start = vertex(p, 0, stride);
			finish = vertex(p, n - 1, stride);
			if (start.x != finish.x || start.y != finish.y)
				return NULL;
			for (uint32 i = 0; i < n; i++)
			{
				XY pt = vertex(p, i, stride);
				if (!isfinite(pt.x) || !isfinite(pt.y))
					return NULL;
			}
			ring = &poly->rings[poly->nrings++];
			ring->points = p;
			ring->stride = stride;
			ring->exterior = r == 0;
			ring->root = index_edges(poly, p, stride, 0, n - 1);
			p += (Size) n * stride;
		}
	}
	return p == end && poly->nrings ? poly : NULL;
}

/* Winding number along a horizontal ray. Decline nearly collinear
 * triples so differences in floating-point contraction cannot change
 * a result across builds. Subnormal products and overflow also redo. */
static bool
crossings(const EdgeRange *ranges, int id, const char *points, int stride, double x,
		  double y, int *winding)
{
	int end = ranges[id].next;

	while (id < end)
	{
		const EdgeRange *range = &ranges[id];
		XY a;

		if (y < range->ymin || y > range->ymax || x > range->xmax)
		{
			id = range->next;
			continue;
		}
		id++;
		if (id < range->next)
			continue;
		a = vertex(points, range->first, stride);
		for (int i = range->first + 1; i <= range->last; i++)
		{
			XY b = vertex(points, i, stride);
			if (y >= Min(a.y, b.y) && y <= Max(a.y, b.y))
			{
				double u = (b.x - a.x) * (y - a.y);
				double v = (x - a.x) * (b.y - a.y);
				double det = u - v;
				double bound = 8 * DBL_EPSILON * (fabs(u) + fabs(v)) + DBL_MIN;

				if (!isfinite(det) || fabs(det) <= bound)
					return false;
				if (a.y <= y && y < b.y && det > 0)
					++*winding;
				if (b.y <= y && y < a.y && det < 0)
					--*winding;
			}
			a = b;
		}
	}
	return true;
}

bool
gs_point_inside(const GsPolygon *poly, double x, double y, bool *inside)
{
	bool in_part = false;

	for (int i = 0; i < poly->nrings; i++)
	{
		const Ring *ring = &poly->rings[i];
		int winding = 0;

		if (ring->exterior && in_part)
			break;
		if (!ring->exterior && !in_part)
			continue;
		if (!crossings(poly->ranges, ring->root, ring->points, ring->stride, x, y, &winding))
			return false;
		in_part = ring->exterior ? winding != 0 : winding == 0;
	}
	*inside = in_part;
	return true;
}

GsShell *
gs_prepare_shell(Datum polygon)
{
	GsInfo box;

	gs_read(polygon, &box);
	if (!box.known || box.type != GS_POLYGON)
		return NULL;
	return gs_index_shell(gs_prepare_polygon(polygon, &box), &box);
}

/* Line intersections go through GEOS in PostGIS. Require a simple shell
 * before using the winding test here. If every edge turns through a strict
 * angle in the same direction around the box centre, and the ring winds
 * just once, the angular sectors of nonadjacent edges are disjoint. */
GsShell *
gs_index_shell(GsPolygon *poly, const GsInfo *box)
{
	const Ring *ring;
	GsShell *shell;
	double x, y;
	int direction = 0;
	int turns = 0;
	XY a;

	if (!poly || box->type != GS_POLYGON || poly->nrings != 1 || poly->rings->stride != sizeof(XY))
		return NULL;
	ring = poly->rings;
	x = (box->xmin + box->xmax) * 0.5;
	y = (box->ymin + box->ymax) * 0.5;
	a = vertex(ring->points, 0, sizeof(XY));
	shell = palloc(sizeof(*shell));
	shell->polygon = poly;
	memcpy(shell->srid, box->srid, sizeof(shell->srid));
	shell->xmin = shell->xmax = a.x;
	shell->ymin = shell->ymax = a.y;
	shell->sum_min = shell->sum_max = a.x + a.y;
	shell->diff_min = shell->diff_max = a.x - a.y;
	for (int i = 1; i <= poly->ranges[ring->root].last; i++)
	{
		XY b = vertex(ring->points, i, sizeof(XY));
		double u = (a.x - x) * (b.y - y);
		double v = (b.x - x) * (a.y - y);
		double det = u - v;
		int sign = det > 0 ? 1 : -1;

		if (!isfinite(det) || fabs(det) <= 8 * DBL_EPSILON * (fabs(u) + fabs(v)) + DBL_MIN ||
			(direction && sign != direction))
			return NULL;
		shell->xmin = Min(shell->xmin, b.x);
		shell->xmax = Max(shell->xmax, b.x);
		shell->ymin = Min(shell->ymin, b.y);
		shell->ymax = Max(shell->ymax, b.y);
		shell->sum_min = Min(shell->sum_min, b.x + b.y);
		shell->sum_max = Max(shell->sum_max, b.x + b.y);
		shell->diff_min = Min(shell->diff_min, b.x - b.y);
		shell->diff_max = Max(shell->diff_max, b.x - b.y);
		direction = sign;
		if ((sign > 0 && a.y <= y && y < b.y) || (sign < 0 && b.y <= y && y < a.y))
			turns++;
		a = b;
	}
	return turns == 1 ? shell : NULL;
}

/* Each bit denotes an open half-plane outside the shell. The extrema
 * of a linear projection occur at vertices. Strict comparisons of the
 * same rounded sums (or differences) preserve their real ordering.
 * Ties, including those due to rounding, cannot establish separation. */
static inline unsigned
outside_mask(const GsShell *shell, XY pt)
{
	double sum = pt.x + pt.y;
	double diff = pt.x - pt.y;

	return (pt.x < shell->xmin) | ((pt.x > shell->xmax) << 1) |
		((pt.y < shell->ymin) << 2) | ((pt.y > shell->ymax) << 3) |
		((sum < shell->sum_min) << 4) | ((sum > shell->sum_max) << 5) |
		((diff < shell->diff_min) << 6) | ((diff > shell->diff_max) << 7);
}

/* If no edge box meets the closed line envelope, winding is constant
 * throughout that envelope. Count crossings from its lower left corner.
 * Only edges strictly to the right can cross the ray. Use the usual
 * half-open Y interval so a shared vertex is counted just once. */
static bool
envelope_winding(const GsPolygon *poly, int id, XY lo, XY hi, int *winding)
{
	const EdgeRange *range = &poly->ranges[id];
	const char *points = poly->rings[0].points;
	XY a;

	if (hi.y < range->ymin || lo.y > range->ymax || lo.x > range->xmax)
		return true;
	/* For a chain entirely right of the envelope, upward and downward
	 * crossings cancel at every internal vertex. Only the two endpoints
	 * contribute to the net winding, even when the chain turns back. */
	if (hi.x < range->xmin)
	{
		*winding += (vertex(points, range->last, sizeof(XY)).y > lo.y) -
			(vertex(points, range->first, sizeof(XY)).y > lo.y);
		return true;
	}
	if (id + 1 < range->next)
		return envelope_winding(poly, id + 1, lo, hi, winding) &&
			envelope_winding(poly, poly->ranges[id + 1].next, lo, hi, winding);
	a = vertex(points, range->first, sizeof(XY));
	for (int i = range->first + 1; i <= range->last; i++)
	{
		XY b = vertex(points, i, sizeof(XY));

		if (hi.y >= Min(a.y, b.y) && lo.y <= Max(a.y, b.y) && lo.x <= Max(a.x, b.x))
		{
			if (hi.x >= Min(a.x, b.x))
				return false;
			if (a.y <= lo.y && lo.y < b.y)
				++*winding;
			if (b.y <= lo.y && lo.y < a.y)
				--*winding;
		}
		a = b;
	}
	return true;
}

/* Only form the tight envelope after the cheaper tests fail. Recompute
 * it from validated coordinates, including any repeated closing vertex. */
static pg_noinline bool
line_envelope(const GsShell *shell, const char *points, uint32 n, bool *answer)
{
	XY lo = vertex(points, 0, sizeof(XY)), hi = lo;
	int winding = 0;

	for (uint32 i = 1; i < n; i++)
	{
		XY pt = vertex(points, i, sizeof(XY));

		lo.x = Min(lo.x, pt.x);
		lo.y = Min(lo.y, pt.y);
		hi.x = Max(hi.x, pt.x);
		hi.y = Max(hi.y, pt.y);
	}
	if (!envelope_winding(shell->polygon, shell->polygon->rings->root, lo, hi, &winding))
		return false;
	*answer = winding != 0;
	return true;
}

/* A strictly interior vertex proves intersection, also on closed ways.
 * Only sample actual vertices. A chord between them may leave the line. */
static bool
interior_vertex(const GsShell *shell, XY pt)
{
	const GsPolygon *poly = shell->polygon;
	bool inside;
	int winding = 0;

	if (pt.x < shell->xmin || pt.x > shell->xmax || pt.y < shell->ymin || pt.y > shell->ymax)
		return false;
	/* A single point is a degenerate envelope. For a split shell try
	 * the cheaper range test first, retaining the determinant test on
	 * overlapping edge boxes. A certified shell has exactly one ring. */
	if (poly->nranges > 1 && envelope_winding(poly, poly->rings->root, pt, pt, &winding))
		return winding != 0;
	return gs_point_inside(poly, pt.x, pt.y, &inside) && inside;
}

bool
gs_line_intersects_shell(const GsShell *shell, Datum value, bool *answer)
{
	struct varlena *v;
	const char *p;
	Size len, offset;
	uint32 n, last;
	XY a, b;
	unsigned previous;

	if (toast_raw_datum_size(value) > GS_PREPARED_LIMIT)
		return false;
	v = PG_DETOAST_DATUM_PACKED(value);
	p = VARDATA_ANY(v);
	len = VARSIZE_ANY_EXHDR(v);
	if (len < 4 || memcmp(p, shell->srid, 3) || (p[3] != 0x40 && p[3] != 0x44))
		return false;
	offset = 4 + ((p[3] & 4) ? 4 * sizeof(float) : 0);
	if (len < offset + 8 || read_count(p + offset) != GS_LINE)
		return false;
	n = read_count(p + offset + 4);
	offset += 8;
	if (n < 2 || n > (len - offset) / sizeof(XY) || len - offset != n * sizeof(XY))
		return false;
	p += offset;
	a = vertex(p, 0, sizeof(XY));
	/* A closed line can repeat its first vertex at the end. Use the
	 * last distinct vertex instead. Leave collapsed lines to PostGIS. */
	last = n - 1;
	do
	{
		b = vertex(p, last, sizeof(XY));
		if (a.x != b.x || a.y != b.y)
			break;
	} while (--last);
	if (!last)
		return false;
	/* Reject the entire line on a nonfinite coordinate, even on a hit. */
	for (uint32 i = 0; i < n; i++)
	{
		XY pt = vertex(p, i, sizeof(XY));

		if (!isfinite(pt.x) || !isfinite(pt.y))
			return false;
	}
	/* Bound the extra index lookups even for very long lines. */
	*answer = interior_vertex(shell, a) || interior_vertex(shell, b) ||
		(n > 2 && interior_vertex(shell, vertex(p, n / 2, sizeof(XY)))) ||
		(n >= 5 && (interior_vertex(shell, vertex(p, n / 4, sizeof(XY))) ||
					interior_vertex(shell, vertex(p, 3 * n / 4, sizeof(XY)))));
	if (*answer)
		return true;

	/* Both ends of each segment must share an outside half-plane.
	 * Different segments may use different separating directions. */
	previous = outside_mask(shell, a);
	for (uint32 i = 1; i < n; i++)
	{
		unsigned current = outside_mask(shell, vertex(p, i, sizeof(XY)));

		if (!(previous & current))
			return line_envelope(shell, p, n, answer);
		previous = current;
	}
	return true;
}

/* Only point-like bodies reach the full detoast below. A prefix suffices
 * for this gate, including all supported dimensional and solid headers. */
static const char *
point_body(struct varlena *v, const uint8 srid[3], const char **end, int *stride)
{
	const char *p = VARDATA_ANY(v);
	Size len = VARSIZE_ANY_EXHDR(v);
	uint8 flags;
	int dims;

	if (len < 4 || memcmp(p, srid, 3))
		return NULL;
	flags = (uint8) p[3];
	if ((flags & 0xc0) != 0x40 || (flags & 0x18))
		return NULL;
	*end = p + len;
	p += 4;
	if (flags & 0x20)
	{
		uint64 extended;

		if (*end - p < 8)
			return NULL;
		memcpy(&extended, p, sizeof(extended));
		if (extended & ~UINT64CONST(1))
			return NULL;
		p += 8;
	}
	dims = 2 + !!(flags & 1) + !!(flags & 2);
	*stride = dims * sizeof(double);
	if (flags & 4)
	{
		float box[4];

		if (*end - p < 2 * dims * sizeof(float))
			return NULL;
		memcpy(box, p, sizeof(box));
		for (int i = 0; i < lengthof(box); i++)
			if (!isfinite(box[i]))
				return NULL;
		p += 2 * dims * sizeof(float);
	}
	if (*end - p < 8 || (read_count(p) != GS_POINT &&
		read_count(p) != GS_MULTIPOINT && read_count(p) != GS_COLLECTION))
		return NULL;
	return p;
}

typedef struct PointAnswers
{
	const GsPolygon *polygon;
	int stride;
	int points;
	bool inside, outside, uncertain;
	bool collections;
} PointAnswers;

/* Validate the entire point set before using any partial answer. A mixed
 * collection must still reach PostGIS, even if one point alone intersects. */
static bool
point_members(const char **cursor, const char *end, int depth, PointAnswers *state)
{
	const char *p = *cursor;
	uint32 type, count;

	if (depth > 64 || end - p < 8)
		return false;
	type = read_count(p);
	count = read_count(p + 4);
	p += 8;
	if (type == GS_POINT)
	{
		if (count > 1 || (count && end - p < state->stride))
			return false;
		if (count)
		{
			XY point = vertex(p, 0, state->stride);
			bool inside;

			if (!isfinite(point.x) || !isfinite(point.y))
				return false;
			state->points++;
			if (!gs_point_inside(state->polygon, point.x, point.y, &inside))
				state->uncertain = true;
			else if (inside)
				state->inside = true;
			else
				state->outside = true;
			p += state->stride;
		}
	}
	else if (type == GS_MULTIPOINT || type == GS_COLLECTION)
	{
		/* PostGIS's point-like collection gate rejects an empty collection,
		 * even when it is nested among otherwise point-only members. */
		if (type == GS_COLLECTION && (!state->collections || count == 0))
			return false;
		if (count > (Size) (end - p) / 8)
			return false;
		for (uint32 i = 0; i < count; i++)
			if (!point_members(&p, end, depth + 1, state))
				return false;
	}
	else
		return false;
	*cursor = p;
	return true;
}

bool
gs_points_predicate(Datum value, const uint8 srid[3], const GsPolygon *poly,
					GsPointPredicate predicate, bool collections, bool *answer)
{
	struct varlena *v = (struct varlena *) DatumGetPointer(value);
	const char *p, *end;
	PointAnswers state = {.polygon = poly, .collections = collections};
	bool detoast = VARATT_IS_EXTERNAL(v) || VARATT_IS_COMPRESSED(v);

	if (toast_raw_datum_size(value) > GS_PREPARED_LIMIT)
		return false;
	if (detoast)
		v = PG_DETOAST_DATUM_SLICE(value, 0, 128);
	p = point_body(v, srid, &end, &state.stride);
	if (!p)
		return false;
	if (detoast)
	{
		v = PG_DETOAST_DATUM(value);
		p = point_body(v, srid, &end, &state.stride);
	}
	if (!p || !point_members(&p, end, 0, &state) || p != end || state.points == 0)
		return false;
	if (predicate == GS_PIP_INTERSECTS || predicate == GS_PIP_DISJOINT)
	{
		if (!state.inside && state.uncertain)
			return false;
		*answer = predicate == GS_PIP_INTERSECTS ? state.inside : !state.inside;
	}
	else
	{
		if (!state.outside && state.uncertain)
			return false;
		/* With no boundary ambiguity, contains and covers agree. Boundary
		 * + interior multipoints retain PostGIS's distinct contains rule. */
		*answer = !state.outside;
	}
	return true;
}
