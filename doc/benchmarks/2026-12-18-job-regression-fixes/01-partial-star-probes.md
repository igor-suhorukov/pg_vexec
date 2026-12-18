# Preserve parallel runtime-filter probes on independent join keys

December 18, 2026. Baseline pg_vexec revision `0fae6328d89f3de53b19f299d406049f9fe0d137`. PostgreSQL 19 `REL_19_STABLE` revision `29552d60514c85a069245110f3754f21ea8be32e`, GCC 14.2. The original JOB fixture and indexed SF1 SSB fixture were physically cloned after ANALYZE. SSB used 64 MiB work_mem, JIT off and a limit of two workers for the parallel tests. The fact table has 6,001,215 rows and B-tree indexes on each dimension key.

## Scope of the cost adjustment

The baseline's indexed-probe test could withhold the credit for a selective private parallel hash build, even when the only selective dimension was the build itself. The resulting plan could use a native parallel Seq Scan over the whole fact table. In the original 3.4 scalar reproduction the credited plan emitted about 19,492 rows per participant from the fact scan, while the uncredited plan emitted 2,000,405.

Several candidate rules were screened on all 113 JOB queries and 52 SSB query/worker combinations.

| Candidate | Changed JOB plan structures | Parallel SSB reproductions restored | Serial SSB plan structures changed |
| --- | ---: | ---: | ---: |
| Exclude current build and limit suppression to 32 build rows | 2 | 6 | 1 |
| Retain credit for all partial probes, exclude current build | 9 | 6 | 0 |
| Retain credit for partial builds above 32 rows, exclude current build | 2 | 6 | 0 |
| Retain credit for partial builds above 32 rows | 3 | 6 | 0 |
| Require a multi-relation equivalence class on the probe for partial suppression | 0 | 6 | 0 |

The third candidate increased JOB 26b from 71.827 to 92.753 ms across seven measured pairs. The alternative that uses the join structure instead of a fixed build cardinality preserves every JOB plan, including their intermediate estimates. All serial SSB estimates and plan structures are identical. The existing partial-path selectivity, uniqueness and memory requirements continue to apply. Independent star-schema keys let each worker perform early filtering even when the fact table has supporting indexes. Join graphs with shared equality keys retain the previous cost adjustment.

## Measured SSB results

Seven pairs per query in each library assignment, with OFF answer checks and alternating execution order. Medians pool the 14 executions per library.

| Two-worker scalar query | Baseline AUTO (ms) | Fixed AUTO (ms) | Time change |
| --- | ---: | ---: | ---: |
| 3.3, customer only | 112.990 | 37.331 | −66.96% |
| 3.3, supplier only | 117.662 | 41.052 | −65.11% |
| 3.3, both dimensions | 98.761 | 39.736 | −59.77% |
| 3.4, customer only | 105.279 | 44.944 | −57.31% |
| 3.4, supplier only | 108.264 | 44.400 | −58.99% |
| 3.4, both dimensions | 103.767 | 49.166 | −52.62% |

All 84 measured parallel pairs are faster. All 24 query/worker/assignment answer comparisons match OFF. All 13 original grouped SSB queries retain their plans at both worker limits. Serial timings varied with shared-buffer residency and preserved the original plan cost and shape. The serial 3.3 candidate took 62.594 ms (the earlier investigation measured the baseline at 56.150 ms on a different run).

The deterministic regression fixture uses a two-million-row fact table with three independent dimension keys and a single selective dimension (100 selected keys out of 10,000). The baseline chooses a parallel Seq Scan and native Hash Join, while the candidate chooses a parallel VecScan and VecHashJoin. The SQL test asserts the partial vector plan and checks the complete sum against OFF.

## Regression guards

The exact candidate was tested against 0fae632 using two measured pairs after warmup for PostgreSQL 19 and PostGIS 3.7.0. All 243 PostgreSQL output files and all 139 PostGIS results are identical in each mode. The existing PostgreSQL failure counts (OFF/AUTO/FORCE 0/31/86) and PostGIS counts (0/3/9) are identical. ClickBench 10M Parquet used five measured pairs per query with 16 workers requested. All 43 answers and plan signatures match in AUTO and FORCE.

| Suite | Mode | Wall or summed median time change | Database active time change |
| --- | --- | ---: | ---: |
| PostgreSQL 19 | OFF | +0.05% | — |
| PostgreSQL 19 | AUTO | +0.11% | — |
| PostgreSQL 19 | FORCE | +0.47% | — |
| PostGIS 3.7.0 | OFF | −1.07% | −1.00% |
| PostGIS 3.7.0 | AUTO | +0.97% | +0.25% |
| PostGIS 3.7.0 | FORCE | −0.14% | −0.002% |
| ClickBench 10M | AUTO | +0.08% | — |
| ClickBench 10M | FORCE | −0.11% | — |

All 55 extension regression tests passed, including the new partial star-probe test.

[Raw timing pairs, plans, reproductions, answer checks and regression manifests](01-measurements.tar.gz)
