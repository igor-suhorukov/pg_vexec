# BerlinMOD/r Q3 without a temporal GiST index

The local algorithm catalog's `mobilitydb.spatial_gist_search` entry describes STBox filtering before exact spatial and temporal evaluation. The `questdb.memo` entry describes reusing expression results. For a nested-loop join filter, pg_vexec caches the first and last timestamps of a TOASTed temporal value once per execution. A probe outside those bounds returns NULL without fetching the trip again. The original `valueAtTimestamp` handles boundaries, gaps and interpolation. The cache gets bounds through MobilityDB's accessors and uses the original expression when the executing role lacks permission to call either accessor.

The screen began at `7cc70f3` and compared three ways to handle the unindexed query at 4 MB `work_mem`. An additional SQL `AND` predicate left the expensive evaluation in the plan and took roughly 183–189 ms. Putting the same guard inside `CASE` took 39–40 ms. Caching entire detoasted temporal values saved about 16% at 4 MB and about 95% at 128 MB. The timestamp cache below kept all 154 entries in about 20 KiB, making the gain available at the default memory setting. [SQL screen](temporal-sql-screen.csv) · [Whole-input cache screen](temporal-input-screen.csv)

The final candidate includes the [vector trajectory cache](vector-trajectory.md) and uses the same build, fixture, clean `cbb7bba` baseline, and alternating nine-pair protocol. For the unindexed case, substitute `berlin_unindexed` for `berlin_trips` in the [original Q3 query](berlin-rq3-baseline.sql). Both builds returned the same 131 ordered positions. At 4 MB, `EXPLAIN ANALYZE` reported 154 cached bounds and 11,574 probes outside them. The [edge test](temporal-cache-edges.sql) exercises out-of-line trips, a sequence gap, an exclusive endpoint, a temporal instant, NULLs, infinities, denied accessor permission, and a view over an extension schema the caller cannot use directly.

| Query and mode | `work_mem` | Baseline median | Candidate median | Median paired change |
|---|---:|---:|---:|---:|
| Unindexed Q3 auto | 4 MB | 191.3 ms | 11.0 ms | −94.20% |
| Unindexed Q3 force | 4 MB | 192.2 ms | 11.4 ms | −94.05% |
| Unindexed Q3 auto | 128 MB | 191.4 ms | 10.8 ms | −94.37% |
| Unindexed Q3 force | 128 MB | 192.1 ms | 11.2 ms | −94.14% |
| Indexed Q3 auto | 128 MB | 5.33 ms | 5.32 ms | −0.26% |
| Indexed Q3 force | 128 MB | 5.49 ms | 5.49 ms | +0.18% |
| Q15 force | 128 MB | 1,594.9 ms | 120.4 ms | −92.46% |
| Indexed RQ17 force | 128 MB | 43.0 ms | 42.9 ms | −0.78% |

[Raw paired timings](temporal-cache-times.csv)

## Release regression checks

The controls isolate the two BerlinMOD changes on `cbb7bba` with identical PostgreSQL `REL_19_STABLE`, PostGIS 3.7.0, and Parquet binaries. All 243 PostgreSQL test outputs and 137 PostGIS core outputs matched the baseline byte for byte in each mode. PostGIS also ran two uninstall checks in each run. Both builds recorded the same upstream expected-output differences.

| Suite, median paired change | off | auto | force |
|---|---:|---:|---:|
| PostgreSQL wall time | −1.06% | +0.18% | −3.08% |
| PostGIS wall time | +0.01% | +8.25% | −0.81% |
| PostGIS database active time | −0.23% | +9.85% | −0.96% |

Five follow-up PostGIS `auto` pairs swapped the binaries between instances and pinned the client and server to separate cores. They measured +0.25% wall time and +0.20% database active time.

ClickBench ran all 43 queries on 10 million Parquet rows with Arrow batches and 16 workers. Each query kept the same operator signature. The sum of per-query medians went from 2,362.1 to 2,376.4 ms (+0.60%) over nine pairs, then from 2,372.2 to 2,369.9 ms (−0.10%) over nine pairs with the binaries swapped between instances.

Q24 initially measured +13.69% and +5.42% on the full-suite runs. The isolated 31-pair comparisons measured −2.82% in the original instance order and −1.35% with the binaries swapped. The same baseline binary measured +1.78% between the two instances over 31 pairs. [Release measurements and matching output hashes](local-release-measurements.zip)
