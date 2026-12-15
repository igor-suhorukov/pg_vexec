# BerlinMOD in the pg_vexec planner and executor

The local follow-up measures [trajectory reuse through VecScan and VecSort](vector-trajectory.md) and [cached time bounds for unindexed timestamp lookups](temporal-cache.md) against the newer `cbb7bba` baseline.

The comparison runs the same query and indexes against two pg_vexec builds. The reproduction baseline is `6ede859` and the database contains MobilityDB `1fa34b3f24a0d6d52810a436426196e7b9b49dfb` on PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e` with PostGIS 3.7.0. The test uses 154 trips and their unmodified temporal values from MobilityDB's BerlinMOD fixture. [Fixture loader](load-berlin.sql) · [BerlinMOD/r workload](https://mobilitydb.github.io/MobilityDB-BerlinMOD/html/ch03s03.html) · [BerlinMOD nearest-neighbor workload](https://mobilitydb.github.io/MobilityDB-BerlinMOD/html/ch01s05.html)

## Reuse trajectory projections inside a nested loop

The planner can wrap a serial nested loop when its join filter or repeatedly scanned input evaluates MobilityDB's `trajectory(trip, false)`. The executor calls the original function at its normal evaluation point and remembers the result for a trip represented by an on-disk TOAST pointer. The first evaluation handles errors and permissions in the native expression. The cache is private to the execution and bounded by half of `work_mem` up to 32 MiB. Inline values and calls after the cache fills still use the native expression. This follows the catalog's QuestDB memoization entry and applies it to repeated immutable subexpressions across join probes.

| Query | Mode | Baseline | Cache | Paired time change |
|---|---|---:|---:|---:|
| BerlinMOD/r Q17, unindexed trips | auto | 1,346.5 ms | 40.9 ms | −96.95% |
| BerlinMOD/r Q17, existing expression GiST | auto | 336.8 ms | 40.6 ms | −87.94% |
| BerlinMOD Q15, exact distance and sort | auto | 1,466.9 ms | 114.2 ms | −92.19% |
| BerlinMOD/r Q17, unindexed trips | force | 1,376.9 ms | 42.9 ms | −96.86% |
| BerlinMOD/r Q17, existing expression GiST | force | 398.4 ms | 41.2 ms | −89.67% |

The medians use nine alternating pairs after two warmup pairs, with `work_mem=128MB`, JIT disabled, and zero parallel gather workers. Q17 matched every per-point count, and Q15 matched 462 ordered rows and exact distances. For unindexed Q17 and auto Q15, EXPLAIN reports 154 native trajectory evaluations and 23,562 cache hits. Indexed Q17 measured 154 evaluations and 3,814 hits. With `force`, Q15 uses VecScan and VecSort and keeps their original evaluation path. [Timing pairs](trajectory-times.csv)

At the default `work_mem=4MB`, the cache retains part of the input. The median for unindexed Q17 fell from 1,338.9 to 462.9 ms, and Q15 fell from 1,457.7 to 620.5 ms across five pairs in auto. Both answers matched.

## Find the temporal GiST condition in BerlinMOD/r Q3

Q3 filters trips using `valueAtTimestamp(trip, instant) IS NOT NULL`. When the relation already has a matching GiST, the planner derives a singleton time-span condition for the index. The original expression still checks the exact result, so exclusive endpoints and gaps between sequences retain their original behavior. The derived bound handles NULL and nonfinite timestamps without calling MobilityDB's span constructor on them. The rewrite is limited to plain inner joins and checks the current role's permissions on the inferred functions. It uses MobilityDB's existing GiST filter and exact recheck with the same SQL and schema on both builds. [Original Q3 SQL](berlin-rq3-baseline.sql)

| Mode | Baseline median | Inferred GiST median | Paired time change |
|---|---:|---:|---:|
| auto | 169.5 ms | 5.0 ms | −97.05% |
| force | 169.1 ms | 5.2 ms | −96.95% |

Each mode ran nine alternating pairs with two warmups and returned the same 131 ordered positions on both builds. The base plan tested the exact expression as a nested-loop join filter. The candidate used 77 GiST probes and evaluated the exact expression only on selected trips. The finite and nonfinite timestamp fixture also checks a sequence gap, an exclusive endpoint, a temporal instant, NULL inputs and a role without EXECUTE on the span helper. [Timing pairs](time-index-times.csv) · [Edge cases](temporal-edges.sql)

## Release checks and reproduction

The measurements used `01cf114`. The reproduction baseline `6ede859` has the same `modules/` and `include/` trees, so the comparison isolates the new planner and executor code. PostgreSQL ran all 243 scheduled tests in `off`, `auto` and `force`. The output files matched byte for byte in each mode. PostGIS 3.7.0 ran 137 core tests and two uninstall checks in each mode, with matching core outputs and the same upstream expectation differences. The no-WHERE smoke test catches a planning crash exposed by the first regression run and fixed before the final builds.

| Release suite, median paired wall time | off | auto | force |
|---|---:|---:|---:|
| PostgreSQL REL_19_STABLE | −2.49% | −1.89% | +0.05% |
| PostGIS 3.7.0 | +0.56% | +2.84% | +0.22% |
| PostGIS database active time | +0.84% | +0.96% | +0.51% |

Build the [same PostgreSQL and PostGIS releases](../2026-12-14-clickbench-parquet/README.md#reproduction) on two private installations. Use the baseline revision on one and apply the two BerlinMOD engine commits on the other. Build MobilityDB against that PostgreSQL installation. The tested MobilityDB checkout requires two composite type declarations to precede their first use in the generated install SQL. The archive contains the adjustment in `scripts/repair.py` and SHA-256 hashes for the input data.

In each fresh test database, install `postgis`, `mobilitydb`, `vexec` and `vexec_postgis` with the vexec libraries preloaded. Use the MobilityDB checkout's `meos/examples/data/berlinmod_trips.csv`, with an absolute path readable by the server.

```sh
psql -X -v ON_ERROR_STOP=1 -v berlin_csv=/path/to/berlinmod_trips.csv -f load-berlin.sql
```

The loader creates the two GiST indexes and an analyzed `berlin_unindexed` copy for the Q17 control. The archived drivers use the checked-in [Q17](berlin-rq17.sql), [Q15](berlin-q15-baseline.sql) and [Q3](berlin-rq3-baseline.sql) queries, and compare answers before timing. The archive also holds the full plans, test output hashes and ClickBench query settings. Run `python3 verify.py` in this directory to check the saved measurements. [Measurement archive](measurements.zip)

ClickBench ran all 43 queries against 10 million Parquet rows with Arrow batches and 16 workers. All operator signatures matched. The sum of per-query medians moved from 1,997.6 to 2,011.4 ms (+0.69%) over nine pairs. Q27 initially measured +22.90% and then +15.41% with server order reversed. Running the same baseline binary on both servers measured +5.99% between instances. Swapping the vexec binaries between the original instances measured −0.97% for the candidate over 31 pairs. The largest repeated Q27 difference did not follow the candidate binary. The archive has individual timings for the initial comparison, the reversed-order run, the same-binary control and the binary swap.
