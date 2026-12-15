# Single-node TPC batch execution

The baseline was pg_vexec `b24661c` on assertion-free PostgreSQL 19 `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. The combined candidate applies the three changes below to that baseline. Both installations used analyzed copies of the same DuckDB 1.5.5 scale factor 1 heap fixtures on an AMD Ryzen 9 9955HX3D. The primary runs used one physical core, `vexec.mode=auto`, 64 MB `work_mem`, and JIT off. TPC timing includes a local psql connection and result transfer. The builds alternated on that core after one warmup pair. Each change in the table was measured on its own.

| Commit | Change | Query | Baseline median | Candidate median | Measured pairs |
| --- | --- | --- | ---: | ---: | ---: |
| `01b9a63` | Cost a folded projection as aggregate batch input | TPC-DS Q36 | 548 ms | 235 ms | 7 |
| `01b9a63` | Cost a folded projection as aggregate batch input | TPC-DS Q67 | 1,895 ms | 1,190 ms | 9 |
| `01b9a63` | Cost a folded projection as aggregate batch input | TPC-DS Q23 | 2,148 ms | 1,543 ms | 7 |
| `a1d39c4` | Use smaller arenas in retained hash build batches | TPC-H Q12 | 684 ms | 519 ms | 9 |
| `a1d39c4` | Use smaller arenas in retained hash build batches | TPC-DS Q7 | 298 ms | 266 ms | 9 |
| `c8412ec` | Write scaled integers directly as PostgreSQL Numeric digits | TPC-H Q18 | 935 ms | 862 ms | 7 |
| `c8412ec` | Write scaled integers directly as PostgreSQL Numeric digits | TPC-DS Q23 | 1,621 ms | 1,559 ms | 7 |

## Keep projected aggregate inputs in batches

The algorithm catalog's pg_vexec analysis treats row delivery and row-to-batch conversion as planner costs that a vector consumer can avoid. PostgreSQL folds a dummy projection into a projection-capable child. The aggregation planner now credits the batch input for that shape when the target consists of columns or constants and the scan can still produce batches. Q67 switched the first ROLLUP level from a GroupAggregate over a 64,280 kB external sort to a Vec HashAggregate with 342,408 groups and 102,433 kB reported memory. Q36 now hashes the CTE's groups directly from the join's batches. Start with this costing change for grouped single-node workloads. [Planner source](../../../modules/vexec/plan/agg.c)

## Keep short varlena build payloads in memory

The catalog's pg_vexec hash and dense join entries and DuckDB's hybrid radix join entry describe the transition from a resident build to a spill. At the same query and memory settings, Q12 allocated a separate arena for each 1,024-row build batch. The original 64 KiB allocation left substantial unused space for short order priorities. A 16 KiB minimum for compact build batches kept the 1.5 million-row build resident. The baseline spilled 32 partitions and 1,530,988 rows, with 9,137 temporary blocks read and another 9,137 written. The candidate's build reported 108,272 kB and used the direct integer join representation. Allocations grow to accommodate larger values. [Batch source](../../../modules/vexec/batch/batch.c)

The original Q12 at 128 MB `work_mem` independently confirmed the benefit of avoiding the spill, going from 659 to 511 ms. An explicit materialization of filtered lineitems let the join build on 30,988 rows, moving the median from 653 to 433 ms. Trials that adjusted build-side and spill costing produced much smaller gains on the original SQL and kept the same build side.

## Emit PostgreSQL Numeric digits directly

The catalog's scaled Numeric kernel entry identifies where exact arithmetic can remain in a scaled integer. The candidate removes per-decimal-digit work when materializing a PostgreSQL Numeric from that representation. It extracts base-10,000 groups and aligns the lowest group with a bounded digit calculation. The original and candidate each matched PostgreSQL text results for 43 grouped sums and averages covering scales 0 through 38, zero, NULL, and both signed 128-bit limits. A direct encoder call also matched PostgreSQL's binary representation for all 66,963 value and scale combinations on each build. [Numeric source](../../../modules/vexec/batch/numeric.c)

## Combined TPC validation

Both builds matched DuckDB's output on all 22 TPC-H and 99 TPC-DS queries in the warmup and both measured sweeps. The combined time for TPC-H improved from 12.176 to 11.263 seconds (7.50%) and from 12.136 to 11.507 seconds (5.18%). TPC-DS improved from 51.039 to 46.087 seconds (9.70%) and from 50.276 to 46.335 seconds (7.84%). Six static plans changed, and all six were faster in the sweeps.

With two local workers enabled, the five-pair median changes were −1.56% for Q67 and +1.65% for Q18. Q12 used PostgreSQL's Parallel Hash Join in both builds. Its median paired increase fell from 2.82% to 0.58% in the 11-pair reversed-build run. The serial Q26 and Q90 retests initially showed paired increases of 3.56% and 10.09%. Swapping the binaries between servers produced −2.88% and +0.02% respectively. Two baseline binaries measured −5.99% and +2.55% on those same queries and servers.

## Release validation

All 243 PostgreSQL parallel-schedule outputs and 137 PostGIS 3.7.0 core outputs matched byte for byte in `off`, `auto`, and `force`. Both builds produced the same differences against upstream expected output. The PostGIS runs also included two uninstall checks. Commit `dcd8a18` updates the pg_vexec source test's reported join memory from 110 kB to 62 kB, the sole diff in the test. With that update, all 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS integration tests passed.

| Median paired change | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL wall time | −0.13% | +0.62% | −2.83% |
| PostGIS wall time | +0.42% | +2.65% | +1.24% |
| PostGIS database active time | +0.39% | +2.63% | +1.63% |
| PostGIS wall time, reverse-order repeat | | −3.42% | −1.25% |
| PostGIS database active time, reverse-order repeat | | −3.27% | −0.88% |

The release sweeps used three measured pairs per mode. The reverse-order PostGIS repeats used five measured pairs per mode. Swapping the binaries between PostGIS servers gave a five-pair `force` change of +0.13% wall time and +0.21% active time. A four-pair same-binary control on those servers measured +0.08% and +0.18%. Each run also included a warmup pair.

ClickBench 10M matched all 43 operator signatures in both binary assignments. The sum of per-query execution-time medians increased from 2,974.215 to 2,975.311 ms (+0.04%) in the first run and from 4,014.912 to 4,058.843 ms (+1.09%) after swapping servers. The same-binary control increased by 0.10%. All three used nine measured pairs per query. In the targeted Q10 rerun, alternating the candidate between servers and restarting both between blocks gave a median paired change of −0.04% across 66 pairs, with each build faster in 33 pairs.

## Reproduction

Run `python3 verify.py` in this directory to check the recorded answer comparisons, plan signatures, regression manifests, and timing summaries. The archive contains the unrounded timings, plans, driver scripts, materialized Q12 diagnostic SQL, and catalog and fixture fingerprints. [Measurement archive](measurements.zip)

The TPC driver uses the repository's fixture generator and answer comparator on identical analyzed heaps. ClickBench uses the 10-million-row Parquet fixture, Arrow batches, and 16 requested workers in `force` mode. The release drivers compare both builds locally in all three execution modes. [TPC fixture generator](../../../test/tpc/tpc.py), [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py), [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py)
