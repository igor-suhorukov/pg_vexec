# PostgreSQL 19 executor performance checks

This comparison uses pg_vexec in auto mode on both sides. The baseline was the local main build before these executor changes. The port fixtures came from the pg_vexec_tests branch. [The porting guide](../2027-01-02-optimizer/README.md) describes the fixture workflow. The 53 checks include the ported statements and an integer bitwise control. The sum of their per-case medians fell from 3.019 s to 2.485 s. All 53 sorted output digests matched, including duplicate rows. Several larger suites had slower totals, so the no-regression condition remains open.

## Ported queries

The integer statistics transitions keep exact sums and squares with a numeric overflow path. Covariance uses PostgreSQL's own transition in input order with paired null handling. The grouping changes admit projected immutable keys for multiple distinct counts and reduce eligible two-key cubes over a single smallint measure. Lateral counts can sum series lengths for the built-in two-argument integer series starting at one. The sort changes preserve repeated output columns, LIMIT and OFFSET.

The window changes cache exact partition lookups, compact one-key sort records and reuse resident data for unordered partitions. Auto mode retains PostgreSQL's sort for the unpartitioned moving frame. Two trial runs of a smallint counting sort took 349 and 369 ms versus 334 and 335 ms in the control. That alternative requires force mode. The paired auto measurements show little change for the ordered and moving-frame tests.

| Port (ms) | Before | Candidate | Elapsed change |
|---|---:|---:|---:|
| DataFusion whole-partition window `window-15` | 245.74 | 215.05 | -12.5% |
| DataFusion ordered window `window-19` | 289.02 | 291.38 | +0.8% |
| DataFusion moving frame `window-35` | 334.93 | 338.52 | +1.1% |
| Cloudberry grouped DISTINCT `gp_aggregates-14` | 168.48 | 29.45 | -82.5% |
| DataFusion CUBE `aggregate-387` | 123.35 | 28.30 | -77.1% |
| Cloudberry lateral series `join-1564` | 47.43 | 21.37 | -54.9% |
| DataFusion smallint variance `aggregate-99` | 16.74 | 10.81 | -35.4% |
| DataFusion bigint variance `aggregate-101` | 46.47 | 22.95 | -50.6% |
| DataFusion covariance `aggregate-59` | 27.98 | 20.93 | -25.2% |
| DataFusion BIT_AND `aggregate-45` | 27.00 | 25.02 | -7.3% |
| Cloudberry name length `select_parallel-39` | 29.00 | 13.73 | -52.7% |
| HeavyDB high-cardinality DISTINCT `ExecuteTest-35` | 99.75 | 49.90 | -50.0% |
| HeavyDB duplicate projection `TopKTest-11` | 146.13 | 35.29 | -75.8% |

## Workload checks

The suite totals sum case medians. The [per-query measurements](queries.tsv) give negative percentages for faster cases. The final two columns contain the timing samples in milliseconds. The time-series workload covers the 45 CPU, DevOps and IoT cases. The H2O workloads include both layouts. Both TPC fixtures use SF1. TPC-H has indexes. NYC Taxi reads 41.17 million rows.

| Workload (seconds) | Before | Candidate | Elapsed change |
|---|---:|---:|---:|
| BerlinMOD/R (17) | 2.91 | 2.51 | -13.7% |
| CH-benCHmark (22) | 9.42 | 8.77 | -6.8% |
| ClickBench 10M (43) | 3.06 | 3.12 | +1.8% |
| TPC-DS SF1 (99) | 21.43 | 21.83 | +1.9% |
| SpatialBench GeoParquet (12) | 40.23 | 36.88 | -8.3% |
| TPC-H SF1 (22) | 4.08 | 4.17 | +2.1% |
| H2O.ai 10M (24) | 36.20 | 29.15 | -19.5% |
| SpatialBench heap (12) | 26.34 | 24.70 | -6.2% |
| Join Order Benchmark (113) | 155.09 | 117.60 | -24.2% |
| Ported SQL and integer mask control (53) | 3.02 | 2.48 | -17.7% |
| SSB SF1 (2 workers available) (13) | 0.92 | 0.98 | +6.3% |
| SSB SF1 (serial) (13) | 1.22 | 1.26 | +3.8% |
| NYC Taxi Parquet (4) | 1.01 | 1.01 | +0.1% |
| TSBS full matrix (45) | 99.70 | 102.93 | +3.2% |

## Measurement method

- PostgreSQL 19.0 on x86-64 with vexec preloaded. Timed runs used auto mode, JIT off and fresh backends. PostgreSQL's default vexec mode is off. The benchmark totals in the project README use a different baseline, with vexec disabled.
- Ports used one warm-up and three measured executions per case in each pass. The table compares medians of the two pass medians in candidate, baseline, baseline, candidate order. The session used 128 MB work_mem and disabled parallel gather. Result checks compare sorted psql rows via truncated SHA-256, retaining duplicates.
- ClickBench, TPC-H, TPC-DS, Taxi and parallel SSB used four passes per build with a new psql process per query. ClickBench requested 16 workers. The remaining suites in this block allowed two. Wall time includes client startup and output. The first block ran candidate, baseline, baseline, candidate. The repeat block alternated baseline and candidate twice. The serial SSB used the same launch order and server execution time. Cache state, scheduling and other host activity varied across passes.
- ClickBench Q18 has no order and Q22, Q32, Q33 and Q39–41 have ties at LIMIT. The original outputs differed. The reruns added deterministic ordering on grouping keys, and all seven row digests matched. Taxi Q2 matched within 1e-10 absolute error. All other client output hashes matched.
- TSBS used three passes per build. CH-benCHmark, JOB, SpatialBench, BerlinMOD/R and H2O used one pass per build. These measurements use EXPLAIN ANALYZE with per-node timing disabled. Their guard checks successful execution and root row counts. A row count alone cannot verify the values of a result. The four interleaved runs showed a slower SSB total in both worker configurations. The time-series daily-activity query also merits another profile. The slower SSB runs and TSBS daily-activity query merit further investigation.
- The longer suites ran during development. The final build covered the ports, TPC-DS, TPC-H, ClickBench, Taxi, SSB, TSBS, the extension and the regression suites. The single-pass workloads used intermediate builds. The later changes concerned window execution.
- The probe ran separately from these timings. Both fresh captures used auto mode and the same 29 queries three times each. The engine optimization advisor found 29 common groups across 87 calls per side. It put five plan substitutions in its changed-plan table. The advisor requires five usable pairs for its confidence interval.

## Regression suites

The extension passed 64 of 64 tests. PostgreSQL REL_19_STABLE ran with the extension preloaded and mode off. All 243 tests passed in each timed run. PostGIS 3.7.0 passed all 137 core tests and both uninstall checks. In candidate, baseline, baseline, candidate order, the median elapsed times were 5.135 s before and 5.135 s after for PostgreSQL and 8.657 s before and 8.762 s after for PostGIS. Each PostgreSQL run initialized a new cluster.

With mode auto, PostgreSQL had the same 30 failing test names before and after. Comparing the 30 baseline and candidate output files found differences in two files. The changed EXPLAIN output reports integer moments in aggregates and removes a lateral function scan in join. PostGIS had the same three auto-mode plan differences, identical after removing diff headers.

MobilityDB passed 190/190 on the stock control. Both builds in auto mode passed 189/190. The differing aggregate plan in test 015 matched between builds. The final standalone runs took 109.072 s before and 109.053 s after, candidate first.
