# Parallelize point collection for Q5 hull area

SpatialBench SF1 Q5 collects six million trip dropoff points by customer
and month, discards groups with five or fewer trips, and ranks the
resulting hulls by area. The previous heap and GeoParquet plans sorted
the join output in parallel and passed all six million rows through
`Gather Merge` to a single PostGIS aggregate.

The PostGIS planner callback replaces the collection inside
`ST_Area(ST_ConvexHull(ST_Collect(point)))` with the array overload of
`ST_Collect` over the built-in `array_agg`. PostGIS 3.7.0's collect final
function already calls that same overload internally. PostgreSQL can
partially aggregate the array, so pg_vexec uses two `VecAgg` stages
with `VecRepartition` between them. The original hull and area functions
still compute the rank. The callback checks the installed PostGIS
routines, execute privileges, and a fixed-SRID XY point typmod.
Ordered, distinct, and filtered collections keep their original plan.

| Input | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Heap | 3.470 s | 1.003 s | −71.09% |
| GeoParquet | 2.977 s | 1.009 s | −65.85% |
| Heap, two-worker diagnostic | 4.431 s | 2.346 s | −46.98% |
| GeoParquet, two-worker diagnostic | 4.867 s | 2.398 s | −50.74% |

Three timed pairs followed a warmup. Each pair used the original SQL
in `auto`, the same data, and `EXPLAIN ANALYZE` with per-node timing
disabled. The main fixture inherited its worker settings. The first
measurement used the screening build with the same rewrite and before
the extra privilege check for `array_agg`. The two-worker diagnostic
and regression runs used the final library. All four paired answer
checks matched byte for byte. Groups containing NULL, empty, duplicate,
and collinear points matched with the rewrite. The edge check also
confirmed that ordered and unconstrained geometry inputs retain their
original expression.

## Regression checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 schedule wall time | −0.59% | −0.55% | −0.73% |
| PostGIS 3.7.0 wall time | +3.97% | +0.60% | −0.74% |
| PostGIS 3.7.0 database active time | +1.95% | +0.73% | −0.82% |
| ClickBench 10M, sum of query medians | | +0.03% | +0.00% |

A separate PostGIS `off` repeat on isolated cores measured −0.75% wall
time and −0.46% database active time across three paired runs.

All 243 PostgreSQL and all 137 PostGIS core output files matched between
builds, and both PostGIS uninstall checks completed in each mode.
The candidate passed 52 module tests, 12 metamorphic cases, and 16
PostGIS pack tests. All 43 ClickBench plans and deterministic answers
matched in both tested modes.

The baseline is `7f8da0b`. Both builds use `REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e` and PostGIS 3.7.0. The
[raw measurements](q5-partial-collect-measurements.zip) contain the
paired plans, answer checks, edge cases, and timing guards.
