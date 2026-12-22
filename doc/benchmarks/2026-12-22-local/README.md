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
