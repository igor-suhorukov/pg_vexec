# Reject unmatched integer probes before batching

SpatialBench SF1 Q11 joins roughly three million pickup memberships with
three million dropoff memberships. The hash join reads the probe on
demand. The candidate uses its existing direct-address integer table to
reject a slot when every matching build row fails the strict integer
inequality. This skips batch construction for about 2.88 million probe
rows. Surviving slots use the original join path, which preserves
duplicate matches, NULL handling, and on-demand input order.

| Q11 input | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Heap | 5.062 s | 4.804 s | −4.92% |
| GeoParquet | 5.949 s | 6.180 s | −4.02% |

Four alternating pairs used the original indexed Q11 query and the
inherited worker settings. Times are from `EXPLAIN ANALYZE` with per-node
timing disabled. All arms returned 176,391. One slow candidate pair on
both layouts contributes to the difference between the GeoParquet
unpaired medians and the paired ratio. Both layouts kept four workers
per CTE. The regression case checks duplicate keys, NULLs, mixed-width
integers, and both batch formats.

## Full SpatialBench SF1 run

All 48 query and configuration answers matched the published reference
after normalization. Totals sum the full run's warm per-query medians.

| Input | Off | Auto |
| --- | ---: | ---: |
| Heap | 37.715 s | 9.573 s |
| GeoParquet | 58.403 s | 11.170 s |

## Regression checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 schedule wall time | -0.09% | +0.46% | +0.35% |
| PostGIS 3.7.0 wall time | -0.12% | +0.42% | -0.13% |
| PostGIS 3.7.0 database active time | +0.12% | +0.50% | +0.06% |
| ClickBench 10M sum of query medians | | +0.55% | -0.82% |

The PostgreSQL and PostGIS samples are median paired ratios. The
PostgreSQL `auto` repeat swapped build positions and used four pairs.
The PostGIS table uses three pairs from an isolated rerun with swapped
build positions. The archive includes the earlier trials, which ran
alongside other benchmark jobs and showed higher timing variation.

All 243 PostgreSQL and 137 PostGIS core outputs matched by mode, and
both PostGIS uninstall checks completed. The candidate passed 52
pg_vexec tests, 12 metamorphic cases and 16 PostGIS pack tests. All 43
ClickBench queries matched their deterministic answers and plan shapes
in each mode.

The baseline is `e15179a`. Both builds use PostgreSQL 19
`REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e` and
PostGIS 3.7.0. The [raw measurements](q11-direct-probe-measurements.zip)
include paired plans, answers, the full SF1 run and regression timings.
