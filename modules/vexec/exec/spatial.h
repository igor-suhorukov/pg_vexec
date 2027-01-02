/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Internal storage shared by SpatialBoxJoin's block indexes. */
#ifndef VEXEC_SPATIAL_H
#define VEXEC_SPATIAL_H

#include "access/htup.h"
#include "vexec_kernels.h"

#define LEAF_ROWS 8
#define HIT_BATCH 64
#define GRID_MIN_ROWS 2048

typedef struct SpatialRow
{
	VexecBox2D	box;
	MinimalTuple tuple;
	struct varlena *spill_key;
	pgoff_t		offset;
	int			fileno;
	uint32		len;
	bool		matched;
	uint8		visits_to_prepare;
	VexecPreparedPredicate test;
	void	   *prepared;
} SpatialRow;

/* Grid and tree share the index allocation.
 * Only the cursor (cell, last_cell, width and pos) changes between probes. */
typedef struct SpatialGrid
{
	VexecBox2D bounds;
	double		xscale, yscale;
	int			nx, ny, dx, dy;
	int		   *starts, *ids;
	int			cell, last_cell, width, pos;
} SpatialGrid;

static inline bool
overlaps(const VexecBox2D *a, const VexecBox2D *b)
{
	return a->xmin <= b->xmax && b->xmin <= a->xmax &&
		a->ymin <= b->ymax && b->ymin <= a->ymax;
}

static inline VexecBox2D
box_union(VexecBox2D a, VexecBox2D b)
{
	VexecBox2D merged = {Min(a.xmin, b.xmin), Max(a.xmax, b.xmax),
						 Min(a.ymin, b.ymin), Max(a.ymax, b.ymax)};

	return merged;
}

typedef enum SpatialPacking
{
	SPATIAL_STR,
	SPATIAL_SORT_X,
	SPATIAL_SORT_Y,
	SPATIAL_GRID
} SpatialPacking;

extern SpatialPacking vexec_grid_build(SpatialGrid *g, const SpatialRow *rows,
									   int nrows, void *buffer);
extern int vexec_grid_hits(SpatialGrid *g, const SpatialRow *rows, const VexecBox2D *box,
						   bool first, int *hits);

#endif
