# ASOF on PostgreSQL 19

The follow-up experiments cover [per-symbol search](../2026-12-21-asof/README.md) and [batching and ordering the quote input](../2026-12-21-asof-build/README.md). The SQL and eligibility checks still apply. The forward index scan described below was part of the original implementation.

The baseline is pg_vexec `0384f95`. The test checkout started at `5001bfb`, which added only `doc/vexec_improvements_plan_13_12_26.md` to that revision. The candidate adds [VecAsOfJoin](../../../modules/vexec/exec/asof.c), **off by default**. The [archive](measurements.zip) contains per-round timings, representative JSON plans, extension test logs and release comparison manifests. Recompute the tables with `python3 doc/benchmarks/2026-12-14-asof/summarize.py`.

## Using the experimental operator

Run this on analyzed heap tables. Check that the plan says `Custom Scan (VecAsOfJoin)`, `ASOF Search: batched upper bound`, and reports probe batches.

```sql
BEGIN;
SET LOCAL vexec.mode = auto;
SET LOCAL vexec.enable_asof_join = on;
SET LOCAL max_parallel_workers_per_gather = 0;
EXPLAIN (ANALYZE, VERBOSE, BUFFERS, TIMING OFF)
SELECT t.*, q.price
FROM trades t
LEFT JOIN LATERAL (
    SELECT price
    FROM quotes q
    WHERE q.symbol = t.symbol AND q.ts <= t.ts
    ORDER BY q.ts DESC
    LIMIT 1
) q ON true;
ROLLBACK;
```

The first implementation accepts a serial, top-level left lateral join. Both symbols must be non-null `integer` columns. Both times must be non-null and of the same type, either `bigint`, `timestamp` or `timestamptz`. The right side must have an immediate unique ascending B-tree on `(symbol, ts)` with standard operator classes. The one projected quote value must be a pass-by-value column, such as `integer` or `double precision`. It may be NULL. Use simple column projections.

The planner checks the actual parameterized backward index scan under Limit and the unfiltered VecScan, after PostgreSQL has assigned parameters and permissions. An extra filter, row security, a partial index, a different comparison, a plan with Memoize, Index Only Scan or Sort, or a small probe can leave the original plan in place. The opt-in setting is read at planning time. The wrapper retains the nested loop's estimated costs. They do not estimate the new algorithm. Automatic cost-based selection remains open.

The index supplies the sorted quote array in one forward scan. Each probe batch searches for the last pair at or before its own pair, advancing 16 independent binary searches together. A predecessor with the wrong symbol produces NULL. This preserves the probe order and multiplicity. Neither input needs an extra sort. The cost is O(M + N log M) for M quotes and N trades. The array uses 24 bytes per reserved row on this build. The planner declines if the estimate exceeds the probe estimate or the array budget. If a cached plan or stale statistics exceed `work_mem` at execution, the original nested loop can start from the first trade. It remains visible in EXPLAIN even when only its VecScan ran. A failed build can cost an extra partial read.

### Measured ASOF results

[asof.py](asof.py) alternates both settings in the same backend and checks the complete result multiset against `vexec.mode=off` twice per case. All 13 measured pairs followed two warmups. Times are median server execution milliseconds, including the quote scan. Inputs were warm temporary tables. The PostgreSQL column uses a repeat on a dedicated backend CPU. The Arrow column uses a separate run. Other CPUs were running release tests.

| Workload | Indexed LATERAL → ASOF, PostgreSQL batches | Arrow batches |
|---|---:|---:|
| 100k trades, 20k quotes, 128 symbols, time order | 129.372 → 6.026 | 132.939 → 6.048 |
| Same, shuffled trades | 134.740 → 11.845 | 140.373 → 12.671 |
| Same, trades ordered by symbol and time | 125.898 → 5.901 | 128.812 → 6.054 |
| One symbol | 206.175 → 5.267 | 212.365 → 5.741 |
| 4,096 symbols | 51.788 → 5.757 | 54.278 → 5.748 |
| 2k quotes | 57.963 → 4.016 | 61.413 → 4.273 |
| 100k quotes, shuffled trades | 212.989 → 20.919 | 217.869 → 20.527 |

All seven eligible cases won every measured pair in both series. In the first row index searches fell from 100,000 to one, local buffer hits from 201,658 to 16,839, and 25 batches used a 480,000-byte quote array. The initial PostgreSQL series overlapped other benchmarks on the same cores and ranged up to 423.347 ms for the one-symbol reference. It is retained separately in the archive.

With 500 trades the unchanged plan took 0.645 → 0.644 ms. With 128 kB of work_mem it took 128.994 → 128.475 ms. Without the index a reduced 12k by 128 case kept the native per-probe sort and took 44.447 → 44.511 ms. These controls measure enabling the setting. They do not show a win without an index. The [regression test](../../../modules/vexec/sql/vexec_asof.sql) also covers duplicates, unmatched keys, extreme times, NULL values, empty input on the right, unsupported shapes, cached plans and fallback after stale statistics.

## Regression checks

The final build passed all 51 pg_vexec tests, 12 metamorphic cases and 15 vexec_postgis tests. The extended cached-plan and row-security test also passed separately with `vexec.debug_check_plans=on`. PostgreSQL ran the 243-test parallel schedule from `REL_19_STABLE`. PostGIS 3.7.0 ran 137 core SQL scripts and two uninstall checks. Optional modules, upgrades, interruption, slow and loader utilities were outside that release run.

All captured outputs matched byte for byte between builds, including warmups. Upstream expectations still differed for 31 PostgreSQL tests in auto and 86 in force, and 3 and 9 PostGIS tests respectively. Both passed in off. PostGIS output matched off after normalizing the two vector scan labels.

Median elapsed seconds exclude the warmup. Percentages are medians and inclusive quartiles of paired time changes. Positive means slower. The two fresh PostGIS series reversed the starting order and used another CPU pair.

| Release suite | Mode | Pairs | Baseline → candidate, s | Paired median | P25 to P75 |
|---|---|---:|---:|---:|---:|
| PostgreSQL | auto | 5 | 5.182 → 5.096 | −0.57% | −1.66 to +2.98% |
| PostgreSQL | force | 5 | 5.454 → 5.402 | −1.52% | −2.05 to −0.65% |
| PostgreSQL | off | 5 | 5.189 → 5.226 | +0.68% | −0.65 to +2.07% |
| PostGIS | auto | 5 | 8.239 → 8.442 | +2.44% | −1.99 to +3.07% |
| PostGIS, fresh | auto | 7 | 7.439 → 7.423 | −0.22% | −0.93 to −0.15% |
| PostGIS | force | 5 | 8.383 → 8.378 | −1.28% | −1.75 to −0.06% |
| PostGIS | off | 2 | 8.429 → 8.674 | +2.91% | +2.58 to +3.24% |
| PostGIS, fresh | off | 4 | 7.926 → 7.900 | −0.37% | −0.50 to −0.23% |

These are measurements on a shared host. Relative wall time varied even in off. A small regression cannot be excluded.

The first binary linked the new object alongside the other join executors. Two 100-pair runs showed `like_prefix` and `like_sparse` slower by 1.8–2.9%. Same-build and reversed-order controls also showed variability. Linking the new object last reduced both changes to within 1.5% on each 100-pair recheck. This is an empirical build choice. The cause of the variation was not established. Earlier measurements are in `prototype/`.

Two 382-query sweeps and two nine-query spatial sweeps with ASOF disabled had identical results and node lists. Median paired ratios were 1.00031 and 1.00182 for general SQL, 0.99746 and 0.99986 for spatial. Nine general cases exceeding +1.5% twice were repeated for 100 pairs on each CPU. Only `point` exceeded +1.5% in both repeats. The raw median was 0.0025 ms on both builds and the candidate won 50 of 100 pairs on CPU 7. At that scale per-query ratios are sensitive to rounding. The isolated spatial recheck of `modulo` measured +1.50%, and `intersects` measured −0.66%. The 1.5% threshold selected follow-ups and is not a statistical significance test.

## Reproduction

Use the [same environment and fixtures](../2026-12-14-plan-check/reproduce.md). This run used AMD Ryzen 9 9955HX3D, Debian 13, GCC 14.2, PostgreSQL 19.0 at `29552d60514c85a069245110f3754f21ea8be32e`, ICU 76.1, PostGIS 3.7.0 at the documented SHA-256, GEOS 3.13.1 and PROJ 9.6.0. PostgreSQL was built without assertions or readline, with LZ4, Zstd and libxml. Each installation used the same PostgreSQL binaries and separate extension builds with warnings as errors.

The local `algorithm_catalog` entries used were `analysis/README.md`, `optimization.yaml`, and the `pg_vexec`, `duckdb`, `heavydb`, `clickhouse` and `questdb` engine cards. The catalog's pg_vexec revision was `146e9de`. The experiments use the newer code and compare the indexed ASOF query with batched binary search. The synchronous two-stream merge remains untested.

Create separate disposable installations p0 (baseline) and p3 (candidate). Use sockets /tmp/s0 and /tmp/s3. Use the release drivers with fresh r0 and r3 sockets. The `vexec_postgis,vexec` libraries are preloaded as in the earlier report. Set PGUSER and PGDATABASE to postgres, put the matching psql on PATH and use the postmaster PID namespace. Start in this directory, keeping each run's CSV and JSON outputs in its own working directory when repeating a command.

```sh
python3 asof.py /tmp/s3 > asof-postgres.csv
python3 asof.py /tmp/s3 --layout arrow --cpu 7 --reverse > asof-arrow.csv
mkdir -p isolated
(cd isolated && python3 ../asof.py /tmp/s3 --cpu 5 --reverse > asof-postgres.csv)
d=../2026-12-14-plan-check
python3 "$d"/compare_scans.py /tmp/s0 /tmp/s3 general --cpu 4 --pairs 16 --reverse --raw general4-raw.csv > general4.csv
python3 "$d"/compare_scans.py /tmp/s0 /tmp/s3 spatial --cpu 4 --pairs 40 --reverse --raw spatial4-raw.csv > spatial4.csv
```

Repeat the last two on CPU 7 without `--reverse`. Use the query column from each repeat CSV with `--queries` and 100 pairs. The archive's `isolated/` runs had no competing microbenchmark on their backend CPU. Other tests ran concurrently elsewhere on the machine.

Use [postgres.py](../2026-12-13-duckdb-in/postgres.py) with the built regression directory, p0 and p3, five pairs per mode on CPUs 0–3, 8, 9 and 12–15. For [active.py](../2026-12-13-duckdb-comparisons/active.py) pin the PostGIS servers to CPU 10 and driver to CPU 11. Run five pairs each in auto and force, two in off. On fresh servers on CPU 6 and driver on CPU 7, pass r3 before r0 and run seven auto and four off pairs. Run [compare.py](../2026-12-13-duckdb-in/compare.py) with the four driver output directories and `--after 3` for each series. The second manifest reuses the first PostgreSQL and force runs. Count those only once.
