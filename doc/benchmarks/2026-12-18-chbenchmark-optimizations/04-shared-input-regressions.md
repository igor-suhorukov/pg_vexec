# Keep parallel aggregation when the repeated join emits many rows

The `e3067e1` rewrite made CH-benCHmark Q11 faster by sharing its narrow, selective join. Its original gate estimated materialization size from the fact heap and work_mem. On other grouped SUM/scalar SUM queries, materializing a large joined input removed both partial aggregate paths and increased execution time by up to 3×.

## Input cardinality and parallelism

The correction keeps the existing shape and permission checks, uniqueness bound and memory test. It asks the native planner for the cardinality and available parallel fact paths of the projected join in an isolated planning context. The estimate also considers the selectivity of the base restrictions. This prevents a computed join key with missing distinct-value statistics from making an otherwise unfiltered join appear selective. The gate retains inputs estimated within one vector batch, or within 1/16 of the fact cardinality when a partial fact path exists and 1/2 otherwise. The estimate uses the smaller of the catalog and current fact cardinalities so the original memory bound remains conservative. The original query tree is retained when the input exceeds the budget.

These limits follow the measured selectivity sweep on the one-million-row wide fact fixture, with 100,000 grouping keys, a 10,000-row unique dimension, 128 MiB work_mem and JIT off. This compares the first CH optimization with the original sharing optimization; values are medians of seven alternating measured pairs following a warmup pair.

| Qualifying input | Serial original → shared (ms) | Three-worker original → shared (ms) |
| --- | ---: | ---: |
| 2% | 99.628 → 72.601 | 39.059 → 25.086 |
| 5% | 113.096 → 84.246 | 53.483 → 36.438 |
| 10% | 122.839 → 98.974 | 55.934 → 101.074 |
| 20% | 148.460 → 124.844 | 58.319 → 121.080 |
| 40% | 161.467 → 150.361 | 66.775 → 148.644 |
| 50% | 168.126 → 164.318 | — |
| 60% | 185.018 → 183.183 | — |
| 70% | 185.701 → 200.161 | — |
| 80% | 186.372 → 212.785 | — |
| 90% | 185.272 → 221.230 | — |

At 2% and 5% the shared producer still uses Gather. At 10% it switches to a serial producer, while the original two aggregate branches remain parallel. The serial case breaks even around 50–60%. The 1% indexed dimension lookup case showed mixed effects after the library assignments were reversed, so the selective case remains eligible.

## Final measurements

The final corrected library and `e3067e1` were timed in eleven alternating pairs on the cloned, analyzed fixture. All answers matched.

| Qualifying rows / worker limit | e3067e1 (ms) | Corrected (ms) | Paired change |
| --- | ---: | ---: | ---: |
| 1M / 0 | 229.297 | 188.564 | −18.4% |
| 1M / 3 | 229.119 | 87.889 | −61.2% |
| 1M / 8 | 229.986 | 77.978 | −66.4% |
| 500k / 3 | 167.899 | 71.875 | −56.7% |
| 1M / 3, Q11's .005 threshold | 213.269 | 77.457 | −63.7% |
| 500k / 3, Q11's .005 threshold | 159.343 | 65.722 | −58.6% |
| 700k / 0 | 199.562 | 183.486 | −6.9% |
| 100k / 3 | 95.854 | 52.788 | −45.2% |
| 50k / 3 | 36.909 | 36.469 | −1.6% |
| 100 / 3 | 0.543 | 0.529 | −3.1% |

Every pair in the first eight rows improved. The two smaller cases kept the shared plan. Against `03dbb65` the dense cases recover the original plan and timing, while the 50k and 100-row cases retain gains of 31.5% and 40.9% in seven pairs. The original Q11 multiplier was tested on dense inputs as well as a smaller multiplier that returns nonempty results.

CH-benCHmark Q11 retained the CTE and parallel producer. Against `03dbb65`, measured in eleven pairs on a fresh ten-warehouse fixture, Q11 improved from **74.979 ms to 39.283 ms**, with matching answers in every comparison. The same dataset gave 193.790 → 193.580 ms for Q5 in eleven pairs comparing the previous HEAD to the initial corrected build. All 22 CH queries use the same plan structure and costs as `e3067e1` in the final sweep. The exact timing and answer samples are archived below.

The extension `vexec_rewrites` test rejects dense computed-key inputs in serial and parallel configurations and compares their complete answers against native execution. It retains the earlier selective, empty-result, column-level privilege, distinct-predicate, volatile-function and RLS checks.

## Full validation

The full CH-benCHmark comparison against `e3067e1` used three measured pairs per query. The sum of the 22 execution medians was 5,784.418 → 5,751.635 ms (−0.57%), and every answer matched. All 55 extension regression tests passed.

The 10M-row ClickBench Parquet guard compared the original `00c6a55` library and the final fixed library with 16 workers requested and 64 MiB work_mem. The five measured pairs per query produced the following totals, summing individual execution medians. Both modes retained all 43 plan signatures and matched all deterministic answer checks.

| ClickBench mode | Original (ms) | Final (ms) | Change |
| --- | ---: | ---: | ---: |
| AUTO | 2,906.679 | 2,916.196 | +0.33% |
| FORCE | 2,964.354 | 2,943.955 | −0.69% |

PostgreSQL 19's 243-test schedule and PostGIS 3.7.0's 137 core outputs plus two uninstall checks used three alternating measured pairs per mode after warmup. PostgreSQL's existing failure counts remained 0 (OFF), 31 (AUTO), and 86 (FORCE). Every non-EXPLAIN output matched; the expected plan-only differences occur in `create_index`, `join` and `partition_join`. PostGIS retained the existing failure counts (0, 3 and 9) and every captured output matched.

| Suite and mode | Paired wall time change | Database active time change |
| --- | ---: | ---: |
| PostgreSQL OFF | −0.49% | — |
| PostgreSQL AUTO | +0.15% | — |
| PostgreSQL FORCE | +0.37% | — |
| PostGIS OFF | −0.35% | −0.30% |
| PostGIS AUTO | −1.26% | −0.51% |
| PostGIS FORCE | −0.74% | −0.64% |

ClickBench was also repeated after swapping the libraries between the cloned installations. The reverse AUTO totals were 2,904.760 → 2,941.155 ms and FORCE totals were 2,963.450 → 2,955.426 ms. Averaging the forward and reverse totals gives **+0.79% AUTO and −0.48% FORCE**. All reverse answers and plan signatures matched. The slower AUTO outliers were repeated with 25 pairs against both the original library and `e3067e1`. Q30, for example, was 10.687 → 10.743 ms against the original and 10.035 → 10.151 ms against the pre-fix HEAD. Q02 remained a small positive timing difference (7.733 → 8.015 ms against pre-fix HEAD, slower in 15 of 25 pairs) despite the identical single-table plan. The suite-level differences are small relative to run-to-run timing variation.

[Raw timing samples, CH plans, answers and regression manifests](04-measurements.tar.gz)
