/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Bounded uniform grid for a resident SpatialBoxJoin block. */
#include "postgres.h"

#include <math.h>

#include "exec/spatial.h"

/* The same monotone mapping is used for both ends of every box. Clamp
 * before conversion, including for an unbounded probe or a rounded maximum. */
static inline int
grid_coord(double value, double origin, double scale, int side)
{
	double		offset = (value - origin) * scale;

	return offset <= 0 ? 0 : offset >= side ? side - 1 : (int) offset;
}

/* Index each lower corner exactly once. For an overlapping pair, the build
 * lower corner is at most dx/dy cells below the probe minimum and cannot
 * exceed its maximum. Measure this reach in cells, avoiding subtraction of
 * floating-point box widths at a boundary. Always recheck the original box. */
static bool
pack_grid(SpatialGrid *g, const SpatialRow *rows, int nrows, void *buffer, VexecBox2D bounds)
{
	int			limit = nrows - 1;
	int			nx, ny, cells;
	double		w = bounds.xmax - bounds.xmin;
	double		h = bounds.ymax - bounds.ymin;
	double		short_side;

	if (!isfinite(w) || !isfinite(h) || (w == 0 && h == 0))
		return false;

	/* Size the short axis first. A strip needs only one row or column.
	 * The tree holds at least two ints per build row. Spend at most
	 * nrows - 1 on cells, one on the sentinel and nrows on row IDs. */
	StaticAssertStmt(2 * sizeof(VexecBox2D) >= 2 * LEAF_ROWS * sizeof(int),
					 "grid exceeds tree budget");
	/* Round both dimensions down independently. Rounding one up can
	 * make its cells narrower than adjacent tiles by a few ulps, which
	 * would reject the grid when a cached box straddles both edges. */
	short_side = sqrt(limit * (Min(w, h) / Max(w, h)));
	short_side = Max(1.0, short_side);
	nx = (int) (w >= h ? limit / short_side : short_side);
	ny = (int) (w >= h ? short_side : limit / short_side);
	cells = nx * ny;
	Assert(cells <= limit);
	g->xscale = w == 0 ? 1 : nx / w;
	g->yscale = h == 0 ? 1 : ny / h;
	if (!isfinite(g->xscale) || !isfinite(g->yscale))
		return false;
	g->starts = buffer;
	g->ids = g->starts + cells + 1;
	memset(g->starts, 0, cells * sizeof(int));
	g->dx = g->dy = 0;
	for (int i = 0; i < nrows; i++)
	{
		const VexecBox2D *b = &rows[i].box;
		int			x = grid_coord(b->xmin, bounds.xmin, g->xscale, nx);
		int			y = grid_coord(b->ymin, bounds.ymin, g->yscale, ny);
		int			dx = grid_coord(b->xmax, bounds.xmin, g->xscale, nx) - x;
		int			dy = grid_coord(b->ymax, bounds.ymin, g->yscale, ny) - y;

		/* Wide boxes or hot cells favor the tree. Bound a point lookup
		 * to four cells and at most one batch of box comparisons. */
		if (dx > 1 || dy > 1 || ++g->starts[y * nx + x] > HIT_BATCH / 4)
			return false;
		g->dx = Max(g->dx, dx);
		g->dy = Max(g->dy, dy);
	}
	/* Turn counts into end offsets, then fill backwards to leave starts.
	 * The sentinel lets a probe read each horizontal run as one range. */
	for (int i = 1; i < cells; i++)
		g->starts[i] += g->starts[i - 1];
	g->starts[cells] = nrows;
	for (int i = nrows - 1; i >= 0; i--)
	{
		const VexecBox2D *b = &rows[i].box;
		int			x = grid_coord(b->xmin, bounds.xmin, g->xscale, nx);
		int			y = grid_coord(b->ymin, bounds.ymin, g->yscale, ny);

		g->ids[--g->starts[y * nx + x]] = i;
	}
	g->bounds = bounds;
	g->nx = nx;
	g->ny = ny;
	return true;
}

/* A rejected grid can still tell the tree when all lower corners have
 * the same X. Sort globally by Y instead of splitting a strip across
 * arbitrary X slices. Likewise skip the second sort for a constant Y. */
SpatialPacking
vexec_grid_build(SpatialGrid *g, const SpatialRow *rows, int nrows, void *buffer)
{
	VexecBox2D bounds = rows[0].box;
	double		max_xmin = bounds.xmin;
	double		max_ymin = bounds.ymin;

	Assert(nrows >= GRID_MIN_ROWS);
	for (int i = 1; i < nrows; i++)
	{
		const VexecBox2D *b = &rows[i].box;

		bounds = box_union(bounds, *b);
		max_xmin = Max(max_xmin, b->xmin);
		max_ymin = Max(max_ymin, b->ymin);
	}
	if (pack_grid(g, rows, nrows, buffer, bounds))
		return SPATIAL_GRID;
	if (max_xmin == bounds.xmin)
		return SPATIAL_SORT_Y;
	if (max_ymin == bounds.ymin)
		return SPATIAL_SORT_X;
	return SPATIAL_STR;
}

/* Each horizontal run owns a contiguous range of row IDs. A full batch
 * leaves pos at the next ID in that run for the next call. */
int
vexec_grid_hits(SpatialGrid *g, const SpatialRow *rows, const VexecBox2D *b,
				bool first, int *hits)
{
	int			n = 0;

	if (first)
	{
		int x, y, xmax, ymax;

		if (!overlaps(b, &g->bounds))
			return 0;
		x = grid_coord(b->xmin, g->bounds.xmin, g->xscale, g->nx) - g->dx;
		y = grid_coord(b->ymin, g->bounds.ymin, g->yscale, g->ny) - g->dy;
		xmax = grid_coord(b->xmax, g->bounds.xmin, g->xscale, g->nx);
		ymax = grid_coord(b->ymax, g->bounds.ymin, g->yscale, g->ny);
		x = Max(0, x);
		g->width = xmax - x + 1;
		g->cell = Max(0, y) * g->nx + x;
		g->last_cell = ymax * g->nx + x;
		g->pos = g->starts[g->cell];
	}
	for (;;)
	{
		int end = g->starts[g->cell + g->width];

		while (g->pos < end)
		{
			int i = g->ids[g->pos++];

			if (overlaps(&rows[i].box, b))
			{
				hits[n++] = i;
				if (n == HIT_BATCH)
					return n;
			}
		}
		if (g->cell == g->last_cell)
			break;
		g->cell += g->nx;
		g->pos = g->starts[g->cell];
	}
	return n;
}
