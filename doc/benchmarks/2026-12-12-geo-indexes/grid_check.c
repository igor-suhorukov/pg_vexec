/* SPDX-License-Identifier: Apache-2.0 */
/* Compare every grid hit with a linear scan, including suspended batches. */
#include "postgres.h"
#include <math.h>
#include "exec/spatial.h"

static uint32 seed = 1949;

static uint32
next_random(void)
{
	seed = seed * 1664525U + 1013904223U;
	return seed;
}

static void
check_block(int nx, int ny, double scale)
{
	int n = nx * ny;
	SpatialRow *rows = calloc(n, sizeof(*rows));
	bool *seen = calloc(n, sizeof(*seen));
	int *buffer = malloc(2 * n * sizeof(int));
	SpatialGrid grid = {0};
	VexecBox2D unbounded = {-INFINITY, INFINITY, -INFINITY, INFINITY};

	for (int i = 0; i < n; i++)
	{
		int k = (i * 7919) % n;
		double x = (k % nx - nx / 2) * scale;
		double y = (k / nx - ny / 2) * scale;

		rows[i].box = (VexecBox2D) {x, nx == 1 ? x : x + 0.5 * scale,
									 y, ny == 1 ? y : y + 0.5 * scale};
	}
	rows[0].box = rows[1].box;
	if (vexec_grid_build(&grid, rows, n, buffer) != SPATIAL_GRID)
		abort();
	for (int i = 0; i < 512; i++)
	{
		VexecBox2D p = rows[next_random() % n].box;
		int hits[HIT_BATCH], count;
		bool first = true;

		switch (i % 8)
		{
			case 0: p = unbounded; break;
			case 1: p.xmin = p.xmax; p.ymin = p.ymax; break;
			case 2: p.xmin = nextafter(p.xmax, INFINITY); p.xmax = INFINITY; break;
			case 3: p.ymax = nextafter(p.ymin, -INFINITY); p.ymin = -INFINITY; break;
			case 4: p = box_union(p, rows[next_random() % n].box); break;
			case 5: p.xmin = -INFINITY; p.xmax = INFINITY; break;
			case 6: p.ymin = -INFINITY; p.ymax = INFINITY; break;
		}
		memset(seen, 0, n * sizeof(bool));
		do
		{
			count = vexec_grid_hits(&grid, rows, &p, first, hits);
			first = false;
			if (count < 0 || count > HIT_BATCH)
				abort();
			for (int k = 0; k < count; k++)
			{
				if (hits[k] < 0 || hits[k] >= n || seen[hits[k]])
					abort();
				seen[hits[k]] = true;
			}
		} while (count == HIT_BATCH);
		for (int j = 0; j < n; j++)
			if (seen[j] != overlaps(&p, &rows[j].box))
				abort();
	}
	rows[0].box = unbounded;
	if (vexec_grid_build(&grid, rows, n, buffer) == SPATIAL_GRID)
		abort();
	free(buffer);
	free(seen);
	free(rows);
}

int
main(void)
{
	check_block(64, 64, 1);
	check_block(256, 256, 0.01);
	check_block(2048, 1, 1e-100);
	check_block(1, 2048, 1e100);
	check_block(73, 47, 0.3);
	return 0;
}
