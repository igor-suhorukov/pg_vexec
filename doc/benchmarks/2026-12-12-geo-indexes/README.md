# Spatial indexes for pg_vexec and PostGIS on PostgreSQL 19

**Keep a working GiST index for the OSM join.** The change in
[spatial.c](../../../modules/vexec/exec/spatial.c) lets `SpatialExtentFilter`
use a compatible existing SP-GiST index. On a table with only SP-GiST
on the polygon key, the median way–cell join fell from 56.643 to 33.135 ms.
GiST took 27.562 ms. Adding both indexes gave no advantage for this join.

The [grid experiments](GRID.md) test a separate, opt-in index built
inside the join. They include rectangular grids, contiguous OSM tiles,
fallbacks and a Hilbert packing comparison.

## Existing PostGIS indexes

The [OSM fixture](../2026-12-12-osm-spatial/README.md#reproduction)
contains 12,710 Thailand ways and 41,380 global cell geometries. The
table shows median server execution time in milliseconds with auto mode,
PostgreSQL batches and 31 alternating pairs per case. The baseline is
`e82b018`. Both builds used the same PostGIS and kernel pack binaries.
Only SP-GiST eligibility in the planner changed.

| Index on bounds | Query | Baseline | Changed | Time saved |
|---|---|---:|---:|---:|
| SP-GiST | 25,713 way–cell pairs | 56.643 | 33.135 | 41.5% |
| SP-GiST | 12,710 ordered cell arrays | 61.549 | 38.267 | 37.8% |
| SP-GiST | 12,710 centre–cell pairs | 8.300 | 5.169 | 37.7% |
| SP-GiST | Way–cell pairs at 4 MB | 49.408 | 49.696 | −0.6% |
| GiST | Way–cell pairs | 27.524 | 27.562 | −0.1% |
| GiST | Ordered cell arrays | 33.400 | 33.484 | −0.3% |
| GiST | Centre–cell pairs | 5.126 | 5.127 | 0.0% |
| Both | Way–cell pairs | 27.574 | 27.654 | −0.3% |
| Both | Ordered cell arrays | 33.448 | 33.454 | 0.0% |
| Both | Centre–cell pairs | 5.144 | 5.135 | 0.2% |

The SP-GiST line plan went from scanning the global input to one
`Extent Index` search. Both plans visited 29,459 candidate pairs and
reported 1,349 exact predicate tests. On the other CPU with server order
reversed, the SP-GiST line join took 69.123 → 32.099 ms. With both
indexes the planner chose GiST for lines and SP-GiST for centres.
An earlier Arrow comparison took 61.055 → 36.690 ms for lines.
See [spatial.csv](spatial.csv) for plans, rechecks and timing ranges.

The planner prices each eligible index with the statistics box. The
executor computes the actual search box from visible probe rows and keeps
the original predicate. The first key must support tuple scans, match the
column and collation, and expose the pack-certified 2-D `&&` operator
in its own operator family. Partial and ND-only indexes are excluded.
The [regression cases](../../../modules/vexec_postgis/test/sql/spatial_join.sql)
include a distant line inserted twice after ANALYZE, empty and NULL
geometries, point counts, unsuitable indexes and insufficient work memory.
The line optimization stays off when the full build is expected to spill.

### Physical order and BRIN

[windows.py](windows.py) measured `ST_Intersects(bounds, ST_MakeEnvelope(...))`
on copies of the cell table. The regional window returned 889 rows. The
table shows medians from 23 randomized rounds in [windows.csv](windows.csv).
The two layouts were ordered by `hashint4(id),id` and `bounds,id`.
PostGIS 3.7.0 uses a Hilbert key in `liblwgeom/gbox.c` for geometry ordering.

| Index | Shuffled ms | Geometry order ms | Index size on ordered heap |
|---|---:|---:|---:|
| None | 5.326 | 3.881 | 0 |
| GiST | 0.906 | 0.553 | 1,672 KiB |
| SP-GiST | 0.987 | 0.567 | 2,096 KiB |
| BRIN, 16 pages per range | 6.212 | 0.582 | 40 KiB |
| BRIN, 128 pages per range | 6.326 | 0.660 | 24 KiB |

For an already spatially ordered heap with a tight index-size budget,
BRIN with 16 pages per range came within 0.029 ms of GiST. It touched
292 local blocks in geometry order and 8,516 shuffled. On the latter
heap even a sequential scan beat BRIN. For a 23-row city window on the
ordered heap, GiST took 0.037 ms and BRIN16 took 0.064 ms. For a broad
19,634-row window the benefit varied with layout. These are read timings.
They exclude sorting, index construction and write costs. BRIN uses a
bitmap scan and remains outside the single tuple-scan interface used by
the extent filter.

## Regression checks

* PostgreSQL `REL_19_STABLE` passed 243/243 tests in each configuration
  (installed without preload, preloaded off, preloaded explain).
* pg_vexec passed 50/50 and 12 metamorphic cases with seed 1949.
  The PostGIS pack passed 14/14, including the new SP-GiST cases.
* The configured PostGIS 3.7.0 core suite ran 139 checks per invocation,
  including 137 captured SQL outputs. Within each mode every baseline
  and changed output matched byte for byte. [postgis.csv](postgis.csv)
  includes warmups, failure counts, return codes and SHA-256 digests.

| PostGIS mode | Measured pairs on final pack | Baseline wall s | Changed wall s | Raw failures on each |
|---|---:|---:|---:|---:|
| off | 1 | 8.522 | 8.499 | 0 |
| auto | 6 | 7.928 | 7.895 | 3 |
| force | 3 | 7.790 | 7.575 | 9 |

Auto differed from native in `regress_brin_index`, `regress_brin_index_3d`
and `regress_index`. Force also differed in `regress_brin_index_geography`,
`regress_gist_index_nd`, `regress_spgist_index_2d`, `regress_spgist_index_3d`,
`regress_spgist_index_nd` and `temporal_knn`. Replacing only `Vec Seq Scan`
and `Vec Bitmap Heap Scan` with their native node names made all 137 files
identical to off. The raw failures remain visible. This comparison covers
the configured core SQL tests, excluding optional modules, upgrades,
loader/dumper and slow tests. Whole-run wall clocks include client and
test harness activity. The median of paired auto time ratios changed by
−0.43% and force by −0.25% on the final pack.

The [general controls](controls.csv) ran 382 queries on 150,000 rows
with 21 pairs each. Median changed/baseline time ratios were 1.00145 and
0.99844 with order reversed on another CPU. Two queries were over 2%
slower in both passes, `lazy` and `wide_mod128`. The former, a text
filter, was 4.5% slower at the median of five additional server pairs.
On the final pack a 101-pair rerun took 6.841 → 6.804 ms and
1.065 → 1.062 ms respectively.

For [additional checks](rechecks.csv) the servers kept their paths and
data directories. Only `vexec.so` was exchanged after full shutdowns.
Across eight comparisons balanced by server, `lazy` ranged from 1.3%
faster to 5.3% slower (median 1.26% slower) and `wide_mod128` had a
0.19% median slowdown. Identical baseline binaries differed by 1.6% on
`lazy`. The 4 MB line join showed a median 0.95% slowdown across four
71-pair comparisons, ranging from 0.47% faster to 1.59% slower with
the same plan and counters. The point control that initially slowed
4.28% was faster in one crossover and slower in the other. The full
sweep shows little overall change. Small per-query regressions remain
possible.

## Reproduction

Use disposable servers. The index driver drops and creates fixture
indexes inside rolled-back transactions and needs exclusive DDL locks.
Use separate copies for concurrent runs. Follow the [fixture setup and
input hashes](../2026-12-12-osm-spatial/README.md#reproduction) and
[build and server settings](../2026-12-12-osm-refinement/README.md#reproduction).
This run used a Ryzen 9 9955HX3D, GCC 14.2, PG 19.0 at
`29552d60514c85a069245110f3754f21ea8be32e`, PGXS with `COPT=-Werror`,
GEOS 3.13.1, PROJ 9.6.0 and PostGIS 3.7.0. The local PostGIS source
archive had SHA-256
`c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`.
Configure it with the target pg_config and
`--without-raster --without-topology --without-sfcgal --without-gui
--without-address-standardizer --without-interrupt-tests --without-protobuf`.

The OSM clusters were clones of one stopped fixture, C locale, UTF8,
`vexec_postgis,vexec` preloaded, 384 MB shared buffers, 256 MB temp
buffers, 128 MB work memory unless specified, fsync and autovacuum off.
The SELECT drivers disable JIT and parallelism and pin both sessions to
one CPU. After two warmups they alternate server order and record
`EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)` execution times
excluding planning and result transfer. The spatial driver compares
sorted rows including duplicates and preserves array order against
`vexec.mode=off`. For mesh queries it rolls back a temporary GiST index
used to obtain the native reference before measuring the unindexed join.

The CSV columns `before` and `after` follow command-line order. Reverse
runs put the changed build first. Percentages in the CSV always use
the first server as denominator. The tables above use the baseline.

| Socket suffixes | Baseline | Changed |
|---|---|---|
| `sl`, `sm` | `e82b018` | SP-GiST eligibility |
| `sj`, `sk` including numbered copies | `f3ef66b` | Same SP-GiST change |

The two SP-GiST comparisons used identical core binaries, with the
matching pack revision on both sides of each comparison. The initial
Arrow run `spgistrev` had high timing variance and was repeated as
`arrow` on fresh copies. Both are retained. For `cross`, `point` and
`spill` runs the last two letters identify the first and second builds
(`l` baseline, `m` changed). In `postgis.csv` the middle component of
`server` identifies the build and round zero warms up the suite.

Run from this directory with `PGUSER` and `PGDATABASE` set, psql on PATH
and Python in the server PID namespace. Use the socket names above or
substitute local ones. Build each variant before starting its own server.

```sh
q="spgist_pairs spgist_loader spgist_centres spgist_spill gist_pairs gist_loader gist_centres both_pairs both_loader both_centres"
python3 indexes.py /tmp/sl /tmp/sm --cpu 4 --pairs 31 --queries $q
python3 indexes.py /tmp/sm /tmp/sl --cpu 6 --pairs 31 --queries $q
python3 indexes.py /tmp/sj /tmp/sk --cpu 5 --pairs 25
python3 indexes.py /tmp/sk1 /tmp/sj1 --cpu 5 --pairs 25 --layout arrow --queries $q
python3 windows.py /tmp/sk --cpu 6 --rounds 23
driver=../2026-12-12-aggregate-kernels/bench.py
python3 "$driver" /tmp/sj /tmp/sk --cpu 4 --pairs 21 --modes auto
python3 "$driver" /tmp/sk /tmp/sj --cpu 6 --pairs 21 --modes auto
python3 "$driver" /tmp/sl /tmp/sm --cpu 4 --pairs 101 --modes auto --queries lazy wide_mod128 nullable_all scan_four
```

For the PostGIS tests use two fresh private clusters as in the
[suite instructions](../2026-12-12-osm-refinement/README.md#reproduction).
Set `src` to the configured release tree and `m` and `l` to distinct
socket directories. The runner prints the directory of captured files.

```sh
runner=../2026-12-12-osm-refinement/postgis.py
taskset -c 10 python3 "$runner" "$src" "$m" "$l" --mode off --pairs 1
taskset -c 10 python3 "$runner" "$src" "$m" "$l" --mode auto --pairs 6
taskset -c 10 python3 "$runner" "$src" "$m" "$l" --mode force --pairs 3
```
