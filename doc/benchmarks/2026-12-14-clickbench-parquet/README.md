# ClickBench Q14 and Q24 on 10 million Parquet rows

**Keep the late fetch for Q24 and reduce the work per fetched column. For Q14, distribute by the grouping key when there are enough different keys, then count exact pairs in the receiving worker.** These changes work with the original queries and the original file. They need no new index, materialized result, approximate count or query-specific setting.

## Local comparison

The same warm file was read with pg_vexec and vexec_parquet on PostgreSQL 19 and with ClickHouse Local 26.9.13.15 using File(Parquet) and uniqExact. Each client executed Q14 and Q24 in sequence 25 times in a persistent process. The table reports median milliseconds after two warmups per query.

| Query | Starting build 732ae8c | Final build | ClickHouse 16 threads | ClickHouse default 32 threads |
| --- | ---: | ---: | ---: | ---: |
| Q14 | 72.953 | 50.165 | 55 | 58 |
| Q24 | 180.578 | 122.524 | 156 | 157 |

PostgreSQL times are from psql with timing enabled, including returning the rows over a local Unix socket. ClickHouse times use its local client timer with millisecond precision. Both emitted the full results as tab-separated text to local files. Neither timer includes process startup. The engines ran separately. These are local observations with different timers and scheduling. PostgreSQL can use the leader in addition to the 16 launched workers.

The result bytes matched between the two PostgreSQL builds for every repetition of both queries. The two columns of Q14 and the ordered ten WatchIDs of Q24 matched ClickHouse. The payload formats of Q24 were checked within PostgreSQL only. Nine more Q14 runs gave the same digest with individual settings changed, including 1 MB work_mem, disabling packed groups, disabling final references and forcing the view layout.

## Which changes helped

Each row compares a change against its predecessor on the same host. The medians are execution times from EXPLAIN ANALYZE with per-node timing disabled. The percentage is the median of the candidate/baseline ratios minus one. Do not add the percentages. Runs took place at different times.

| Change | Query | Before ms | After ms | Paired change | Faster pairs | Samples |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| 7f37c7a, skip unused rows in wide late fetches | Q24 | 163.091 | 107.764 | −34.69% | 31/31 | window |
| a15e661, one packed exchange with a diversity check | Q14 | 69.808 | 58.581 | −15.02% | 31/31 | guarded |
| c22a3c2, rank counts directly from retained pairs | Q14 | 57.723 | 51.892 | −8.47% | 29/31 | rank |
| 23e4637, pack runs while bypassing partial aggregation | Q14 | 53.362 | 48.140 | −9.35% | 38/41 | bypass |

The guarded trial preceded a small refactor to reuse the planner's normal safe source estimate and improve EXPLAIN. A nine-pair check of that refactor and the full combined measurements cover the committed version. The final test-only commit d6fe681 updates the expected minor version of the test source.

### Q24

The existing Top-N bound already did important work. Disabling it cost 199% in the initial screen. Returning EventTime alone took 60.6 ms while the original wide projection took 158.1 ms. On the first fetch of 16 or more missing columns in a row group, the reader now skips preceding records in large unindexed pages over 8,192 rows and keeps up to 256 rows starting at the requested row. A subsequent miss on a cached column uses the ordinary full-page cache. A reverse-order repeat won 21/21 pairs. The projection, order, bound and SQL are unchanged.

### Q14

Routing the pairs by SearchPhrase without packing slowed Q14 by 29%. Enabling packing for every such query improved Q14 but slowed Q11 by 26% in all 21 pairs. Q11's grouping column reported at most 50 distinct values per row group, versus 21,688 for Q14. Source API minor 22 supplies an optional, approximate largest distinct count per surviving unit, rounded down to a power of two. The planner requires at least 4,096 values and at least 256 per planned worker. Missing statistics retain the old path. This is a heuristic for load distribution. It never supplies a count to the result.

The chosen plan routes the pair using the first key but retains the complete pair hash for deduplication. That removes the second exchange. The bounded in-memory path compares complete text and bigint values, ignores NULL arguments and keeps groups with zero counts. It reuses the existing top-N heap and falls back to ordinary aggregation when the retained input or tables exceed the budget. The producer can pack one record per consecutive run, sharing the text hash for routing and deduplication. Repetition sampling still allows local aggregation to resume. Simply pre-sizing the tables saved 1.4% and starting in bypass alone saved 0.5%. Neither experiment justified a global tuning change.

The local algorithm catalog informed the trials through the pg_vexec entries for late Parquet pages, bounds, grouped aggregation, distinct repartitioning and freezing, and DuckDB's top-N bound and distinct rows. Its pg_vexec description predates this checkout. The measurements above use this repository. See the catalog checksums in the archive.

## Reproduction

Run `python3 verify.py` in this directory. It reads [measurements.zip](measurements.zip) using only the Python standard library. The archive includes the unrounded PostgreSQL timings, ClickHouse timer output converted to milliseconds, SQL, both complete verbose plans, timing-disabled JSON plans, checksums, suite manifests and scripts. The query results themselves are omitted. The verbose plans capture a separate instrumented run, including setup of the workers, and are not used for timing comparisons.

* The local host was a Ryzen 9 9955HX3D with 16 physical cores and 32 logical CPUs. The read-only `/data/hits_10m.parquet` has 10,000,000 rows in 82 row groups and SHA-256 `166352e123c67b7909f82441a64a078aec314803a7d64ebac32b1c2e9aa72388`.
* Extract `scripts/` at `/study` with the repository at `/src`. Use the [existing build procedure](../2026-12-14-integer-like/reproduce.md#build) with `git archive 732ae8c modules include` for base.tar, PostgreSQL REL_19_STABLE revision `29552d60514c85a069245110f3754f21ea8be32e` for pg.tar and PostGIS 3.7.0. Use an unprivileged account, private writable /tmp, no network and 3 GiB shared memory. The regression image was `pg_accel/vexec-dev:postgis370-verify`. Run `bash /study/build.sh`, `bash /study/compile 1 /src`, then `bash /study/server.sh 1 s 4-7`.
* Run `core.sh 1`, `pack-test 1`, `release.sh 1` and `fresh-gis.sh` with bash. The last two call the repository's [PostgreSQL](../2026-12-13-duckdb-in/postgres.py), [PostGIS](../2026-12-13-duckdb-comparisons/active.py) and [file comparison](../2026-12-13-duckdb-in/compare.py) drivers. The release scripts keep the repository's own suite settings. The 16-worker Arrow settings apply to ClickBench.
* Copy the regression container's /tmp/p0 installation to /study/pginstall for the Parquet image `pg_accel/vexec-dev:vanilla-noassert-parquet-perf` with Arrow 26.0.0. For GeoParquet, provide the matching PostGIS runtime libraries and proj.db in /study/deps. Run `bash /study/full.sh 0` with the baseline tree at /src, then `bash /study/full.sh 15` with the candidate. For the intermediate builds use 5 for 7f37c7a, 7 for a15e661, 13 for c22a3c2 and 14 for 23e4637. The runs used separate installations and incremental rebuilds for some intermediate variants. The two endpoints were built in full.
* The server script sets `vexec.mode=force`, `vexec.batch_format=arrow`, `vexec.pool_workers=16`, `max_parallel_workers_per_gather=16`, 64 MB work_mem and 2,176 MB exchange memory. The setup script uses a separate serial session to create the table and check the input size. Each benchmark session checks the four required settings. Both captured query plans show 16 workers planned and launched with a parallel Vec Seq Scan using the vexec_parquet source.
* In /tmp run the commands below in the Parquet container. For the ClickHouse step run `bash /study/ch.sh` separately in `clickhouse/clickhouse-server:26.9.13.15` with the same read-only file. Save stdout and stderr together as /study/ch.log on the host, then run `python3 /study/verify_results.py` in the Parquet container. Run the optional `parquet.sh` and `preload 0` tests with bash and private directories. The two preloaded runs include the baseline issues described below.

```bash
cd /tmp
python3 /study/bench.py 0 15 all 13 $(seq -w 1 43)
python3 /study/bench.py 15 0 confirm 31 14 24
bash /study/time.sh 15 pg15
bash /study/time.sh 0 pg0
bash /study/do_reverse
python3 /study/bench.py 15 0 small 101 02 03 04 08 20 30 41 42 43 36 09
bash /study/fallback.sh
bash /study/fresh.sh
bash /study/idle.sh
python3 /study/shapes.py
bash /study/pools.sh
```

The two PostgreSQL sessions alternated first execution each round and discarded two warmup pairs per query. `all` and `rev` ran the full suite in opposite orders. `confirm`, `rev`, `small` and `fresh` record the candidate as arm 0. The driver uses the PostgreSQL dialect in pg-query-body.sql, including date and time translations. Q14 and Q24 are identical to queries.sql. To repeat an individual change, replace the two build numbers, output name, measured pair count and query number, for example `python3 /study/bench.py 7 13 rank 31 14`. The `screen`, `unpacked`, `packed`, `sizing`, `limit` and `early` CSVs record exploratory alternatives. In `screen` both arms use the baseline, with the specified setting applied to arm 1.

## Regression checks

The combined execution-time comparison includes 13 pairs per query, 15 more pairs with both build and query order reversed, and 31 additional pairs for each target.

| Query | Starting median ms | Final median ms | Median paired change | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| Q14 | 69.174 | 48.741 | −30.13% | 59/59 |
| Q24 | 169.893 | 111.644 | −33.58% | 59/59 |

The standalone suite passed 52 pg_vexec tests and 12 metamorphic cases. The PostGIS pack passed 16 tests. The Parquet module passed 17 tests including GeoParquet and the new fixtures, plus 5 isolation tests. The source capability fixture initially expected minor 21 and passed after its expected value was corrected to 22.

**An existing failure remains with both modules preloaded.** The core suite passed 42 of 52 in that configuration on both builds. The same ten cases cover series CTAS and user-defined functions. The Parquet module installs an object-access hook and several optimized paths decline such hooks. See `modules/vexec/egress/ctas.c`, `modules/vexec/exec/vector_udf.c` and `modules/vexec/exec/batch_agg.c`. The archive compares test names and outcomes for this suite, excluding timings.

The upstream PostgreSQL schedule ran 243 tests per build and mode. PostGIS ran 137 core cases and two uninstall checks, without optional components, loader/dumper, interrupts or upgrades. The drivers discarded a warmup pair in each mode. PostgreSQL ran eight timed pairs per mode, PostGIS six per enabled mode and one with vexec off. A second PostGIS run used fresh clusters and the opposite build order for five additional pairs per enabled mode. The first series ran concurrently on separate CPU sets. The fresh PostGIS trials ran separately. Frequency, cache and scheduling effects are shared across cores.

| Suite and mode | Original upstream differences on each build | Timed pairs | Paired wall-time change |
| --- | ---: | ---: | ---: |
| REL_19_STABLE off | 0 | 8 | +0.20% |
| REL_19_STABLE auto | 31 | 8 | −1.55% |
| REL_19_STABLE force | 86 | 8 | −0.26% |
| PostGIS 3.7.0 off | 0 | 1 | −1.63% |
| PostGIS 3.7.0 auto | 3 | 6 + 5 | +0.10% |
| PostGIS 3.7.0 force | 9 | 6 + 5 | +0.27% |

Every pair had byte-identical results across the 243 PostgreSQL files or 137 PostGIS core files, including the warmups. The reported failures are differences from upstream expectations in the original and candidate builds. PostGIS matched its off-mode results after the existing checker normalized two scan names. The first PostGIS force series had a +0.28% paired wall-time change. The fresh series measured +0.27%, with the candidate slower in five of five pairs. For that reason a separate control compared two baseline servers on the same CPU, followed by another force-mode comparison. The baseline comparison moved by −0.20% in wall time and −0.16% in active time over four timed pairs. The additional six force-mode pairs on new servers moved by −0.06% and +0.06% respectively. All file comparisons matched. See `scripts/control-gis.sh`.

### Other ClickBench queries

The static operator trees in `shapes.json` include scan sources, keys, strategies and planned parallelism. Among 43 queries only Q14 changed that signature. Q24 improved inside the page reader. The control comparison measures execution time, with no claim that all 41 result sets were diffed.

Across the 41 controls the median of per-query paired changes was +0.11%. The largest slowdown was Q11 at +2.31%. These figures include follow-ups on short or potentially slower queries, a restart in the opposite server order and 101 idle pairs for Q8, Q11, Q15, Q27, Q28 and Q36. Some early runs overlapped regression work. The verifier prints the number of pairs and a 95% sign interval for each query. These describe individual medians assuming independent pairs. Reusing a worker pool can correlate timings and the intervals have no adjustment for multiple comparisons.

Q8 and Q11 had intervals above zero in that analysis. The pooled absolute medians moved from 2.493 to 2.568 ms and 16.311 to 16.402 ms respectively. To isolate differences between server processes, `scripts/pools.sh` starts two instances per binary, restarts all four in each of four rounds, rotates the order and compares both across builds and within the same build. The verifier reports this experiment separately. The A/A comparisons use two baseline instances, B/B two candidate instances, and A/B one of each.

| Query | A/A, 244 pairs | A/B, 488 pairs | A/B 95% interval | B/B, 244 pairs |
| --- | ---: | ---: | ---: | ---: |
| Q8 | +2.46% | +0.54% | −2.22% to +3.60% | −1.62% |
| Q11 | −0.04% | +0.91% | −0.48% to +2.13% | −1.10% |

The independent pools did not reproduce a clear 2% slowdown. Both cross-build intervals include zero and the same-build comparisons also vary. These experiments cannot exclude a small regression on an individual query. In particular, Q11 warrants checking on workloads with different row-group statistics or stronger skew. The guard deliberately leaves the old exchange plan in place for the measured Q11 data.
