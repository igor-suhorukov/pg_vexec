# Size row-at-a-time join batches for one row

In SpatialBench SF1 Q11, `VecHashJoin` reads the probe CTE on demand.
The plan probes about three million rows, one at a time. Each row
used to clear buffers sized for an entire batch. Allocating room for
one row uses the existing bounded batch allocator. The join still pulls
each row at the same point in execution. Inputs eligible for read-ahead
continue to use full batches.

| Input | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Heap | 5.829 s | 5.341 s | −6.50% |
| GeoParquet | 7.417 s | 6.752 s | −4.85% |

Three timed pairs followed a warmup. The original indexed Q11 SQL ran
in `auto` with both builds inheriting the same worker settings.
Timings are from `EXPLAIN ANALYZE` with per-node timing disabled.
Both layouts returned the reference count of 176,391. Parallel
CTE membership scans kept the same worker allocation.

An isolated repeat after the other suites finished used the same
three-pair protocol. Heap medians were 6.118 s and 5.818 s, with a
median paired change of −4.90%. GeoParquet medians were 7.229 s and
6.463 s, with a median paired change of −10.55%.

## Full suite

All 48 query and configuration answers matched the published SF1
reference. Timings are sums of warm psql client medians. PostgreSQL 19
and PostGIS 3.7.0 regression checks ran on separate CPU affinity sets
during part of the SpatialBench suite.

| Storage | Off | Auto |
| --- | ---: | ---: |
| Heap | 37.879 s | 9.706 s |
| GeoParquet | 59.428 s | 12.977 s |

## Regression checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 schedule wall time | −8.67% | +0.21% | −1.77% |
| PostGIS 3.7.0 wall time | −1.00% | +0.04% | +0.94% |
| PostGIS 3.7.0 database active time | −0.60% | +0.22% | +1.13% |
| ClickBench 10M, sum of query medians | | −1.15% | +0.41% |

All 243 PostgreSQL and 137 PostGIS core outputs matched, and both
PostGIS uninstall checks completed in every mode. The candidate passed
52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS pack tests.
All 43 ClickBench plans and deterministic answers matched in both modes.

The baseline is `ff3fcc9`. The
[raw measurements](q11-single-row-batches-measurements.zip) contain the
paired plans, full SF1 rerun, answer checks, and regression timings.
