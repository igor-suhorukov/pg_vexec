# Prune GeoParquet row groups for Q1 and Q3

SpatialBench SF1 Q1 and Q3 use `ST_DWithin` on the trip pickup point.
The baseline scans six million trip rows in both queries. The local
SedonaDB profile applies spatial row-group pruning and passes about
131,000 trips to the exact predicate.

The pg_vexec Parquet source now recognizes constant planar distance
filters on a typed XY point column. It expands the bounds of a literal
point or axis-aligned rectangle and discards disjoint row groups after
validating their WKB. A completed native sequential scan can record
that validation, so a query that initially chooses a PostgreSQL scan
can use pruning on a later execution. The original PostGIS predicate
still decides every surviving row. The benchmark SQL and server settings
are the same in both arms.

| Query and input | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Q1, heap | 125.161 ms | 123.294 ms | −0.91% |
| Q1, GeoParquet | 286.914 ms | 30.801 ms | −89.26% |
| Q3, heap | 150.381 ms | 151.473 ms | +0.72% |
| Q3, GeoParquet | 321.469 ms | 24.920 ms | −92.28% |

Five alternating pairs used the original queries in `auto` and
`EXPLAIN ANALYZE` with per-node timing disabled. Warming each arm
allowed it to validate the files before a timed scan. Q1 and the
GeoParquet Q3 answers matched byte for byte. One heap Q3 average
differed in the final decimal place of its printed float. The
ordered group keys, counts and intervals matched exactly.

The candidate exposes about 131,000 trips per query to the exact
filter and returns 94 Q1 rows and 22 Q3 monthly groups. In the cold
screening run, the first GeoParquet Q1 used a native scan and took
285.6 ms. The next two executions used spatial pruning and took
36.7 and 28.8 ms. A separate baseline diagnostic with explicit
bounding-box SQL took 18.4 ms for Q1 and 12.7 ms for Q3, identifying
row-group pruning as the largest opportunity.

The GeoParquet regression cases cover native validation, exact distance
and rectangle boundaries, OR predicates, row-level security, mixed
SRIDs, negative radii, and malformed WKB.

## Full suite

All 48 query and configuration results matched the published SF1
answers after normalization. Totals sum the warm client medians from
the complete run with the existing server configuration.

| Input | Off | Auto |
| --- | ---: | ---: |
| Heap | 37.277 s | 9.639 s |
| GeoParquet | 58.738 s | 12.717 s |

## Regression checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 schedule wall time | −0.52% | −0.23% | +0.35% |
| PostGIS 3.7.0 wall time | −0.15% | −0.33% | +0.86% |
| PostGIS 3.7.0 database active time | −0.31% | −0.15% | +0.96% |
| ClickBench 10M, sum of query medians | | +1.39% | −1.38% |

The standard PostgreSQL and PostGIS schedules used identical core and
PostGIS libraries in both arms. The initial PostGIS series showed
+3.06% wall time in `off` and +19.35% in `force`. A four-pair repeat
on a different CPU set supplied those two columns. The `auto` column
uses the initial series. All 243 PostgreSQL and 137 PostGIS core
outputs matched, and both PostGIS uninstall checks completed.

The final Parquet build passed all 17 Parquet regression tests. The
standard guards also passed 52 pg_vexec tests, 12 metamorphic cases,
and 16 PostGIS pack tests. All 43 ClickBench plans and deterministic
answers matched in both modes.

The baseline is `bb0369f`. The
[raw measurements](q1-q3-distance-pruning-measurements.zip) contain the
screening and paired plans, full-suite plans, answer checks, and
guard timings.
