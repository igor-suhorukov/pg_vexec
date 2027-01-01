# pg_vexec benchmarks

The [benchmark totals](../../README.md#benchmark-totals) compare ordinary
PostgreSQL execution (`vexec.mode = off`) with cost-based batch execution
(`auto`). Some queries get slower even when the total improves. The
[comparison between builds](#changes-since-052b71a) keeps `auto` enabled
and measures the effect of changes to pg_vexec.

- **SQL analytics** · [TPC-DS and TPC-H](#tpc-ds-and-tpc-h) · [CH-benCHmark](#ch-benchmark) · [Join Order Benchmark](#join-order-benchmark) · [Star Schema Benchmark](#star-schema-benchmark) · [H2O.ai](#h2oai-database-like-ops)
- **Parquet** · [ClickBench](#clickbench-on-parquet) · [NYC Taxi](#nyc-taxi)
- **Spatial and time series** · [SpatialBench](#apache-sedona-spatialbench) · [TSBS](#time-series-benchmark-suite) · [BerlinMOD/R](2026-12-15-berlinmod-executor/README.md)
- **Methods and checks** · [Benchmark setup](#benchmark-setup) · [Regression tests](#regression-tests) · [Selected queries and tests](#selected-queries-and-tests)

## Benchmark setup

The [December 22 measurements](2026-12-22-readme.csv) give times in
milliseconds, excluding warmups. Each numbered column is one run.
For ClickBench and BerlinMOD/R, sum each column before taking the median.
For JOB, SpatialBench and NYC Taxi, take each query's median first, then
sum those medians. The regression rows already cover whole suites.

- Local runs used PostgreSQL 19 and an AMD Ryzen 9 9955HX3D. The December
  22 single-server runs used PostgreSQL `29552d60514` and pg_vexec `eb5709b`.
  The PostGIS rerun used `3c8aebe`, which includes the [planner changes for
  typed inserts and subdivision](#postgis-single-row-inserts-and-subdivision).
  The PostgreSQL regression archive labels the `eb5709b` extension code
  `c7a7fed`. The TSBS run used pg_vexec `27f309f`.
- The December 22 TPC totals sum one timed sweep per mode on the project's
  Apache Cloudberry port with ORCA, a coordinator, four segments and heap
  tables. That run used pg_vexec `eb5709b` on PostgreSQL `64306823bd3`. All 121 answers
  in both modes matched DuckDB 1.5.5. [TPC runner](../../test/tpc/run.sh)
- PostgreSQL reports median suite wall time over three runs per mode after
  a warmup. The [December 22 archive](2026-12-22-route-minimum/measurements.zip)
  records `wall_s` for server `p1` in `opt/guards/released/pg.csv`.
  MobilityDB reports one full suite wall time per mode from the
  [December 15 run](2026-12-15-mobilitydb-local/README.md#release-regression-checks).
- PostGIS reports median wall time for all 139 checks over six rounds
  after a warmup. Each round used a different order for stock PostgreSQL,
  `off` and `auto`. Both pg_vexec modes ran on the same server. `auto`
  was faster in all six rounds. The three output differences in
  `auto` were limited to scan names in `EXPLAIN`.
- BerlinMOD/R uses all 17 range queries with the local indexed fixture of
  154 trips and five vehicles. The run derives query parameters from those
  trips and uses the array form of MobilityDB's `minDistance` for Q5.
  Totals are medians from five timed sweeps per mode after a warmup, with
  128 MB `work_mem`. The result rows matched in both modes. [Fixture loader](2026-12-15-berlinmod-executor/load-berlin.sql) · [BerlinMOD/R queries](https://github.com/MobilityDB/MobilityDB-BerlinMOD/blob/master/BerlinMOD/berlinmod_r_queries.sql)
- ClickBench used the same warm 10-million-row Parquet file and 16 physical
  cores for both engines. PostgreSQL used `ANALYZE hits`, Arrow batches,
  64 MB `work_mem`, `parallel_workers=16`, `vexec.pool_workers=16` and
  `vexec.enable_agg_split=off`. PostgreSQL planned 16 workers for 35 queries
  in `off`. In `auto`, 41 queries launched 16 workers each and Q01 and Q07
  used Parquet metadata. A [separate check with deterministic tie breakers](2026-12-21-topgroups/bench.py)
  matched all 43 PostgreSQL answers between `off` and `auto`.
- ClickHouse Local used `File(Parquet)` with `max_threads=16`. Each engine
  used its local client timer and SQL dialect. Totals use one warm `off`
  sweep and the median of five warm sweeps each for `auto` and ClickHouse.
  [Parquet fixture and SQL](2026-12-14-clickbench-parquet/README.md#reproduction)

## Changes since `052b71a`

The December 21
[comparison between commits](https://github.com/igor-suhorukov/pg_vexec/compare/052b71a4d454677c3db96f59df0dc55bfda1ccee...50d7c8c0bfc4f569dacc9689833955071146468d)
below keeps `auto` enabled on both builds. Each workload used identical
inputs and the same PostgreSQL 19 `REL_19_STABLE` revision (`29552d60514`).

| Workload | `052b71a` auto | `50d7c8c` auto | Time saved |
| --- | ---: | ---: | ---: |
| JOB, all 113 queries | 90.209 s | 56.340 s | **37.5%** |
| ClickBench on Parquet, all 43 queries | 2.156 s | 2.055 s | **4.7%** |
| Indexed ASOF, 1 million shuffled trades and 200,000 quotes | 252.348 ms | 30.019 ms | **88.1%** |

The [ASOF test](2026-12-21-readme/asof.csv) enabled the
opt-in `vexec.enable_asof_join` on both builds. The [test harness](2026-12-21-asof/compare.py)
checked the full result against PostgreSQL and timed 20 alternating pairs
after two warmups. The ASOF row reports median server execution times on
one CPU with temporary tables, 8 MB `temp_buffers` and 32 MB `work_mem`.

## TPC-DS and TPC-H

The [README totals](../../README.md#benchmark-totals) use PostgreSQL 19.0's
native planner. The x86-64 run used pg_vexec `67f0456`. The
[TPC generator](../../test/tpc/tpc.py) supplied the SF1 data, original SQL
and DuckDB reference answers. Each query ran once per mode, alternating
which mode ran first. Totals sum the times reported by `psql`. Both modes
used 64 MB `work_mem`, JIT off and no parallel query workers.

| Suite | Setup for both modes | x86-64 statement timeout |
| --- | --- | ---: |
| TPC-DS | Unindexed heap tables, `enable_nestloop = off` | 210 s |
| TPC-H | Heap tables with three B-tree indexes, `enable_nestloop = on` | 180 s |

TPC-H used indexes on `lineitem (l_partkey, l_suppkey) INCLUDE (l_quantity, l_shipdate)`,
`lineitem (l_orderkey, l_suppkey)` and `partsupp (ps_partkey)`.

The [earlier unindexed run](2027-01-01-tpc-sf1.csv) used the default join
settings. Six queries timed out in `off` at 120 seconds. The
[full-suite run](2027-01-01-tpc-sf1-complete.csv) reran every query in both
modes with the settings above.

The [ARM64 run](2027-01-01-tpc-sf1-qemu-arm64.csv) used QEMU 10.0.2 on
x86-64 and the local ARM64 image `pg-vexec:probe-arm64-c16f4de` (image ID
`780dcddcfaf9`). PostgreSQL preloaded pg_vexec. Each session set
`vexec.orca = off` and verified it alongside `vexec.mode` before timing
the query. Eight clients ran query pairs concurrently on one server with
4 GB of shared buffers and no statement timeout. The totals sum individual
query times, so they include time spent sharing the host.

| QEMU ARM64, SF1 | Completed pairs | pg_vexec off | pg_vexec auto | Speedup |
| --- | ---: | ---: | ---: | ---: |
| TPC-DS | 99/99 | 5,116.739 s | 408.173 s | **12.54×** |
| TPC-H | 22/22 | 199.251 s | 72.135 s | **2.76×** |

All 242 results matched the DuckDB reference answers. TPC-DS Q1 accounted
for 50.8% of the suite's `off` time under QEMU. It took 2,597.324 s in
`off` and 1.046 s in `auto`.

## ClickBench on Parquet

On a warm 10-million-row Parquet file, PostgreSQL with pg_vexec in `auto`
ran all 43 queries in **2.133 s**. ClickHouse Local took **2.602 s** on
the same file, a **1.22×** speedup with 16 physical cores available to
each engine. See the [benchmark setup](#benchmark-setup) for worker
counts, client timers and the number of runs.

Both PostgreSQL modes used the same `vexec_parquet` table. The speedup
over `off` includes changes in parallel worker selection and the use of
Parquet metadata.

In the [December 21 comparison](#changes-since-052b71a), [exact count pruning](2026-12-21-topgroups/README.md)
let workers skip groups that could no longer reach the top ten. On Q19,
the new plan discarded 5.14 million partial groups. Median client time
fell from 109.10 ms to 92.97 ms. Some queries took longer, including Q37
(27.47 ms to 29.54 ms).
[ClickBench timings and PostgreSQL answer hashes](2026-12-21-readme/clickbench.csv)

## CH-benCHmark

CH-benCHmark ran on a single PostgreSQL 19 `REL_19_STABLE` server using
BenchBase's ten-warehouse heap fixture, 128 MB `work_mem`, and up to three
workers per Gather. The total sums median server execution times from
three timed pairs per query after a warmup pair. All 22 answers matched.

<details>
<summary>CH-benCHmark per-query timings</summary>

| Query | pg_vexec off (ms) | pg_vexec auto (ms) | Speedup |
| --- | ---: | ---: | ---: |
| Q1 | 68.340 | 36.577 | 1.87× |
| Q2 | 231.664 | 174.262 | 1.33× |
| Q3 | 99.130 | 65.236 | 1.52× |
| Q4 | 456.023 | 433.865 | 1.05× |
| Q5 | 199.222 | 196.201 | 1.02× |
| Q6 | 28.646 | 22.150 | 1.29× |
| Q7 | 85.689 | 81.207 | 1.06× |
| Q8 | 111.316 | 99.151 | 1.12× |
| Q9 | 44.812 | 30.892 | 1.45× |
| Q10 | 1,872.778 | 1,726.855 | 1.08× |
| Q11 | 64.713 | 33.875 | 1.91× |
| Q12 | 28.850 | 21.133 | 1.37× |
| Q13 | 79.567 | 61.156 | 1.30× |
| Q14 | 27.393 | 22.239 | 1.23× |
| Q15 | 513.924 | 398.733 | 1.29× |
| Q16 | 753.680 | 744.981 | 1.01× |
| Q17 | 169.119 | 103.915 | 1.63× |
| Q18 | 559.811 | 571.249 | 0.98× |
| Q19 | 93.604 | 32.821 | 2.85× |
| Q20 | 52.866 | 39.039 | 1.35× |
| Q21 | 501.169 | 499.315 | 1.00× |
| Q22 | 38.806 | 36.201 | 1.07× |
| **Total** | **6,081.122** | **5,431.053** | **1.12×** |

</details>

The OFF/AUTO sweep used pg_vexec `e3067e1` in AUTO. A follow-up on
`62c3d87` retained all 22 plan shapes and matching answers.
[CH-benCHmark measurements](2026-12-18-chbenchmark-optimizations/02-shared-input.md#ch-benchmark-timings) ·
[Regression follow-up](2026-12-18-chbenchmark-optimizations/04-shared-input-regressions.md)

## Join Order Benchmark

Join Order Benchmark (JOB) ran all 113 original queries on the May 2013
IMDb snapshot, with 74,190,187 rows across 21 heap tables and all 44 standard
indexes. Both modes used the same analyzed database, 128 MB
`work_mem`, 2 GB `shared_buffers`, JIT off and up to three workers per Gather.
The December 22 run kept one connection per query and mode for a warmup
and three timed executions, alternating which mode ran first. This lets
the planner [reuse join statistics](2026-12-22-bridge-feedback/README.md)
on repeated executions. All 113 answers matched the
[DuckDB-verified reference](2026-12-18-job-regression-fixes/03-off-auto-measurements.tar.gz)
before and after timing. Totals sum median server execution times.

The `off` baseline is sensitive to the join plan. On December 22, queries
26a and 26c together took 32.977 s in `off` and 0.862 s in `auto`. On 26c,
the `off` plan made 41.1 million lookups on `keyword_pkey`, compared with
1.1 million on December 21. The rerun used freshly analyzed tables and
`effective_cache_size=30GB` in both modes. The earlier run used 4 GB.

In the [comparison between builds](#changes-since-052b71a), queries
20a–20c and 26a–26c accounted for 33.18 s of the 33.87 s saved in `auto`. On 26a, `052b71a` made 12.7 million index lookups on `keyword`.
The [new join plan](2026-12-21-single-node/README.md#reduce-a-filtered-bridge-to-matching-keys)
finds the matching keywords once and joins on 21,046 distinct movie IDs.
Median execution time fell from 7,886 ms to 123 ms. The largest saving
was on 26c, which went from 25.425 s to 0.782 s.

<details>
<summary>Join Order Benchmark per-query timings on December 21 (<code>50d7c8c</code>)</summary>

| Query | pg_vexec off (ms) | pg_vexec auto (ms) | Speedup |
| --- | ---: | ---: | ---: |
| 1a | 16.080 | 9.150 | 1.76× |
| 1b | 14.584 | 7.904 | 1.85× |
| 1c | 15.964 | 8.766 | 1.82× |
| 1d | 14.816 | 7.567 | 1.96× |
| 2a | 160.647 | 157.853 | 1.02× |
| 2b | 159.519 | 165.666 | 0.96× |
| 2c | 153.434 | 154.747 | 0.99× |
| 2d | 214.254 | 220.466 | 0.97× |
| 3a | 53.469 | 45.945 | 1.16× |
| 3b | 37.412 | 34.979 | 1.07× |
| 3c | 99.586 | 97.406 | 1.02× |
| 4a | 37.484 | 34.833 | 1.08× |
| 4b | 26.781 | 12.910 | 2.07× |
| 4c | 33.743 | 31.616 | 1.07× |
| 5a | 32.247 | 20.705 | 1.56× |
| 5b | 29.785 | 20.495 | 1.45× |
| 5c | 40.795 | 20.188 | 2.02× |
| 6a | 4.103 | 3.395 | 1.21× |
| 6b | 70.049 | 66.857 | 1.05× |
| 6c | 2.686 | 2.029 | 1.32× |
| 6d | 1,726.451 | 1,813.338 | 0.95× |
| 6e | 4.852 | 4.010 | 1.21× |
| 6f | 1,733.116 | 1,773.855 | 0.98× |
| 7a | 358.377 | 384.712 | 0.93× |
| 7b | 107.388 | 109.853 | 0.98× |
| 7c | 982.215 | 333.544 | 2.94× |
| 8a | 231.894 | 251.134 | 0.92× |
| 8b | 40.435 | 30.987 | 1.30× |
| 8c | 1,075.829 | 889.931 | 1.21× |
| 8d | 356.242 | 357.676 | 1.00× |
| 9a | 68.237 | 51.901 | 1.31× |
| 9b | 301.243 | 288.962 | 1.04× |
| 9c | 110.775 | 97.057 | 1.14× |
| 9d | 842.009 | 820.888 | 1.03× |
| 10a | 88.876 | 77.966 | 1.14× |
| 10b | 60.538 | 46.505 | 1.30× |
| 10c | 1,877.700 | 1,831.836 | 1.03× |
| 11a | 26.350 | 26.965 | 0.98× |
| 11b | 12.462 | 15.778 | 0.79× |
| 11c | 64.277 | 63.555 | 1.01× |
| 11d | 58.703 | 59.546 | 0.99× |
| 12a | 64.388 | 58.235 | 1.11× |
| 12b | 20.606 | 11.462 | 1.80× |
| 12c | 198.636 | 197.396 | 1.01× |
| 13a | 451.086 | 416.062 | 1.08× |
| 13b | 196.632 | 193.491 | 1.02× |
| 13c | 185.787 | 178.575 | 1.04× |
| 13d | 613.720 | 606.307 | 1.01× |
| 14a | 148.994 | 147.121 | 1.01× |
| 14b | 63.975 | 57.346 | 1.12× |
| 14c | 243.128 | 247.322 | 0.98× |
| 15a | 75.096 | 71.553 | 1.05× |
| 15b | 11.608 | 12.335 | 0.94× |
| 15c | 182.915 | 184.926 | 0.99× |
| 15d | 195.357 | 194.520 | 1.00× |
| 16a | 97.361 | 99.668 | 0.98× |
| 16b | 5,993.160 | 5,976.905 | 1.00× |
| 16c | 545.474 | 573.750 | 0.95× |
| 16d | 436.648 | 438.273 | 1.00× |
| 17a | 3,959.261 | 3,954.009 | 1.00× |
| 17b | 2,688.813 | 2,467.738 | 1.09× |
| 17c | 2,399.021 | 2,638.147 | 0.91× |
| 17d | 2,743.932 | 2,388.120 | 1.15× |
| 17e | 3,824.440 | 3,908.758 | 0.98× |
| 17f | 3,749.252 | 3,731.564 | 1.00× |
| 18a | 1,356.601 | 1,293.726 | 1.05× |
| 18b | 61.711 | 56.327 | 1.10× |
| 18c | 1,567.832 | 1,585.019 | 0.99× |
| 19a | 78.612 | 63.115 | 1.25× |
| 19b | 43.393 | 42.637 | 1.02× |
| 19c | 743.825 | 669.865 | 1.11× |
| 19d | 1,548.675 | 1,727.199 | 0.90× |
| 20a | 837.447 | 563.219 | 1.49× |
| 20b | 698.490 | 387.496 | 1.80× |
| 20c | 388.660 | 230.065 | 1.69× |
| 21a | 22.481 | 22.885 | 0.98× |
| 21b | 20.328 | 21.458 | 0.95× |
| 21c | 22.789 | 21.672 | 1.05× |
| 22a | 160.891 | 157.562 | 1.02× |
| 22b | 107.343 | 100.299 | 1.07× |
| 22c | 558.673 | 560.004 | 1.00× |
| 22d | 306.003 | 301.968 | 1.01× |
| 23a | 60.533 | 105.822 | 0.57× |
| 23b | 19.304 | 17.564 | 1.10× |
| 23c | 80.432 | 61.593 | 1.31× |
| 24a | 156.176 | 155.107 | 1.01× |
| 24b | 8.788 | 9.181 | 0.96× |
| 25a | 686.007 | 694.569 | 0.99× |
| 25b | 72.698 | 73.716 | 0.99× |
| 25c | 2,298.311 | 2,324.602 | 0.99× |
| 26a | 615.804 | 122.608 | 5.02× |
| 26b | 81.667 | 38.716 | 2.11× |
| 26c | 2,322.651 | 782.272 | 2.97× |
| 27a | 7.621 | 7.680 | 0.99× |
| 27b | 3.552 | 3.465 | 1.03× |
| 27c | 11.217 | 11.357 | 0.99× |
| 28a | 288.160 | 295.972 | 0.97× |
| 28b | 174.991 | 171.367 | 1.02× |
| 28c | 623.370 | 351.133 | 1.78× |
| 29a | 8.888 | 26.710 | 0.33× |
| 29b | 8.663 | 7.235 | 1.20× |
| 29c | 113.564 | 427.994 | 0.27× |
| 30a | 495.750 | 851.548 | 0.58× |
| 30b | 111.530 | 106.044 | 1.05× |
| 30c | 983.428 | 1,724.061 | 0.57× |
| 31a | 400.248 | 401.685 | 1.00× |
| 31b | 106.158 | 46.787 | 2.27× |
| 31c | 405.686 | 402.600 | 1.01× |
| 32a | 3.105 | 2.113 | 1.47× |
| 32b | 52.485 | 53.017 | 0.99× |
| 33a | 11.232 | 10.488 | 1.07× |
| 33b | 8.682 | 8.450 | 1.03× |
| 33c | 34.317 | 32.892 | 1.04× |
| **Total** | **59,213.469** | **56,339.923** | **1.05×** |

</details>

[JOB timings and answer hashes](2026-12-21-readme/job.csv) ·
[Streaming index driver study](2026-12-18-job-optimizations/01-streaming-index-driver.md) ·
[Indexed runtime-filter cost study](2026-12-18-job-optimizations/02-indexed-runtime-filter-credit.md) ·
[Parallel runtime-filter fix](2026-12-18-job-regression-fixes/01-partial-star-probes.md) ·
[GEQO filter credit fix](2026-12-18-job-regression-fixes/02-graded-geqo-filter-credit.md)

## NYC Taxi

NYC Taxi ran all four queries on the twelve original 2024 yellow-taxi
Parquet files, containing 41,169,720 rows. Both modes used the same
`vexec_parquet` table and 16 physical cores. The total sums median client
times from five alternating pairs per query after a warmup pair. All
results matched the [December 18 reference](2026-12-18-nyc-taxi/direct-parquet-current.md)
with a tolerance of `1e-10` for Q2 averages. Q3 and Q4 ran serially in
`off`. In `auto` they launched 15 workers and reused cached pickup years.

The [paired local follow-up](2026-12-22-nyc-taxi/README.md) compares two
release builds in auto mode. Repeated queries fell from 214.811 to 121.559 ms
with 15 local workers and from 1,778.282 to 836.301 ms with workers disabled.
It also reports first-use costs for the year projection.

## MobilityDB on one server

The [paired trajectory experiments](2026-12-22-mobilitydb/README.md)
cover MobilityDB 1.3.3 and 1.4. They separate the grouped route minimum
from the 1.4 array distance API, compare time-window and proximity joins,
and measure repeated speed and length inputs in native and vector aggregates.

## Apache Sedona SpatialBench

The [single-server spatial join experiments](2026-12-22-spatial-local/README.md)
measure direct GeoParquet left joins, pruning with a runtime window
and two consecutive point-in-polygon joins. They include a separate
control with GiST indexes on the trips.

Apache Sedona SpatialBench v0.1.0 SF1 ran on PostgreSQL 19 `REL_19_STABLE`
with PostGIS 3.7.0, 128 MB `work_mem`, and up to eight parallel workers
total and per Gather. Both modes used the same SQL and indexes. Indexed
joins used shared heap tables. Totals sum per-query median client times
after one warmup and three timed runs per query, with two timed runs for
Q10 and Q11. All 48 query and configuration results matched the published
SF1 answers after normalization.

In `auto`, Q1 and Q3 prune GeoParquet groups before the exact distance
filter. Q5 distributes point collection across workers, and Q7 computes
planar point-pair lengths in the batch. Q10 prepares polygons from the
detoasted GiST key. Q10 and Q11 traverse the prepared edge ranges
iteratively. The inline Q11 query uses one parallel hash join for the
two indexed memberships. Q12 uses a cell-bounded nearest-neighbor search.

<details>
<summary>Apache Sedona SpatialBench SF1 per-query timings on December 16</summary>

| Query | Heap off (ms) | Heap auto (ms) | GeoParquet off (ms) | GeoParquet auto (ms) |
| --- | ---: | ---: | ---: | ---: |
| Q1 | 121.516 | 120.692 | 285.037 | 34.649 |
| Q2 | 89.883 | 90.623 | 238.561 | 238.301 |
| Q3 | 148.331 | 144.941 | 314.578 | 26.089 |
| Q4 | 185.813 | 179.128 | 340.032 | 193.600 |
| Q5 | 3,428.080 | 1,000.848 | 3,573.111 | 1,080.448 |
| Q6 | 129.873 | 130.216 | 346.158 | 348.940 |
| Q7 | 188.935 | 189.688 | 375.063 | 190.801 |
| Q8 | 47.064 | 37.237 | 74.779 | 66.802 |
| Q9 | 27.999 | 27.682 | 46.004 | 45.423 |
| Q10 | 5,463.448 | 1,602.725 | 8,792.047 | 1,806.398 |
| Q11 | 10,737.779 | 3,244.314 | 17,187.123 | 3,757.760 |
| Q12 | 449.762 | 182.870 | 498.768 | 233.407 |
| **Total** | 21,018.482 | 6,950.964 | 32,071.261 | 8,022.618 |

</details>

The [SF1 measurement archive](2026-12-16-spatialbench-containment/sf1-measurements.tar.gz) includes
the SQL, plans, raw timings, and answer checks. The
[prepared containment study](2026-12-16-spatialbench-containment/edge-tree.md),
[Q7 point-pair study](2026-12-16-spatialbench-followup/q7-point-pair.md),
and [inline Q11 study](2026-12-16-spatialbench-followup/q11-inline.md)
report the paired optimization measurements. The
[earlier distance pruning](2026-12-15-spatialbench-local-tuning/q1-q3-distance-pruning.md),
[partial collection](2026-12-15-spatialbench-local-tuning/q5-partial-collect.md),
[runtime key](2026-12-15-spatialbench-local-tuning/q10-detoasted-key.md),
[single-row batching](2026-12-15-spatialbench-local-tuning/q11-single-row-batches.md),
and [direct probe studies](2026-12-15-spatialbench-local-tuning/q11-direct-probe.md)
include their paired query measurements. The [earlier fixture run](2026-12-15-spatialbench-off-auto/measurements-current.zip)
and [planner experiments](2026-12-15-spatialbench-planning/README.md)
record the initial plans and inputs. The [run on `76d7656`](2026-12-15-spatialbench-off-auto/measurements.zip)
includes the explicit zone-driven Q11 variant.

In a separate alternating comparison on the shared GeoParquet files,
pg_vexec `auto` completed SF1 in 8.082 s and SedonaDB 0.5.0 in
9.352 s. The [engine comparison](2026-12-16-spatialbench-containment/sedonadb-comparison.md)
includes all per-query timings and plans.

An earlier SedonaDB run completed SF1 in 14.138 s on the published Parquet input.

## Time Series Benchmark Suite

TSBS used 2,854,853,834 rows across 12 measurement tables on one
PostgreSQL 19 server with up to seven workers per Gather.
The complete query matrix covers 16 DevOps cases, 13 IoT cases and 16
CPU-only cases. DevOps loads all nine measurement tables. Its queries
use the same 16 templates as CPU-only on a separate dataset. The DevOps
and IoT subtotal counts each template once. Totals sum median server
times from four timed pairs per case after one warmup pair. All 180
timed pairs passed the answer checks, including eight pairs checked
with a tolerance for floating-point averages.
[All 45 TSBS results, plans and answer checks](2026-12-18-tsbs-complete/README.md)

## Star Schema Benchmark

The Star Schema Benchmark totals sum the median execution times per query
over seven paired runs on one PostgreSQL 19 server with heap tables. All 13
answers matched in both modes. [Single-node SSB measurements](2026-12-15-single-node-ssb/README.md#pg_vexec-off-versus-auto)

## H2O.ai Database-like Ops

H2O.ai ran on PostgreSQL 19 `REL_19_STABLE` with shuffled and key-sorted
heap tables. Totals sum the median server execution times from six paired
runs per case. All 48 result checks matched. In `auto`, J1–J4 used direct
heap-slot probes in both layouts and J5 used PostgreSQL Hash Join.
[H2O.ai per-query timings, plans, and regression checks](2026-12-15-h2o-db-benchmark/join-followup.md#full-h2oai-and-release-checks)

## Regression tests

The regression rows report elapsed time. In `auto`, output differed from
upstream expectations in 31 PostgreSQL, 3 PostGIS, and 1 MobilityDB test
files. In a [separate comparison of `17072ca` and `b623d60`](2026-12-21-topgroups/README.md#regression-comparisons),
PostgreSQL and PostGIS produced identical output across builds. In `auto`,
the median change in wall time was +0.10% for PostgreSQL (seven pairs)
and −0.81% for PostGIS (three pairs). These samples are too small to
resolve changes below 1% reliably.

### PostGIS single-row inserts and subdivision

The [December 22 paired timings](2026-12-22-postgis.csv) compare `eb5709b`
with `3c8aebe` on PostgreSQL 19 and PostGIS 3.7.0. The two
core tests ran on one CPU with a warmup and alternating execution order.
Neither test showed a clear speedup in 12 pairs with `auto`.

| Core test | Median before | Median after |
| --- | ---: | ---: |
| `typmod` | 580.5 ms | 581.5 ms |
| `subdivide` | 1,235.5 ms | 1,238.5 ms |

Each SPI sample timed 20,000 dynamic SQL statements in PL/pgSQL, including
planning and execution. The CSV gives microseconds per statement. Across
16 pairs, the median reduction was 4.3% for `ST_Subdivide(g)` on a table
holding one two-point line and 1.0% for inserting a line into a
`geometry(Point,4326)` column and catching the type error. The upstream
subdivision test spends most of its time in the native PostGIS function
on a large polygon.

The [spatial join checks](2026-12-22-spatial-local/README.md) kept the same
plan shapes, result rows and GeoParquet pruning counts across builds.
The three-region join skipped 88 of 92 row groups. Its median went from
40.17 to 41.71 ms in eight pairs with eight CPUs available and from
40.04 to 39.01 ms in 40 pairs with 16 CPUs available. Both builds used
a serial join. The timings show no consistent change in join speed.

## Selected queries and tests

These examples come from the December 15–21 runs. The December 22
[timings](2026-12-22-readme.csv) cover the refreshed totals.

| Query or test | pg_vexec off | pg_vexec auto | Speedup |
| --- | ---: | ---: | ---: |
| TPC-DS Q88 | 1,138 ms | 134 ms | 8.49× |
| TPC-H Q17 | 870 ms | 120 ms | 7.25× |
| PostgreSQL `select_parallel`, one sweep | 326 ms | 301 ms | 1.08× |
| PostGIS `computed_columns` | 213 ms | 168 ms | 1.27× |
| MobilityDB `079_tgeo_deprecated_tbl` | 210.70 s | 33.49 s | 6.29× |
| BerlinMOD/R Q4, vehicles passing query points | 320.31 ms | 38.00 ms | 8.43× |
| BerlinMOD/R Q17, most-visited query points | 322.82 ms | 39.88 ms | 8.10× |
| ClickBench Q21, count rows matching a URL substring | 1,528.99 ms | 63.34 ms | 24.14× |
| ClickBench Q24, wide Parquet top 10 | 1,515.40 ms | 113.86 ms | 13.31× |
| ClickBench Q27, first 10 nonempty search phrases by time | 1,528.42 ms | 16.73 ms | 91.36× |
| TSBS DevOps, hourly averages of ten CPU metrics per host | 3,563.85 ms | 569.14 ms | 6.26× |
| TSBS DevOps, high CPU usage across all hosts | 460.52 ms | 301.20 ms | 1.53× |
| TSBS IoT, average daily driving time | 61,824.09 ms | 9,177.18 ms | 6.74× |
| TSBS IoT, long driving sessions | 4,018.85 ms | 4,331.38 ms | 0.93× |
| TSBS IoT, latest truck locations | 16.25 ms | 8.20 ms | 1.98× |

ClickHouse Local 26.9.13.15 took 126 ms on Q21, 158 ms on Q24 and
44 ms on Q27. Results matched on Q21 and Q27, and the ordered
`WatchID` values matched on Q24.
