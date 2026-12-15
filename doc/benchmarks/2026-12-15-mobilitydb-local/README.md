# Local MobilityDB regression timings

The profile selected [within-distance result reuse](within-distance.md) first, then applied the same technique to repeated `tContains`, `tDisjoint`, and `tIntersects` calls. Each identical call shares one result within a nested-loop filter evaluation. Distinct predicates retain independent results. The [relationship edge test](relationship-filter-edges.sql) exercises two predicate groups in one filter and compares the output against `off`.

The clean baseline is `048b58f`. The builds used PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0, and MobilityDB 1.4.0 at `1fa34b3f24a0d6d52810a436426196e7b9b49dfb`. The 190-test configuration includes the temporal, geo, JSONB, and network-point modules. The full runs used the generated MobilityDB schedule on the same eight CPU cores, with JIT and parallel gather disabled. The focused comparisons pin both servers to the same CPU and alternate the order of execution.

| MobilityDB wall time | Baseline | Combined candidate |
|---|---:|---:|
| Full `auto` suite | 270.1 s | 155.5 s |
| Full `force` suite | 294.3 s | 137.5 s |
| `079_tgeo_deprecated_tbl` in `auto` | 195.3 s | 42.0 s |
| `079_tgeo_deprecated_tbl` in `force` | 216.6 s | 38.7 s |

Each full suite result is one observed run. All 190 output files matched the baseline byte for byte in both enabled modes. Upstream expected-output comparisons reported the same one difference in `auto` and four in `force` on the two builds. The baseline `off` run passed all 190 expected-output comparisons.

The two full-size `tDwithin` statements together took 189.8 s on the baseline and 39.2 s on the `auto` candidate. In `force` they took 210.7 s and 36.0 s.

The relationship experiments isolate the second change by comparing it to the within-distance build. The five original statements each evaluate 1,000 pairs. Each candidate plan reused 5,000 calls. The medians cover nine alternating timed pairs after two warmup pairs.

| Predicate | First operand | Baseline median | Candidate median | Median paired change |
|---|---|---:|---:|---:|
| `tContains` | Geometry | 979.1 ms | 177.8 ms | −81.63% |
| `tDisjoint` | Geometry | 902.3 ms | 163.9 ms | −82.86% |
| `tDisjoint` | Temporal point | 859.5 ms | 133.5 ms | −83.43% |
| `tIntersects` | Geometry | 813.4 ms | 159.0 ms | −82.12% |
| `tIntersects` | Temporal point | 841.0 ms | 131.8 ms | −84.06% |

[Relationship paired timings](relationship-times.csv)

The fixture comes from the pinned MobilityDB checkout. Use the CMake-generated test inputs and schedule and the original `pg_regress` command in `mobilitydb/test/scripts/regress.cmake`. Preload `postgis-3,vexec_postgis,vexec`, set `vexec.mode`, `jit=off`, and `max_parallel_workers_per_gather=0` in the temporary-instance configuration, and preserve the upstream locale and timestamp settings. The [BerlinMOD reproduction notes](../2026-12-15-berlinmod-executor/README.md#release-checks-and-reproduction) include the build adjustment for the two composite type declarations in this MobilityDB revision.

The SQL screening runs also measured explicit bounding-box filtering and materialized trajectories. The boxing experiments on `aDisjoint` and `eIntersects` took about the same time as the original predicates. Materializing trajectories for an unindexed nearest-neighbor query on homogeneous 3D input went from 3,214 to 1,878 ms over five pairs. The direct `nearestApproachDistance(...) IS NOT NULL` variant received less than a 1% gain in its corresponding experiment. [SQL screening times](sql-screen-times.csv)

## Release regression checks

All 243 PostgreSQL output files and 137 PostGIS 3.7.0 core output files matched the baseline byte for byte in `off`, `auto`, and `force`, both for the within-distance build and for the combined build. PostGIS also ran two uninstall checks per mode. All builds recorded the same upstream expected-output differences.

| Suite, median paired change for both changes | off | auto | force |
|---|---:|---:|---:|
| PostgreSQL wall time | −2.71% | +1.46% | −17.42% |
| PostGIS wall time | +15.09% | +0.18% | +2.77% |
| PostGIS database active time | +10.66% | +0.31% | +2.37% |

The PostGIS follow-ups swapped the binaries and pinned the client and server to separate cores. The `off` run measured +0.34% wall time and +0.07% database active time over five timed pairs. The `force` run measured +0.34% wall time and +0.16% database active time over three pairs.

ClickBench ran all 43 queries on 10 million Parquet rows with Arrow batches and 16 workers. The operator signatures matched in both placements. Over nine pairs, the sum of per-query medians moved from 1,956.4 to 1,948.0 ms (−0.43%). With the binaries swapped, the sum went from 1,990.0 to 2,010.1 ms (+1.01%).

The isolated Q12 comparisons over 41 pairs measured +4.66% and −1.69% in the two placements. Q20 measured 2.257 and 2.261 ms in the swapped comparison. On one fixed instance with alternating binary order and 168 timed queries per build, its median moved from 2.048 to 1.924 ms. [Full run logs, output hashes, and release timings](measurements.zip)
