# Experimental grid for SpatialBoxJoin

The grid is **opt-in at build time**. The default build keeps the packed
tree and the [SP-GiST support](README.md) in `83f68e7`. The grid speeds up
many joins with uniformly distributed keys. It still has slower cases
when it falls back to the tree. It uses no persistent index or extension
catalog changes.

## Results on OSM ways

Each [square tessellation](tiles.sql) covers all 12,710 Thailand ways.
One version rounds the tile size up to a power of two and the other to
the next hundredth of a degree. These are separate inputs with different
match counts. Compare within each row. The baseline is `83f68e7` and
the experiment enables `VEXEC_SPATIAL_GRID=1` on the same PostgreSQL
19.0 and PostGIS 3.7.0 installation.

| Input | Predicate | Result rows | Baseline ms | Experiment ms | Time saved |
|---|---|---:|---:|---:|---:|
| 64 × 64, binary | Line intersection | 13,775 | 10.841 | 9.661 | 10.9% |
| 64 × 64, decimal | Centre intersection | 12,710 | 3.646 | 2.564 | 29.7% |
| 128 × 128, decimal | Line intersection | 15,876 | 31.407 | 31.911 | −1.6% |
| 256 × 256, binary | Line intersection | 17,201 | 48.102 | 38.324 | 20.3% |
| 256 × 256, decimal | Line intersection | 19,353 | 65.656 | 53.416 | 18.6% |
| 256 × 256, decimal | Centre intersection | 12,710 | 11.197 | 8.565 | 23.5% |
| 256 × 256, decimal | ST_DWithin, 0.01° | 23,090 | 149.115 | 138.076 | 7.4% |

At 64 and 256 tiles per axis the executor indexed the tiles. At 128 the
planner put the ways on the build side, and the grid declined the block.
It also declined the existing H3 benchmark with GiST or SP-GiST. Plan
selection still uses the tree cost estimate. In the reverse test, the
256 × 256 decimal line join took 70.781 → 57.734 ms, saving 18.4%.

## What changed from the first grid

The [pg_vexec grid](../../../modules/vexec/exec/spatial_grid.c)
stores each build row's lower corner exactly once. It expands each
probe's lower limits by the maximum measured reach of any build box in
cells. The mapping is monotonic and clamps the maximum into the grid.
An overlapping box must start in that search range. Each candidate
passes the original box comparison and the join's normal predicate checks.

* **Narrow inputs.** The [first prototype](grid.patch) used a square
  grid and required 4,096 rows. The new version divides the available
  cells between the axes in proportion to their spans, including
  single-row and single-column layouts. The minimum is 2,048 rows.
  On the short line join the old prototype took 6.447 → 6.753 ms.
  With the new build the same case took 6.857 → 6.018 ms, and
  7.020 → 5.986 ms with Arrow.
* **Shared edges.** Rounding the shorter axis to the nearest integer
  made some cells too narrow for outward-rounded PostGIS bounds.
  A tile could then touch three cells on one axis, rejecting the block.
  Rounding both dimensions down independently let the 256 × 256 decimal
  test use the grid. The earlier version recorded no grid block and took
  65.702 → 65.510 ms. The final version recorded one.
* **Skew and wide keys.** The executor falls back if one cell has over
  16 entries or a box reaches more than one cell beyond its lower
  corner on either axis. The distribution scan also detects a constant
  lower coordinate. When all X minima are equal, sorting globally by Y
  keeps horizontal strips together. That [empty-gap test](shapes.sql)
  improved from 54.162 to 7.260 ms using the tree. With the inputs
  reversed, probing the grid across the gaps took 16.013 → 3.749 ms.

The executor considers only resident, unpartitioned inner-join blocks.
The tree already reserves at least two integers per row. The grid uses
one per row for IDs and up to one per row for offsets including the
sentinel. It resumes a wide probe at the next row ID when the 64-hit
batch fills. EXPLAIN ANALYZE reports `Grid Blocks` when at least one
block used this representation.

### Other shapes and controls

The [mesh tests](trees.sql) use 16,384 rectangles and 65,536 points
or lines. Median timings include building the index.

| Input | Baseline ms | Experiment ms | Time saved |
|---|---:|---:|---:|
| Ordered mesh, points | 41.105 | 23.477 | 42.9% |
| Shuffled mesh, points | 45.940 | 25.784 | 43.9% |
| ST_DWithin, radius 0.20 | 42.838 | 25.688 | 40.0% |
| Short diagonal lines | 48.561 | 30.935 | 36.3% |
| One column of points | 9.296 | 7.379 | 20.6% |
| One wide key, tree fallback | 14.504 | 15.104 | −4.1% |
| H3 way pairs, GiST | 30.629 | 30.435 | 0.6% |
| Unanalyzed ways, tree fallback | 42.999 | 45.272 | −5.3% |

At 8 MB two grid blocks handled the ordered mesh in 26.443 ms versus
43.884 ms for the tree. The H3 join with only SP-GiST took 33.986 →
33.967 ms. The GiST loader was 2.8% slower in the index comparison.

For a separate check the servers kept their installations and data
directories. Only `vexec.so` changed after full shutdowns. The wide-key
case was still 2.5% and 2.9% slower on the experimental build after
swapping the libraries. The slowdown on unanalyzed ways did not repeat
in either order. The short-line improvement persisted in both.

## Regression checks

Both builds passed all 243 PostgreSQL tests in each of the three
[configurations](README.md#regression-checks), all 50 pg_vexec tests
and all 12 metamorphic cases with seed 1949. The default build passed
14/14 PostGIS pack tests. The opt-in build passed 15/15 including
the grid case. At 768 kB that case used a grid for the first block and
a tree for the last block. It compared both directions of EXCEPT ALL
with native PostGIS.

The [nonspatial sweep](grid-controls.csv) used 150,000 rows, 382
queries and 21 pairs per query per CPU. The table shows median changes
in execution time relative to `83f68e7`. Positive numbers are slower.

| Build | CPU 4 | CPU 6, reversed | Queries over 2% slower in both |
|---|---:|---:|---:|
| Default | +0.24% | 0.00% | 0 |
| Grid enabled | +0.22% | −0.18% | 0 |

On the default build, two shorter controls (`i2_random` and
`f4_filter48`) exceeded 2% in both 81-pair crossover checks on CPU 8.
They did not reproduce in four 151-pair comparisons on CPU 5, which
also included two same-build controls. The two default builds shared
the same address and bytes for the spatial execution loop. Of 1,999
compiled text symbols, only five spatial error paths differed in
address or bytes. The timing comparisons cannot rule out small changes
for individual queries.

### PostGIS 3.7.0 core SQL

In [the paired runs](grid-postgis.csv) all 137 SQL files had identical
output to the baseline within each mode. The 139 checks per run
reported zero failures in off, three in auto and nine in force on all
builds. The [same scan labels](README.md#regression-checks) explain the
differences from native output. No expected files in PostGIS were changed.

| Build | Mode | Pairs | Baseline wall s | Changed wall s | Median paired time change |
|---|---|---:|---:|---:|---:|
| Default | off | 1 | 8.615 | 8.865 | +2.91% |
| Default | auto | 4 | 8.157 | 8.191 | +0.29% |
| Default | force | 3 | 8.615 | 8.260 | −2.55% |
| Default repeat | off | 5 | 8.608 | 8.672 | +0.53% |
| Default repeat | auto | 4 | 8.025 | 7.991 | −0.21% |
| Grid enabled | off | 1 | 7.817 | 8.329 | +6.55% |
| Grid enabled | auto | 4 | 7.911 | 8.026 | +1.41% |
| Grid enabled | force | 3 | 8.014 | 8.077 | +0.47% |

These wall times include the entire test runner. The percentage uses
the median of the ratios within pairs, so it can differ from the ratio
of the two medians. One pair is especially sensitive to other activity
on the host. Use the [same runner and server settings](README.md#reproduction)
with the pair counts above. Round zero is a warmup. The repeat used
fresh clusters with postmasters pinned to CPU 12 and driver to CPU 13.

### How to read the data

[grid-spatial.csv](grid-spatial.csv) records medians, timing ranges,
plan nodes, index names and counters. In reverse runs the first server
is the experiment. CSV percentages always use the first server as the
denominator. The tables above use the baseline. Each compared case
matched native output including duplicates, and box candidate counts
matched across builds.

| Socket suffix | Version |
|---|---|
| `s0` | SP-GiST commit `83f68e7` |
| `ss` | Default build of the second commit |
| `sg` | Final opt-in grid |
| `sr` | Same feature before the independent rounding change |
| `sv1` | Initial square grid applied to `83f68e7` |
| `sa` | First aspect-ratio experiment |
| `sd` | Added single-axis sorting on fallback, before moving the grid to its own file |

In `swap`, `control`, `wide` and `again` rows the last two characters of
the run name identify the builds on servers 1 and 2, respectively.
For example, `swap-g0` puts the grid on server 1 and the baseline on 2.

### Earlier trials

The [archived measurements](trials.csv) used the prior pack revisions.
Their socket names apply only within that file. `sa` and `sz` were the
`f3ef66b` baseline and the SP-GiST plus square-grid prototype. On the
short line case it lost 3.5% with PostgreSQL batches, 4.4% with Arrow
and 3.0% in a 61-pair repeat. These losses motivated the strip layout.

SedonaDB's [join index builder](https://github.com/apache/sedona-db/blob/fafee86cb611b5d309a458b031695c404e17033d/rust/sedona-spatial-join/src/index/default_spatial_index_builder.rs#L164-L227)
uses a Hilbert-packed `RTree<f32>`. The [Hilbert experiment](trial-hilbert.patch)
changed only the ordering in pg_vexec's double-precision binary tree.
The ordered mesh took 38.343 → 38.440 ms, the shuffled one 40.238 →
39.971 ms and the radius join 39.844 → 41.314 ms. There was no consistent
win. `s0` and `sh` in these rows refer to `18210f5` and its Hilbert variant.
All measurements ran in PostgreSQL.

The archived patches contain zero lines of context. For reproduction
use `git apply --unidiff-zero` in a disposable checkout at the exact
revision. Use `83f68e7` for the original `grid.patch` as in `short-v1`
and `18210f5` for `trial-hilbert.patch`. The current grid is built directly
from the module sources.

## Reproduction

Use the [PG19 build, OSM input hashes and private cluster settings](README.md#reproduction).
Keep separate builds and copies of the stopped fixture for the baseline,
default and experimental versions. Use clean objects when changing
the flag. From the repository root in a disposable build tree, with
`PG_CONFIG` set to the experimental server's pg_config, run

```sh
export PG_CONFIG VEXEC_SPATIAL_GRID=1
make -C modules/vexec clean
make -C modules/vexec -j8 COPT=-Werror install
make -C modules/vexec_postgis -j8 COPT=-Werror install
```

Start the server with `vexec_postgis,vexec` preloaded and set PGHOST
to its socket. With the pack's normal dblink and version-test scripts
installed, run `make -C modules/vexec_postgis installcheck`. The same
environment flag adds [spatial_grid.sql](../../../modules/vexec_postgis/test/sql/spatial_grid.sql).
For the default build unset the flag and rebuild from clean objects.

Run the following from this directory in the server PID namespace.
Set `a` to the baseline socket and `b` to the experimental socket.
The driver checks complete result multisets against native execution,
warms each query twice, pins both backends to one logical CPU and
alternates execution order. It records server execution time via
EXPLAIN ANALYZE with node timing off. Planning and transferring query
results are excluded. Some runs shared the host with tests on other
CPUs. Use the paired measurements within a run for comparisons.

```sh
python3 -B indexes.py "$a" "$b" --test trees --cpu 5 --pairs 25
python3 -B indexes.py "$a" "$b" --test shapes --cpu 5 --pairs 25
python3 -B indexes.py "$b" "$a" --test trees --cpu 6 --pairs 23 --layout arrow
python3 -B indexes.py "$b" "$a" --test shapes --cpu 6 --pairs 21 --layout arrow
python3 -B indexes.py "$a" "$b" --test builds --cpu 5 --pairs 17
for side in 64 256
do
  python3 -B indexes.py "$a" "$b" --test tiles --side "$side" --cpu 5 --pairs 17
done
python3 -B indexes.py "$a" "$b" --test tiles --side 128 --cpu 7 --pairs 21
for side in 64 128 256
do
  python3 -B indexes.py "$b" "$a" --test tiles --side "$side" --cpu 7 --pairs 21
done
python3 -B indexes.py "$a" "$b" --cpu 6 --pairs 31 --queries \
  spgist_pairs spgist_loader spgist_centres spgist_spill gist_pairs gist_loader gist_centres \
  both_pairs both_loader both_centres
driver=../2026-12-12-aggregate-kernels/bench.py
python3 "$driver" "$a" "$b" --cpu 4 --pairs 21 --modes auto
python3 "$driver" "$b" "$a" --cpu 6 --pairs 21 --modes auto
```

Repeat the two general sweeps with the default build as `b`. The short
checks used `--queries` with the query names, pair counts and CPU numbers
recorded in the CSV files. For the library crossover use two extra
copies of the stopped fixture and shut down both postmasters before
each library change.

The [standalone check](grid_check.c) compares 2,560 probes with exhaustive
linear scans on five blocks of 2,048–65,536 rows. It includes duplicate
boxes, exact edges, adjacent floating-point values, very small and large
coordinates, unbounded probes and repeated suspensions. The following
passed with PostgreSQL 19 headers.

```sh
gcc -O2 -g -fsanitize=address,undefined,float-cast-overflow \
  -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -I"$(pg_config --includedir-server)" -I../../../modules/vexec -I../../../include \
  grid_check.c ../../../modules/vexec/exec/spatial_grid.c -lm -o /tmp/grid_check
/tmp/grid_check
```
