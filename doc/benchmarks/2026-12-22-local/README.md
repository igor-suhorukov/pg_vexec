# Local query experiments on REL_19_STABLE

The control is pg_vexec 9797ee7, PostgreSQL 29552d60514, GCC 14, no assertions, JIT off, C locale, UTF8. The two local clusters share the same external files. Both run on CPUs 0–15 with up to 16 workers, AUTO, Arrow and 64 MB work_mem unless indicated. Times are server execution milliseconds from EXPLAIN ANALYZE with TIMING OFF. The CSV includes a warmup (-1) excluded from medians. Each successive pair reverses order. The driver also checks sorted CSV results including duplicates in separate sessions.

## Grouped distinct on integer codes

Run pair.sql in DuckDB from a directory beside spatialbench-followup with the project's ClickBench 10M file. Mount the output as /study. Run init-pair.sql on both clusters. With sockets /tmp/s0 and /tmp/s1, run `python3 compare.py pair 11 pairs.q`. The encoded fixture is a separate diagnostic, outside the original 43 queries.

| Case | Before ms | After ms | Faster pairs / 11 |
|---|---:|---:|---:|
| Encoded Q14 | 45.386 | 25.068 | 11 |
| With a tie breaker | 50.406 | 43.326 | 10 |
| Nullable and negative keys | 27.866 | 24.869 | 9 |
| All groups | 27.556 | 23.969 | 9 |
| Seven groups | 3.016 | 3.023 | 5 |
| 1 MB work_mem | 39.296 | 35.695 | 10 |

The first four and last plans drop from two VecRepartition nodes to one. The seven-group case retains its original single exchange. At least one Parquet unit must supply sufficient evidence of cardinality for the new route. The direct path ranks pairs without the extra tie breaker. An ordered secondary key exercises the general aggregation path.

## MIN and MAX across a many-to-many bridge

The same candidate cluster ran the seven IMDb tables for JOB 17 from the [JOB data setup](../2026-12-18-job/), with primary and foreign key indexes and VACUUM FREEZE ANALYZE. Use `DB=job SOCKET=1 python3 compare.py job 3 job.q`. The statements explicitly switch robust transfer off and on. Both sessions use three workers per gather, PostgreSQL batches and 128 MB work_mem.

| JOB | Off ms | On ms |
|---|---:|---:|
| 17a | 3266 | 908 |
| 17b | 2730 | 2147 |
| 17c | 2601 | 2023 |
| 17d | 2653 | 2148 |
| 17e | 3675 | 1030 |
| 17f | 3519 | 2104 |
| 17a with a narrow key range | 13.44 | 13.51 |

Summed medians for the six original queries were 18.445 and 10.360 seconds. All 18 measured pairs improved. The range predicate prevents the rewrite. A selective dimension can still match few bridge rows, so the feature stays under the existing opt-in vexec.enable_robust_transfer flag. Look for two distinct sets in the plan. No result depends on a foreign key constraint.
