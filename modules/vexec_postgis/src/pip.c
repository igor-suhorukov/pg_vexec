/* SPDX-License-Identifier: Apache-2.0 */
/* A query-local Y interval index over the edges of a constant polygon.
 * Holes and components keep their serialized order. Any uncertain sign
 * goes to PostGIS, including a point on an edge. */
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
	int first, last;
	int right;
} EdgeRange;

typedef struct Ring
{
	const char *points;
	int root;
	bool exterior;
} Ring;

struct GsPolygon
{
	Ring *rings;
	EdgeRange *ranges;
	int nrings, nranges;
};

static uint32
read_count(const char *at)
{
	uint32 n;

	memcpy(&n, at, sizeof(n));
	return n;
}

static XY
vertex(const char *points, int i)
{
	XY p;

	memcpy(&p, points + i * sizeof(XY), sizeof(p));
	return p;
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
		return false;
	p = VARDATA_ANY(v);
	if (p[3] != 0x40 || memcmp(p, srid, 3) ||
		read_count(p + 4) != GS_POINT || read_count(p + 8) != 1)
		return false;
	point = vertex(p + 12, 0);
	*x = point.x;
	*y = point.y;
	return isfinite(*x) && isfinite(*y);
}

/* A leaf indexes up to 16 successive edges. The left child is adjacent. */
static int
index_edges(GsPolygon *poly, const char *points, int first, int last)
{
	int id = poly->nranges++;
	EdgeRange *node = &poly->ranges[id];

	node->first = first;
	node->last = last;
	if (last - first <= 16)
	{
		node->ymin = node->ymax = vertex(points, first).y;
		for (int i = first + 1; i <= last; i++)
		{
			double y = vertex(points, i).y;
			node->ymin = Min(node->ymin, y);
			node->ymax = Max(node->ymax, y);
		}
	}
	else
	{
		int mid = first + (last - first) / 2;
		int left = index_edges(poly, points, first, mid);
		int right = index_edges(poly, points, mid, last);

		node->right = right;
		node->ymin = Min(poly->ranges[left].ymin, poly->ranges[right].ymin);
		node->ymax = Max(poly->ranges[left].ymax, poly->ranges[right].ymax);
	}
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

	if (!info->known || !info->has_box || info->empty ||
		(info->type != GS_POLYGON && info->type != GS_MULTIPOLYGON) ||
		toast_raw_datum_size(literal) > GS_PREPARED_LIMIT)
		return NULL;
	v = PG_DETOAST_DATUM(literal);
	size = VARSIZE(v);
	p = (const char *) v;
	end = p + size;
	if (size < 32 || (uint8) p[7] != 0x44)
		return NULL;
	p += 24; /* varlena header, SRID, flags, and four cached floats */
	if (info->type == GS_MULTIPOLYGON)
	{
		npolys = read_count(p + 4);
		p += 8;
	}
	poly = palloc0(sizeof(*poly));
	/* Each accepted ring has at least four vertices. A binary tree
	 * over n edges with leaves of 8..16 edges needs fewer than n nodes. */
	poly->rings = palloc(sizeof(Ring) * (1 + size / (4 * sizeof(XY))));
	poly->ranges = palloc0(sizeof(EdgeRange) * (1 + size / sizeof(XY)));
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
		counts = p;
		p += 4 * ((Size) nrings + (nrings & 1));
		for (uint32 r = 0; r < nrings; r++)
		{
			uint32 n = read_count(counts + r * 4);
			Ring *ring;
			XY start, finish;

			if (n < 4 || n > (Size) (end - p) / sizeof(XY))
				return NULL;
			start = vertex(p, 0);
			finish = vertex(p, n - 1);
			if (start.x != finish.x || start.y != finish.y)
				return NULL;
			for (uint32 i = 0; i < n; i++)
			{
				XY pt = vertex(p, i);
				if (!isfinite(pt.x) || !isfinite(pt.y))
					return NULL;
			}
			ring = &poly->rings[poly->nrings++];
			ring->points = p;
			ring->exterior = r == 0;
			ring->root = index_edges(poly, p, 0, n - 1);
			p += n * sizeof(XY);
		}
	}
	return p == end && poly->nrings ? poly : NULL;
}

/* Winding number along a horizontal ray. Decline nearly collinear
 * triples so differences in floating-point contraction cannot change
 * a result across builds. Subnormal products and overflow also redo. */
static bool
crossings(const EdgeRange *ranges, int id, const char *points, double x,
		  double y, int *winding)
{
	const EdgeRange *range = &ranges[id];
	XY a;

	if (y < range->ymin || y > range->ymax)
		return true;
	if (range->right)
		return crossings(ranges, id + 1, points, x, y, winding) &&
			crossings(ranges, range->right, points, x, y, winding);
	a = vertex(points, range->first);
	for (int i = range->first + 1; i <= range->last; i++)
	{
		XY b = vertex(points, i);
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
		if (!crossings(poly->ranges, ring->root, ring->points, x, y, &winding))
			return false;
		in_part = ring->exterior ? winding != 0 : winding == 0;
	}
	*inside = in_part;
	return true;
}
