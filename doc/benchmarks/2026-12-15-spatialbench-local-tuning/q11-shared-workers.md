# Share parallel workers between materialized CTE inputs

SpatialBench SF1 Q11 spends most of its time in two spatial membership
scans. In the local PostgreSQL plan each scan probes a trip GiST index for
156,095 zones and emits roughly three million memberships. The VecHashJoin
reads a probe row before building its hash table. That read starts the
probe CTE's Gather with eight workers. Its workers retain their slots while
the build CTE starts and the build runs on the leader.
[PostgreSQL's hash-join startup](https://github.com/postgres/postgres/blob/REL_19_STABLE/src/backend/executor/nodeHashjoin.c)

SedonaDB 0.5.0 completed the same Q11 on the prepared GeoParquet files in
2.728 s. Its captured plan reads the trip input once and carries each row
from the pickup join into the dropoff join. The spatial operator builds a
packed Hilbert R-tree over conservative boxes and refines candidate pairs
with the exact predicate. Q10 used the same operator for its left join and
took 1.307 s, compared with 8.543 s in the pg_vexec GeoParquet run. The
`algorithm_catalog` entries for SedonaDB's index builder and for pg_vexec's
spatial join describe those execution paths. The measured PostgreSQL patch
addresses the worker bottleneck in the current Q11 plan.
[SedonaDB 0.5.0 spatial index builder](https://github.com/apache/sedona-db/blob/apache-sedona-db-0.5.0/rust/sedona-spatial-join/src/index/default_spatial_index_builder.rs)

The executor now limits the probe Gather's request when two fresh Gather
producers would exceed the configured worker budget. It uses their original
requests to divide the budget. The build may use any workers still free
when it starts. Both CTEs are still read in their original order. The
change applies to single-node inner VecHashJoins with two large materialized
CTE scans and with parallel leader participation enabled. The limit lives
in an executor-local plan copy so each execution uses its own settings.

## Measurements

| Q11 input | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Heap | 26.145 s | 12.615 s | −51.86% |
| GeoParquet | 40.990 s | 19.091 s | −53.31% |

Both builds used the same query, data, and inherited worker settings.
Each run matched the published count of 176,391. The baseline launched
zero workers for the build and eight for the probe. The candidate
launched four for each. Three pairs alternated build order after one
warmup per build and input. These times use `EXPLAIN ANALYZE` with
per-node timing disabled. The paired screening build preceded the
parallel-leader guard. The full suite and all regression guards ran on
the final binary.

### Full suite

The final binary reran all 12 SF1 queries. Totals in seconds sum the
per-query median psql client times. Each configuration used one warmup
and three timed runs per query, with two timed runs for Q10 and Q11.
All 48 query and configuration results matched the published answers.

| Input | Previous off | Previous auto | Final off | Final auto |
| --- | ---: | ---: | ---: | ---: |
| Heap | 37.337 s | 36.118 s | 37.025 s | 22.168 s |
| GeoParquet | 56.742 s | 54.886 s | 56.500 s | 32.917 s |

Q11's final client medians in `auto` were 12.125 s on heap and 19.091 s
on GeoParquet. In a separate guard run with leader participation disabled,
the final binary retained both eight-worker requests and returned
176,391.

### Release and ClickBench checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 schedule wall time | +0.38% | −0.71% | +0.31% |
| PostGIS 3.7.0 wall time | +0.37% | +1.58% | +0.17% |
| PostGIS 3.7.0 database active time | +0.28% | +1.01% | −0.05% |
| ClickBench 10M, sum of query medians | | −0.02% | +0.60% |

The PostgreSQL and PostGIS figures are medians of three paired ratios.
All 243 PostgreSQL outputs and all 137 PostGIS core outputs matched
between builds in each mode, including the existing differences from
upstream expected plans. Both PostGIS uninstall checks completed in
every run. The candidate passed 52 pg_vexec installchecks, 12
metamorphic checks, and 16 PostGIS pack installchecks.

In four fresh PostGIS `auto` pairs with the builds swapped, wall time
moved by +0.51% and database active time by +0.12%. Four pairs with the
baseline on both servers moved by −0.14% in wall time and −0.22% in
active time.

The ClickBench comparison used all 43 queries on the same 10 million
Parquet rows, with five timed pairs after one warmup per query and mode.
All plan shapes and all answers matched. Where the original LIMIT
allowed tied rows, separate answer checks added tie-breakers before
comparing results.

## Packed spatial join diagnostic

The current SpatialBoxJoin requires a polygonal typmod for point
containment. A temporary pack build admitted the fixture's more general
`geometry(Geometry,4326)` zones to the box join. The default planner
still selected the parallel GiST loop. Selecting the serial box join in
a separate diagnostic hit a 45 s timeout for the pickup membership
alone. The original GiST path took 5.370 s for that membership and
returned 3,057,046 pairs. This distinguishes the existing single-process
box join from SedonaDB's parallel spatial join over a shared index.

## Reproduction

The [raw measurements](q11-shared-workers-measurements.zip) include the
paired Q11 plans, SedonaDB plans, answer checks, timings, and suite
manifests. Run `python3 report.py .` after extracting the archive.

The baseline is `a4dc4de`. Both builds use PostgreSQL 19
`REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`,
PostGIS 3.7.0, GEOS 3.13.1, and PROJ 9.6.0. The SpatialBench benchmark
runs on CPUs 0–15 on the Ryzen 9 9955HX3D using the existing cluster and
original Q11 SQL. The trial swaps only the library between runs on that
cluster. See the [SF1 fixture](../2026-12-15-spatialbench-off-auto/measurements-current.zip)
and [ClickBench 10M setup](../2026-12-14-clickbench-parquet/README.md#reproduction).
