# Assigning OSM ways to H3 cells on REL_19_STABLE

The baseline is pg_vexec `7642f14`. The final build uses the same
source as `9f67a75` after two experiments were withdrawn in `f8a571f` and
`580777d`. Both servers used PostgreSQL 19.0
from `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`.
The key distinction for this workload is whether PostgreSQL chooses
`SpatialBoxJoin`. The loader's parallel plan used a nested loop on both
builds. The new code helps when the join uses pg_vexec's box tree.

## Loader measurements and advice

`load.py` runs the first assignment `CREATE TABLE AS` from
`ways_32767_import.sql` after `COPY FREEZE` in the same transaction.
It keeps the typed columns, `ST_Intersects`, `UNION`, `unnest` and ordered
`array_agg`. Each value below is the median server execution time in ms
over 17 alternating pairs against `9f67a75`. Each pair used the same
settings on both servers, including the loader's `max_parallel_workers_per_gather=6` and
`random_page_cost=1.1`. We tested two session memory budgets explicitly.

| Existing cell array | work_mem | Plan choice | Baseline | `9f67a75` |
|---|---:|---|---:|---:|
| NULL | 128 MB | Parallel nested loop | 172.174 | 172.376 |
| NULL | 128 MB | Box join | 161.296 | 104.731 |
| Two copies of first matching cell | 128 MB | Parallel nested loop | 113.964 | 113.339 |
| Two copies of first matching cell | 128 MB | Box join | 155.609 | 107.702 |
| NULL | 4 MB | Parallel nested loop | 171.663 | 171.156 |
| NULL | 4 MB | Box join | 193.877 | 192.359 |
| Two copies of first matching cell | 4 MB | Parallel nested loop | 112.804 | 114.459 |
| Two copies of first matching cell | 4 MB | Box join | 198.682 | 197.829 |

For a similar regional load at 128 MB with NULL arrays, try
`SET LOCAL enable_nestloop = off` just before the assignment, then restore
the prior setting before the next statement. That was the only setting
changed between the two plans at each memory budget. On `9f67a75`
it took 39% off the NULL-array case, with much less benefit after
seeding. Keep the normal planner choice at 4 MB on this sample. This is
why the changes leave the server's planner settings alone. Check
`EXPLAIN (ANALYZE, TIMING OFF)` on a representative staging table first.
Use a transaction you can roll back since this executes the statement.

Disabling parallelism alone still picked the nested loop and took
240 ms with NULL arrays on `9f67a75`. Adding `ANALYZE` to that serial
experiment brought assignment down to 71 ms but cost another 153 ms
to analyze the staging table once. Raising the serial random page cost
to 4 instead gave 92 ms for NULL arrays and 244 ms for seeded arrays.
The different table contents and sizes can change the plan. These runs
exclude COPY, the seed update, later table creation and index maintenance.

### Delta update

`update.py` takes the actual UPDATE from `update_apply.sql` and recreates
the unlogged staging table before each run. All 12,710 rows here are
in region 32767. The full UPDATE kept its native plan for EvalPlanQual
and took 262.527 ms on the baseline and 261.423 ms on the final build
over 11 alternating pairs.

On the final build we also tested an isolated staging table and stable
cell boundaries. Materializing assignments with a box join and then
updating from the temporary table took **132.997 ms** combined, compared
with **270.023 ms** for the original UPDATE in the same 11-pair run.
This 50.7% reduction includes a SQL change. The separate SELECT can
also use parallelism. As a control on `adb6b36`, staging with a parallel
nested loop took 170.097 vs 266.227 ms over 17 pairs. Only the sum of
the two server execution times is compared. The extra planning,
round trips, setup, ANALYZE and transaction completion are outside the
timing. The script checks the resulting arrays against the original
statement in native mode. Two statements may see different snapshots
under READ COMMITTED, so this advice assumes the inputs remain stable.
The external loader was left unchanged. To test the staged approach
inside its update transaction, replace only the assignment UPDATE.
This example assumes the normal `enable_nestloop` default.

```sql
SET LOCAL enable_nestloop = off;
CREATE TEMP TABLE assigned ON COMMIT DROP AS
SELECT id, array_agg(h3_3 ORDER BY h3_3) AS h3_3_multi_regions
FROM (
    SELECT w.id, b.id AS h3_3
    FROM osm_delta_ways w
    JOIN h3_3_bounds_complex b ON ST_Intersects(w.linestring, b.bounds)
    WHERE w.h3_3 = 32767
    UNION
    SELECT w.id, unnest(w.h3_3_multi_regions)
    FROM osm_delta_ways w WHERE w.h3_3 = 32767
) a GROUP BY id;
SET LOCAL enable_nestloop = DEFAULT;
UPDATE osm_delta_ways p SET h3_3_multi_regions = h.h3_3_multi_regions
FROM assigned h WHERE p.id = h.id;
```

## Where the time went

These are the underlying SELECTs in automatic mode, with parallelism
disabled and PostgreSQL's default random page cost. Times are medians
in ms from 25 alternating pairs on the final build against the baseline.
The separate unanalyzed copy was made with INSERT. The table above
measures the transactional loader directly.

| Query | Baseline | Combined | Time saved |
|---|---:|---:|---:|
| Analyzed line and cell pairs | 144.224 | 60.722 | 57.90% |
| Analyzed assignment | 138.990 | 66.833 | 51.92% |
| Unanalyzed assignment | 109.598 | 75.450 | 31.16% |
| Assignment filtered by `h3_3=32767` as in `update_apply.sql` | 139.806 | 92.739 | 33.67% |
| Analyzed assignment at 4 MB | 111.371 | 75.536 | 32.18% |
| Actual way centres against cells | 5.209 | 5.184 | 0.48% |
| Coordinate extraction | 1.324 | 1.323 | 0.08% |
| Envelope filter | 2.015 | 2.028 | -0.65% |
| Synthetic interior points | 7.388 | 6.986 | 5.44% |
| Synthetic lines ending inside | 27.916 | 6.662 | 76.14% |
| Synthetic lines crossing with both ends outside | 28.294 | 28.596 | -1.07% |

Reversing the servers and using Arrow on another CPU gave 154.694 to
68.947 ms for analyzed assignment, 108.306 to 68.255 ms before analysis
and 154.799 to 92.766 ms with the delta filter. The crossing-only case
was 1.6% slower there. A 101-pair repeat on CPU 5 measured 28.273 and
28.274 ms. Treat that case as having no demonstrated benefit.

## Experiments behind each change

HeavyDB `c657848d2` in `QueryEngine/ExtensionFunctionsGeo.hpp` checks
boxes in `ST_Intersects_LineString_Polygon` and tests the first point in
`ST_Distance_LineString_Polygon`. Here either strictly interior endpoint
can prove a hit. No distance tolerance is used. In SedonaDB `fafee86cb`,
`rust/sedona-spatial-join/src/refine/geos.rs` chooses a preparation side
in `select_intersects` and reuses geometry in `refine_prepare_build` and
`refine_prepare_probe`. Its `tg.rs` also distinguishes the two orientations.
Here the executor observes reuse in the chosen PostgreSQL plan. It spends
only the block's remaining memory and falls back to the SQL predicate.

The five comparisons are against the preceding change. The
improvements overlap, so use the combined measurements for the total.

1. `3d60142` skips a PostGIS version lookup for each prepared polygon
   when the other column can only contain Point or MultiPoint values.
   The literal path still checks support for collections. In 41 pairs
   the point control went from 7.568 to 7.022 ms and the actual centres
   from 5.182 to 5.198 ms. A reverse run confirmed the point control
   improvement at 7.522 to 7.297 ms.
2. `d3de3b6` prepares a simple polygon on its second visit. In 19 pairs
   the analyzed join went from 139.894 to 80.409 ms and assignment from
   135.203 to 86.748 ms. A native endpoint check found 23,201 of 25,713
   matches had an interior endpoint. The optimized join proved 21,584
   of 29,459 candidates and sent 7,875 to PostGIS. The initial version
   lost 7.75% on crossing-only lines. Giving up after 32 unresolved
   attempts with no successful proof limited that cost to 0.4% in the
   isolated comparison.
3. `fe9f175` prepares the polygon on the probe side when the first batch
   has at least four candidates. In 21 pairs this reduced unanalyzed
   assignment from 96.182 to 60.668 ms and 4 MB assignment from 111.187
   to 72.457 ms. The reversed tree proved 21,622 candidates and sent
   7,837 to PostGIS. Preparation survives a 64-candidate batch boundary.
4. `bd973c0` prices an indexed polygon build for unfiltered, typed
   intersections. One GiST search on the current line extent returned
   854 of 41,380 cells. In 19 pairs assignment dropped from 88.109 to
   63.686 ms. A trial without the memory check lost 9.46% at 16 MB
   (48.342 to 52.916 ms over 13 pairs). Requiring room for the full
   polygon build kept the 4 and 16 MB plans unchanged. Initial differences
   of 2.84% and 4.17% fell below 0.7% on a 31-pair reversal. Statistics
   affect path choice only. A regression test inserts a distant duplicate
   line after analysis and checks that both copies are found.
5. `9f67a75` specializes the cached heap reader once per page for one
   or two fixed columns. The broad comparison after the spatial changes
   showed repeated losses around 2% on narrow filters. In 81-pair trials
   on Arrow, `f8_filter64` was 2.2% slower, 2.4% slower after changing
   link order and 2.2% slower with function alignment. Specializing widths
   one and two saved 1.0%. Adding width three lost 6.7%. Against
   `bd973c0` the selected implementation saved 14.1% and 14.7% on the
   single-column scans, 3.1% on two columns and 1.2% on `f8_filter64`
   in 71 pairs. A four-column `Seq Scan` control outside the reader
   was 6.3% slower than that parent and 3.2% apart on reversal. See
   the original-baseline controls for the combined result.

### Changes withdrawn after wider tests

`adb6b36` skipped payload materialization in zero-column spatial joins.
It reduced count times for interior lines from 6.639 to 6.149 ms and
points from 7.158 to 6.703 ms in 43 pairs. The combined binary showed a
repeatable loss on the text GROUP BY control. On 50,000 rows this held
over 301 pairs (1.523 to 1.548 ms) and at one million rows over 81 pairs
(50.280 to 51.042 ms). That control does not use a spatial join. The
measurements establish a difference between binaries, without isolating
a microarchitectural cause.

A trial that skipped the last field's length calculation helped grouping
but slowed several wide text scans by 2–4% even after reversing the
servers. We discarded that trial. `f8a571f` also withdrew the count-only
change and retained the missing-value optimization. Against `7642f14`,
the resulting grouping control took 4.534 vs 4.552 ms in 61 pairs and
1.534 vs 1.530 ms in 111 reversed pairs on 50,000 rows.

The single missing-value shortcut in `839c3fb` saved 24% against
`9f67a75` after the count change was removed. In the wider test, a
50,000-row nullable projection lost 4.1% and 4.0% in both orders.
The difference fell to 0.4% on another CPU. Crossing-only lines lost
2.1% in the original order and 1.7% in the reverse run. `580777d`
withdrew the remaining experiment and retained the five changes above.
The benchmark CSVs keep the results of the withdrawn builds for comparison.

## Wider REL_19_STABLE checks

The 382-query driver ran each case 31 times per build in each of three
configurations. Medians below are across per-query percentage reductions.
They give equal weight to short and long queries.

| Layout | Mode | Rows | Median time saved | Initially slower by over 1.5% |
|---|---|---:|---:|---:|
| PostgreSQL | auto | 150,000 | 4.60% | 12 |
| Arrow | auto | 150,000 | 4.40% | 15 |
| PostgreSQL | force | 50,000 | 4.75% | 35 |

All 62 flagged comparisons were repeated over 101 pairs with the sockets
reversed on CPU 7. Six were still over the threshold, by 1–2 microseconds
each. At 501 pairs the five forced cases tied. In 301 pairs at 150,000
rows the remaining `series_mod8_n64` case took 0.116 and 0.117 ms.
At one million rows the corresponding forced run took 0.700 and 0.708 ms.
One further 50,000-row `nullable_last` check was 3.7% slower. In 301
pairs on each of CPUs 4, 6 and 7 it was 0.4–0.5% slower. At one million
rows it took 11.848 and 11.842 ms.
The 150,000-row four-column Seq Scan control improved 1.0% and 0.6% on
the PostgreSQL and Arrow paths against the original baseline.
The forced four-column VecScan saved 0.3%. Small negative medians remain
in the CSVs. This is a check on this binary, machine and data set.

All 50 core and 14 PostGIS regression tests, 12 metamorphic cases (seed
1949), and all 243 PostgreSQL regression tests in each of the installed,
off and explain runs passed. The core and pack suites ran in separate
clusters with their test-specific preload lists.

## Reproduction

The OSM SQL comes from `openstreetmap_h3` at `cc006aaff5be`, under
`loader/src/main/resources`. The fixture uses the cell table, geography
segmentization at 5 km, both GiST indexes and way column types from
`database_init.sql`. The unpartitioned input matches the loader's
staging table. The old Thailand export has 13 fields, so
`h3_3_multi_regions` starts NULL. The seeded variant updates every row
before timing, which also changes its physical storage.

| Input available to the server under `/inputs` | Rows | SHA-256 |
|---|---:|---|
| Thailand ways partition `32767.tsv` | 12,710 | `594cc6f8eb381fbfc08c163619a1088cbf011cb7d70f040c14d14475ed8922de` |
| Loader resource `h3_poly.tsv.gz` | 41,380 | `3d3b9e5e2becdfc93f251fc92d166dbefcece109915aae66ac592eeeefe8424b` |

The way and cell geometries averaged 102.30 and 97.02 vertices.
The data files are external. The scripts require an existing compatible
export, the loader checkout, and a local account permitted to run the
loader's server-side COPY and zcat in a disposable database. They do
not require the H3 extension. [plans.sql](plans.sql) reproduces the
[counters and fixture checks](plans.txt).

Build pg_vexec and vexec_postgis separately for each revision against
the same PG19 source. The machine used an AMD Ryzen 9 9955HX3D, GCC
14.2, PostGIS 3.7.0 and GEOS 3.13.1. The early isolated spatial runs
used a minimal PostgreSQL build without ICU, zlib or readline and also
preloaded vexec_testpack. The combined comparisons used ICU 76,
libxml, zlib, LZ4 and zstd, without readline. Preload
`vexec_postgis,vexec`, use C locale and UTF8, shared_buffers 384 MB,
temp_buffers 256 MB and work_mem 128 MB unless specified. The disposable
servers disabled fsync, autovacuum and JIT. Populate one database,
stop it, and start identical copies on separate Unix sockets. Use a
Python interpreter in the same PID namespace as PostgreSQL for affinity.

Run from this directory with `PGUSER` and `PGDATABASE` set. The setup
command runs on the first server before cloning. Set `resources` to
the loader resource directory and `a` and `b` to the socket directories.

```sh
python3 setup.py "$resources/database_init.sql" | psql -X -v ON_ERROR_STOP=1 -h "$a"
# After cloning and starting the servers
psql -XqAt -v ON_ERROR_STOP=1 -h "$b" -f plans.sql
python3 bench.py "$a" "$b" --cpu 4 --pairs 25 --queries \
  pairs loader fresh fresh_loader delta delta_loader pairs:4 loader:4 pairs:16 pairs:64 \
  centres coord bbox pt mids scratch
python3 bench.py "$b" "$a" --cpu 7 --pairs 35 --layout arrow --queries \
  loader fresh_loader delta_loader pairs:16 centres scratch bbox coord pt
python3 load.py "$a" "$b" --pairs 17
python3 load.py "$a" "$b" --pairs 17 --no-nestloop
python3 load.py "$a" "$b" --pairs 17 --memory 4
python3 load.py "$a" "$b" --pairs 17 --memory 4 --no-nestloop
python3 update.py "$a" "$b" "$resources/update_apply.sql" --pairs 11
python3 update.py "$b" "$b" "$resources/update_apply.sql" --pairs 11 --materialize --no-nestloop
driver=../2026-12-12-aggregate-kernels/bench.py
python3 "$driver" "$a" "$b" --cpu 5 --pairs 31 --modes auto
python3 "$driver" "$a" "$b" --cpu 6 --pairs 31 --modes auto --layout arrow
python3 "$driver" "$a" "$b" --cpu 4 --pairs 31 --modes force --rows 50000
```

Both sessions run two warmups and alternate execution order. The
SELECT drivers pin both backends to the same logical CPU with parallel
workers disabled. CTAS and UPDATE allow parallel planning and run
unpinned. The scripts measure server execution via EXPLAIN ANALYZE
with node timing off. They compare sorted results including duplicates
and preserve order inside arrays. All 25,713 way and cell pairs and
12,710 assignment arrays matched native execution. The synthetic
controls in [controls.sql](controls.sql) use 2,048 rectangles with 16
probes per rectangle. The early `edge` trial used two instead.

[spatial.csv](spatial.csv) records spatial comparisons and plan nodes.
[loader.csv](loader.csv) covers writes and setting changes.
[trials.csv](trials.csv) includes rejected variants and intermediate
controls. [controls.csv](controls.csv) covers all final general queries
and rechecks. Each row preserves server order. In every CSV with a
`reduction_pct` column, positive numbers mean the second server took
less time. Reverse tests list the newer build first. Times and empirical
10th and 90th percentiles are in milliseconds.
