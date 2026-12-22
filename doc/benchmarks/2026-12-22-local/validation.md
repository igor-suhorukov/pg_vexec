# Local performance and correctness checks

The baseline is `9797ee7`. The initial candidate includes the first five implementation commits through `8ab851b`. The final candidate also includes the [sparse distinct adjustment](sparse.md) in `7840d6d`. Documentation changes on the branch do not enter the measurements.

Run `python3 check.py` from this directory with Python 3. It reads [guard-data.zip](guard-data.zip) using the standard library, checks the paired output digests and plan signatures and prints both ratios of medians and medians of paired changes. The archive includes both rounds of validation, regression logs, timing samples and local driver scripts. A positive time change means slower. The tests use a warm local server. Results do not cover distributed plans, concurrent clients, remote files or the full 100-million-row ClickBench dataset.

## Setup

* PostgreSQL REL_19_STABLE at `29552d60514c85a069245110f3754f21ea8be32e`. GCC 14, ICU, LZ4, Zstd, XML, no assertions. The PostgreSQL binaries were copied into a second installation before replacing the candidate extension libraries. Both builds used `COPT=-Werror` for pg_vexec.
* PostGIS 3.7.0 core tests, built against the same PostgreSQL installation. Raster, topology, SFCGAL, GUI, address standardizer, interrupt tests and protobuf disabled.
* Separate PostgreSQL clusters for ClickBench, cloned after the initial ANALYZE and sharing the same external [10M file](../2026-12-14-clickbench-parquet/README.md). Both had vexec and vexec_parquet preloaded with 2 GB shared_buffers, 64 MB work_mem, 16 workers requested, vector batch format Arrow, agg_split disabled and JIT off. Each used CPUs 0–15. Clients ran on CPUs 16–19.
* The [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) times wall seconds for each complete parallel schedule. The [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py) records database active milliseconds and total wall seconds. Each suite used one warmup then three measured pairs in each mode, reversing the order of binaries. PostgreSQL ran on CPUs 0–7, PostGIS on CPU 8. In the final run the extension tests also ran on CPUs 10–15. ClickBench ran separately.
* With the local paths in the archived scripts, use `python3 click.py 0 1 click parquet auto 3 last-auto --answers` to measure each query separately. The original SQL is timed. In the separate answer check, deterministic ordering resolves ties at LIMIT. Sorted results preserve duplicate rows. The plan signature records node type, custom provider, strategy, partial mode and worker count.
* Use `python3 sweeps.py last-sweep-auto auto 7` to run all 43 statements consecutively on each arm. Each sample sums server execution time in milliseconds using EXPLAIN ANALYZE with timing off, excluding planning. Each driver invocation has one unmeasured warmup. The URL experiment adds `--codes` once per session. The crossover uses `--swap` after restarting the copied clusters with exchanged binaries. The archived server log records the actual library paths. Arm 0 always designates the baseline.

## What changed during testing

The first build passed the answer checks. The 11-pair pass medians moved from 2093.65 to 2062.27 ms in AUTO and 2116.36 to 2111.95 ms in FORCE. A focused follow-up found that FORCE Q11 was slower in both cluster assignments. See the [decision and synthetic controls](sparse.md). Filtering on the estimated distinct argument count kept the full-pair distribution for the pathological skew case. The final plan signatures differ from baseline only on Q11 with no projections prepared.

The ordered Q33 control retained the same plan. An extra 21 pairs after the initial 11 gave medians of 127.02 and 129.28 ms, compared with 132.22 and 140.70 ms initially. The guard archive retains the original timing variation and the repeat. This tie-breaking query is separate from Q33 in the timed suite.

PostGIS FORCE active time rose 0.81% in the initial three pairs, then fell 1.99% in a five-pair repeat. The repeated result files had identical digests. The first local Parquet test invocation lacked the external Arrow fixtures. After generating them with the project's make_files.py and setting VPQ_TEST_DATA, all 11 cases passed. The ClickBench development database received the new SQL entry points incrementally while the code was being built. A fresh installation and a separate 1.4 to 1.5 upgrade were also checked.

## Final measurements

All 61 core cases and all 11 local Parquet cases passed. The final build repeated both extension suites, every PostgreSQL and PostGIS comparison, all 43 ClickBench answer comparisons in AUTO and FORCE, and the full passes. A separate prepared-plan check disabled reuse when work_mem became too small, the mode was switched off, the prepared column was replaced or the projection was cleared.

| Suite | Mode | Baseline | Final | Change |
|---|---|---:|---:|---:|
| PostgreSQL wall seconds | OFF | 5.004 | 4.918 | −1.73% |
| PostgreSQL wall seconds | AUTO | 4.915 | 4.872 | −0.87% |
| PostgreSQL wall seconds | FORCE | 5.299 | 5.198 | −1.91% |
| PostGIS active ms | OFF | 6854.9 | 6851.5 | −0.05% |
| PostGIS active ms | AUTO | 6814.8 | 6671.9 | −2.10% |
| PostGIS active ms | FORCE | 6571.4 | 6775.0 | +3.10% |
| PostGIS active ms | FORCE repeat | 6572.8 | 6540.1 | −0.50% |
| ClickBench sum of 43 query medians, ms | AUTO | 1966.6 | 1952.7 | −0.71% |
| ClickBench sum of 43 query medians, ms | FORCE | 1932.5 | 1908.2 | −1.26% |
| ClickBench median pass, ms | AUTO | 2062.5 | 2045.6 | −0.82% |
| ClickBench median pass, ms | FORCE | 1993.9 | 1996.9 | +0.15% |
| ClickBench median pass, ms | AUTO with URL codes | 2118.2 | 1921.2 | −9.30% |

The final PostGIS FORCE repeat ran separately from the other suites and won four of five pairs. The three-pair slowdown did not persist.

The PostgreSQL output files matched byte for byte across all 243 tests in every pair. The PostGIS driver ran 139 checks per suite and compared the 137 processed core output files. All digests matched. Compared to the upstream expected files, both builds had 0, 31 and 86 PostgreSQL differences and 0, 3 and 9 PostGIS differences in OFF, AUTO and FORCE respectively. These are unchanged baseline differences. There is no claim that upstream regression tests all pass with the extension active.

The sum of query medians uses three paired samples per query on the final build. Whole passes measure fluctuations across the full workload. The first seven AUTO passes suggested a slowdown, so another 14 were added. All 21 are included. With each binary on the other data directory, the same comparison was repeated for another 21 pairs. FORCE used seven pairs in each assignment. The combined rows above use all passes in the respective mode. The following rows show the sensitivity to cluster assignment.

| Whole pass | Original placement | Reversed placement | Candidate wins overall |
|---|---:|---:|---:|
| AUTO | +2.38% | +0.53% | 16/42 |
| FORCE | −0.16% | +0.30% | 4/14 |

Paired differences compare adjacent observations and reduce the influence of changes in host speed between cluster assignments. In the final runs the median paired change was **+1.37% in AUTO** over 42 pairs and **+0.37% in FORCE** over 14. The combined medians can move in a different direction, especially when the two assignments have different baseline speeds. Approximate 95% sign intervals for the median were [−1.23%, +2.05%] and [−3.31%, +2.02%], respectively. They assume independent pairs. Repeated executions on one host can be correlated. The data cannot rule out small regressions on the ordinary workload.

The URL experiment kept a single projection across all queries. Each pass asserted that exactly Q34 and Q35 used it. In these seven pairs, the median of the combined time of those queries fell from 308.25 to 154.38 ms. The full pass won seven times, with a median paired time change of −7.14% and sign interval [−10.71%, −4.78%]. The observed 2749 ms preparation is excluded from the table. Using only the savings on Q34 and Q35 gives about 18 full passes to recover preparation. Changes in the other 41 queries include ordinary timing variation and the Q11 planner change. Prepared reports are a separate configuration for repeated use, outside the public ClickBench standings.
