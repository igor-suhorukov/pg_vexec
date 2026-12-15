# BerlinMOD in the pg_vexec planner and executor

The comparison runs the same query and indexes against two pg_vexec builds. The baseline is `01cf114` and the database contains MobilityDB `1fa34b3f24a0d6d52810a436426196e7b9b49dfb` on PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e` with PostGIS 3.7.0. The test uses 154 trips and their unmodified temporal values from MobilityDB's BerlinMOD fixture. [Fixture and original SQL](../2026-12-15-mobilitydb/README.md) · [BerlinMOD/r workload](https://mobilitydb.github.io/MobilityDB-BerlinMOD/html/ch03s03.html) · [BerlinMOD nearest-neighbor workload](https://mobilitydb.github.io/MobilityDB-BerlinMOD/html/ch01s05.html)

## Reuse trajectory projections inside a nested loop

The planner can wrap a serial nested loop when its join filter or repeatedly scanned input evaluates MobilityDB's `trajectory(trip, false)`. The executor calls the original function at its normal evaluation point and remembers the result for a trip represented by an on-disk TOAST pointer. The first evaluation handles errors and permissions in the native expression. The cache is private to the execution and bounded by half of `work_mem` up to 32 MiB. Inline values and calls after the cache fills still use the native expression. This follows the catalog's QuestDB memoization entry and applies it to repeated immutable subexpressions across join probes.

| Query | Mode | Baseline | Cache | Paired time change |
|---|---|---:|---:|---:|
| BerlinMOD/r Q17, unindexed trips | auto | 1,346.5 ms | 40.9 ms | −96.95% |
| BerlinMOD/r Q17, existing expression GiST | auto | 336.8 ms | 40.6 ms | −87.94% |
| BerlinMOD Q15, exact distance and sort | auto | 1,466.9 ms | 114.2 ms | −92.19% |
| BerlinMOD/r Q17, unindexed trips | force | 1,376.9 ms | 42.9 ms | −96.86% |
| BerlinMOD/r Q17, existing expression GiST | force | 398.4 ms | 41.2 ms | −89.67% |

The medians use nine alternating pairs after two warmup pairs, with `work_mem=128MB`, JIT disabled, and zero parallel gather workers. Q17 matched every per-point count, and Q15 matched 462 ordered rows and exact distances. For unindexed Q17 and auto Q15, EXPLAIN reports 154 native trajectory evaluations and 23,562 cache hits. Indexed Q17 measured 154 evaluations and 3,814 hits. With `force`, Q15 uses VecScan and VecSort and keeps their original evaluation path. An experimental cache installation into VecScan failed the Q15 test and was removed before the release checks. [Timing pairs](trajectory-times.csv)
