# Local MobilityDB geography nearest-neighbor timings

The next optimization after [temporal join-filter reuse](../2026-12-15-mobilitydb-local/README.md) is to reuse the geographic trajectory across correlated `|=|` probes. Prioritizing TOASTed trajectories made reuse effective at the default 4 MB `work_mem`, and applying it to exact index rechecks improved indexed queries. The executor applies all three changes automatically with the default shared-expression setting.

| Change | Representative measured improvement |
|---|---:|
| [Memoize the trajectory projection](geography-projection.md) | 37.28% faster for a scan at 32 MB |
| [Prioritize on-disk TOAST values](toasted-trajectories.md) | 25.64% faster for a scan at 4 MB |
| [Reuse projections in exact ordering rechecks](index-rechecks.md) | 31.56% faster with GiST and 30.92% faster with SP-GiST at 4 MB |

All percentages are median differences of paired execution times. Each row compares its change to the immediately preceding build. The measurements use local queries with JIT and parallel gather disabled. The cache preserves MobilityDB's distance semantics and PostgreSQL's ordering rules.

## Original MobilityDB regression query

The `074_tpoint_indexes_tbl` test runs 30 geography probes against `tbl_tgeogpoint3d_big`, rounds the five nearest distances to three decimal places, and compares the results across scan and index plans. The table below times that SQL on its original fixture with 4 MB `work_mem` in `auto`. Each measurement alternates the baseline and the three-change build on the same CPU for five timed pairs after two warmup pairs. All 30 output rows matched in each case.

| Access path | Baseline median | Combined median | Median paired change |
|---|---:|---:|---:|
| Sequential scan | 5,545.50 ms | 3,840.31 ms | −30.75% |
| GiST | 3,229.86 ms | 2,236.69 ms | −30.71% |
| SP-GiST quadtree | 2,732.62 ms | 1,854.03 ms | −32.91% |
| SP-GiST k-d tree | 2,695.23 ms | 1,879.27 ms | −29.25% |

## Full MobilityDB suite

All 190 test output files matched the baseline byte for byte in both `auto` and `force`. Both builds had the same upstream expected-output differences, one in `auto` and four in `force`.

| Matched suite run | Baseline | Combined |
|---|---:|---:|
| `074_tpoint_indexes_tbl`, `auto` | 33.11 s | 19.12 s |
| `074_tpoint_indexes_tbl`, `force` | 38.43 s | 19.23 s |
| Full suite, `auto` | 138.94 s | 148.78 s |
| Full suite, `force` | 170.00 s | 138.46 s |

The matched runs used separate sets of six physical cores at the same time and exchanged core sets between modes. These are single observations per mode. Full-suite wall times varied with load. In the matched `auto` run, for example, the combined build spent over twice as long in the unrelated `044_tbigint_indexes_tbl` and `044_tfloat_indexes_tbl` tests. The paired SQL timings above isolate the geography changes.

## Release workload checks

All 243 PostgreSQL output files and 137 PostGIS 3.7.0 core output files matched byte for byte in `off`, `auto`, and `force`. PostGIS also ran its two uninstall checks. Both builds reported the same set of differences from upstream expected output.

| Median paired change | `off` | `auto` | `force` |
|---|---:|---:|---:|
| PostgreSQL wall time | −1.81% | −22.35% | −3.17% |
| PostGIS wall time | −0.53% | +3.24% | +6.27% |
| PostGIS database active time | +0.82% | +1.50% | +8.01% |
| PostGIS wall time after swapping binaries |  | −6.17% | −3.06% |
| PostGIS database active time after swapping binaries |  | −4.94% | +1.61% |

The release suites used three timed pairs per mode after warmup. In the PostGIS follow-up, the same two binaries exchanged servers, and the client and server ran on separate cores.

ClickBench ran all 43 queries on 10 million Parquet rows in `force` with Arrow batches and 16 workers. The operator signatures matched in both binary placements. Across nine timed pairs, the sum of per-query medians went from 2,413.80 to 2,421.29 ms (+0.31%). With the binaries swapped, it went from 2,323.28 to 2,330.93 ms (+0.33%). The Parquet SHA-256 was `166352e123c67b7909f82441a64a078aec314803a7d64ebac32b1c2e9aa72388`.

Q03 and Q15 received a follow-up because they were slower in both full ClickBench comparisons. On one fixed instance with alternating binaries and 168 timed repetitions per build and query, Q03 moved from 4.624 to 4.351 ms (−5.91%). Q15 moved from 47.327 to 47.689 ms (+0.76%).

## Workload and reproducibility

The MobilityDB measurements start at pg_vexec `54c21e4`, which already contains the earlier temporal join-filter changes. Release checks compare the three changes together against `c8412ec`, which includes the newer numeric and batch aggregation commits. Both use PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0, and MobilityDB at `1fa34b3f24a0d6d52810a436426196e7b9b49dfb`.

Build the same CMake-generated 190-test MobilityDB schedule with the temporal, geo, JSONB, and network-point modules. Use the original `pg_regress` inputs. Preload `postgis-3,vexec_postgis,vexec` and set `vexec.mode`, `jit=off`, and `max_parallel_workers_per_gather=0` in the temporary-instance configuration. The [BerlinMOD build notes](../2026-12-15-berlinmod-executor/README.md#release-checks-and-reproduction) describe the two composite declaration adjustments for this MobilityDB revision.

The [measurement archive](measurements.zip) contains the paired query inputs, plans, result arrays, execution times, regression result hashes, and ClickBench operator signatures. Arm 0 is the baseline in the paired timing CSVs. Negative rounds are warmups.
