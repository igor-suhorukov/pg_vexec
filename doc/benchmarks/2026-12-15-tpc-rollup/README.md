# Distributed ROLLUP on TPC-DS

The algorithm catalog's `pg_vexec.cascade_rollup` and `clickhouse.rollup` entries describe reusing aggregate states when computing shorter grouping prefixes. The TPC-DS Q67 baseline redistributed detail rows for several levels of its eight-key ROLLUP. The pg_vexec cost guard estimated the size of one pass over the fact rows and declined the cascade at scale factor 1 and 64 MiB of `work_mem`. The revised guard also counts the additional prefix levels that can reuse aggregate states when the coordinator can dispatch work to segments. [Planner change](../../../modules/vexec/plan/rollup.c)

## Measurements

The TPC comparisons used baseline `dd4922048434a72cab5e619ab4758fe52e2ca049`, PostgreSQL 19.0 with Cloudberry `05e2ce3b1bb18e5404c047f55f8545e8e9ef148a`, four segments, ORCA, `vexec.mode=auto`, the PostgreSQL batch format, and DuckDB 1.5.5 at scale factor 1. Heap and PAX `porc_vec` were loaded separately. Within each storage format, both builds used the same tables and statistics. The postmasters were restarted to switch binaries and each round alternated which build ran first.

All 22 TPC-H and 99 TPC-DS queries were checked against DuckDB on both builds and storage formats. The timings include planning, execution, and the psql connection. Round zero warmed the fixture and captured an instrumented Q67 plan. Two further rounds ran the complete workloads. Three more rounds repeated the selected queries, including Q67.

| TPC-DS Q67 | Baseline median | Candidate median | Median paired time change |
| --- | ---: | ---: | ---: |
| Heap | 937.2 ms | 755.0 ms | −20.09% |
| PAX `porc_vec` | 920.2 ms | 727.4 ms | −21.35% |

Both Q67 plans went from ten Redistribute Motions to seven. The candidate was faster in all five measured pairs per storage format. The two full paired rounds measured +1.13% for TPC-H and −1.37% for TPC-DS on heap. The PAX totals varied more, with paired changes of +4.89% and +5.95% respectively during overlapping work on the host.

A second PAX run used a fresh fixture with the other suites idle. In three measured pairs the median change was −30.58% for Q67 and −4.16% for the full TPC-DS suite. TPC-H totals varied from −5.84% to +4.68%, with a median of +2.76%. Of the 121 captured textual plans, Q67 was the only one that changed.

## Other experiments

Reducing `gp.optimizer_join_order_threshold` from 10 to 6 during a separate five-pair heap screen reduced the median planning plus execution time of TPC-DS Q64 from 1,310 to 670 ms and Q72 from 924 to 723 ms. Greedy search took 635 ms on Q64 and 2,248 ms on Q72. The trial checked answers against DuckDB for twelve queries. These settings are useful for per-query tuning.

Disabling join filters increased heap execution time by 61% on TPC-H Q09 and 74% on Q17 by the median paired ratio over five runs. The existing filter is important for this workload. Experiments with division-free four-segment routing and avoiding intermediate row arrays on vector Motions produced mixed end-to-end results across four measured pairs on 26 queries.

## Regression coverage

PostgreSQL was built from `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. The paired comparisons covered the 243-test PostgreSQL parallel schedule and PostGIS 3.7.0's 137 core cases plus two uninstall checks. Both ran in `off`, `auto`, and `force`, with one warmup and four measured pairs per mode. The PostgreSQL force follow-up reversed the starting build order and used six measured pairs. Every baseline and candidate output file matched within the corresponding mode. The candidate also passed 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS integration tests.

| Suite | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL wall time | −0.08% | +0.16% | +1.33%, then +0.15% in the repeat |
| PostGIS wall time | +0.64% | +0.35% | −0.60% |
| PostGIS database active time | +0.65% | +0.18% | −0.90% |

The values are medians of paired time changes. PostgreSQL and PostGIS timings overlapped on separate CPU sets in the first series. The repeat of PostgreSQL force ran separately.

ClickBench used the 10-million-row Parquet fixture from the [previous measurement](../2026-12-14-clickbench-parquet/README.md), with `vexec.mode=force`, Arrow batches, and 16 parallel workers. Each query had two warmup pairs and seven measured pairs in alternating order. Query timings come from server execution time.

All 43 operator signatures matched. The median of the per-query paired changes was +0.002%, and the sum of per-query medians moved from 2,623 to 2,597 ms. Nine queries with apparent slowdowns were repeated with fresh worker pools and 31 pairs per comparison. Q20 initially measured +44.1% on a 2.6 ms query. The reversed build order gave +0.1%, a second baseline/candidate pair gave +12.2%, and the same-binary pairs varied by +14.2% and +13.6%. The timing differences depend on the server pair. The remaining eight follow-up queries had pooled cross-build median changes between −7.0% and +1.2%.

## Data

The [measurement archive](measurements.zip) contains raw times, the TPC plan comparison, regression output manifests, catalog and source checksums, and the paired TPC drivers. Extract it and run `python3 driver/summary.py .` from the extracted directory. The TPC scripts use the original [TPC harness](../../../test/tpc/run.sh) to create and analyze the fixture before switching between baseline and candidate modules. The PostgreSQL, PostGIS, and ClickBench comparisons use the drivers documented in the [previous study](../2026-12-14-clickbench-parquet/README.md#reproduction).
