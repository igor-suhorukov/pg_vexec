# Star Schema Benchmark on one PostgreSQL server

On the scale-factor-1 heap fixture, the serial changes cut the sum of the 13 query execution medians from **3.172 s to 1.873 s**, a **41.0% reduction**. With two local workers available the sum went from **2.347 s to 1.104 s**, a **52.9% reduction**. Every result matched PostgreSQL with `vexec.mode=off`. The largest gain came from pricing selective dimension filters so that `auto` could choose a heap scan that applies them before materializing fact rows.

## Setup

The baseline was pg_vexec `f7d3dc1`. The serial result uses `3267216`. The local-parallel and final release results use `98ba86b`. The builds used assertion-free PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, GCC 14.2, and an AMD Ryzen 9 9955HX3D. The five heap tables and 13 queries come from the pg-strom SSB suite. Its SF1 fixture had 6,001,215 lineorders, 200,000 parts, 30,000 customers, 10,000 suppliers, and 2,556 dates. Both arms used the native planner, `vexec.mode=auto`, JIT off, 64 MB `work_mem`, and the same analyzed data. [pg-strom generator and SQL](https://github.com/heterodb/pg-strom/tree/b27706aa6532479d8891995aec8d3cddd5177353/test/ssbm)

Timings are server execution times from `EXPLAIN (ANALYZE, BUFFERS, TIMING OFF)`. Builds alternated after a warmup pair for each query. The serial comparison used seven measured pairs per binary assignment on one core. The two-worker comparison and each isolated change used five pairs per assignment. Every comparison swapped the binaries between the cloned clusters. Answer checks compared unordered output rows with multiplicity so that order differences among ties did not affect the comparison.

## pg_vexec off versus auto

The README totals come from a follow-up on the same SF1 heap fixture using the final pg_vexec build at `98ba86b`. The two modes ran on the same server instance for each worker setting. Query runs alternated order after one warmup pair, and each query had seven measured pairs. The totals sum per-query server execution medians. All 13 answers matched in both modes.

| Setup | pg_vexec off | pg_vexec auto | Speedup |
| --- | ---: | ---: | ---: |
| Serial | 4.440 s | 1.968 s | 2.26× |
| Two local workers available | 1.643 s | 1.239 s | 1.33× |

Every query was faster in `auto` in the serial run. With two workers available, Q3.1, Q4.1, and Q4.2 were slower in `auto`. Their `off` plans launched two workers and their `auto` plans ran serially. The archive stores the paired samples and captured plans under `ssb/off-auto/`.

## Changes

| Commit | Isolated comparison | Example |
| --- | --- | --- |
| `a95b17a` | Lend exact integer bitmaps from ancestor joins to the fact scan | Q3.2, 154.6 → 120.5 ms |
| `bf17c3d` | Credit early key rejection in the cost of a vector heap probe | Q3.1, 655.0 → 177.6 ms |
| `3267216` | Test the immediate join's bitmap at the cached heap offset | Q1.2, 135.8 → 108.3 ms |
| `98ba86b` | Retain selective partial heap probes for local parallel joins | Two-worker Q4.3, 155.7 → 78.4 ms |

The algorithm catalog identifies exact bitmap filters in pg_vexec, integer prefix filters in DuckDB, and selective probe filtering in Velox. The first change reuses pg_vexec's exact bitmap through private inner joins when the ancestor's key resolves to a cached heap offset. Q3.2 applied a supplier key filter at the lineorder scan, which rejected 5.76 million rows before deformation. The filter pauses if it passes more than 70% of the rows it checks. [pg_vexec bitmap entry](/home/iam/dev/projects/algorithm_catalog/engines/pg_vexec.yaml:802), [DuckDB prefix entry](/home/iam/dev/projects/algorithm_catalog/engines/duckdb.yaml:314), [Velox probe-filter entry](/home/iam/dev/projects/algorithm_catalog/engines/velox.yaml:125)

The second change prices the avoided deformation while keeping the scan's page costs. It lets a small, selectively filtered row-mode dimension justify keeping a vector probe. The baseline Q3.1 sent all 6.0 million fact rows through a PostgreSQL Seq Scan and joined to the weak date filter first. The new plan joins a filtered customer dimension over a VecScan that also gets the selective supplier keys from the enclosing join. A planner prototype without the ancestor filters sped up Q3.1 by 61% but slowed Q2.1–Q2.3 by 57–81% by putting a less selective dimension first. Keep the two changes together. [Planner source](../../../modules/vexec/plan/join.c)

The third change uses the catalog's cached-offset heap access for a 32-bit key with an exact bitmap. It rejects the row before the attribute walk on a miss. Rows with NULLs or missing attributes and composite filters still use the existing check. An isolated prototype on the original baseline also reduced Q1.2 from 133.5 to 106.7 ms over 14 measured pairs across both binary assignments. [Cached-offset entry](/home/iam/dev/projects/algorithm_catalog/engines/pg_vexec.yaml:589), [Heap source](../../../modules/vexec/source/heap.c)

The fourth change also offers a partial vector heap scan under a private local hash join. Each participant can test its own dimension keys on its share of the fact table. The first parallel prototype used the serial selectivity limit and made Q2.1 44% slower than the three-change build. With a limit of one match per 16 probe rows, the isolated comparison recovered Q4.3 and reduced Q1.3 from 101.1 to 54.9 ms. The final two-worker comparison against the original baseline sped up 12 queries. Q4.2 went from 157.2 to 169.1 ms and used a serial vector plan. Both serial builds retained the same plan shapes in the follow-up.

## Serial results

| Query | Baseline ms | Final ms | Time saved |
| --- | ---: | ---: | ---: |
| Q1.1 | 155.3 | 137.6 | 11.4% |
| Q1.2 | 138.3 | 112.0 | 19.1% |
| Q1.3 | 249.0 | 114.4 | 54.1% |
| Q2.1 | 178.2 | 140.0 | 21.4% |
| Q2.2 | 158.7 | 136.2 | 14.2% |
| Q2.3 | 147.2 | 130.1 | 11.6% |
| Q3.1 | 670.6 | 183.3 | 72.7% |
| Q3.2 | 167.5 | 133.3 | 20.4% |
| Q3.3 | 143.1 | 126.3 | 11.7% |
| Q3.4 | 145.6 | 127.1 | 12.7% |
| Q4.1 | 422.5 | 189.8 | 55.1% |
| Q4.2 | 409.8 | 186.0 | 54.6% |
| Q4.3 | 186.6 | 156.4 | 16.2% |

## Release checks

All 243 PostgreSQL parallel-schedule outputs and all 137 PostGIS 3.7.0 core outputs matched their corresponding baselines byte for byte in `off`, `auto`, and `force`. Both builds had the same upstream expected-output differences in enabled modes. PostGIS also ran two uninstall checks. The final build passed 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS integration tests with the current kernel pack. The targeted join comparisons covered duplicate and NULL keys, signed integer keys, tuples written before a column was added, and a low-memory join.

The first final PostgreSQL and PostGIS timing runs overlapped other benchmarks. PostgreSQL and PostGIS times varied even in `off`. A PostgreSQL repeat after the ClickBench runs completed gave median paired wall-time changes of +0.83% in `auto` and +0.95% in `force` over four measured pairs per mode. With the current PostGIS pack, the separate five-pair `auto` run changed median paired wall time by +0.51% and database active time by +0.77%. Swapping the binaries gave −8.13% wall time and −7.64% active time. The three-pair `force` comparison gave −0.11% wall time and −0.31% active time.

ClickBench used the cached 10-million-row Parquet fixture, Arrow batches, and 16 requested local workers. All 43 plan signatures matched in both assignments and modes. A separate answer run matched all 43 queries after adding tie-breakers to queries with unordered or tied `LIMIT` results. The timed SQL was unchanged.

| ClickBench comparison | Baseline ms | Final ms | Change |
| --- | ---: | ---: | ---: |
| `auto`, all 43 queries | 2,349.6 | 2,357.8 | +0.35% |
| `force`, all 43 queries | 2,358.5 | 2,432.0 | +3.12% |
| `force`, 42 queries outside Q10 | 2,269.6 | 2,269.9 | +0.01% |

The ClickBench table pools seven measured pairs per query in each binary assignment. In the first assignment, `force` Q10 took 88.3 ms on the baseline and 187.2 ms on the final build. Its nested gather launched workers in every measured baseline run and in only two final-build runs. The whole `force` suite was 0.82% faster with the binaries swapped. The same-binary Q10 control also alternated between launching zero and several workers in the nested gather. With 32 available worker slots, both gathers launched 16 workers in every measured run. The first assignment measured 71.27 → 71.16 ms and the swapped assignment measured 72.21 → 71.36 ms over 17 pairs each.

## Reproduction

Run `python3 verify.py` next to the [measurement archive](measurements.zip). It checks paired SSB answer hashes, regression manifests, and ClickBench counts, and prints the timing summaries. The archive includes the drivers, regression suite timings, plans, dataset hashes, and the rejected experiments.

Build SSB with `make` in the pinned pg-strom `test/ssbm` directory. Generate each table with `dbgen-ssbm -s 1 -T` for the table codes `c`, `s`, `p`, `d`, and `l`. Use `ssbm-ddl.sql` and the archived load script to copy the files, then vacuum and analyze before cloning the clusters. The timing driver extracts the 13 queries from `ssbm-all-pgsql.sql`. It reads from the cloned databases over private sockets. Replace the archived temporary study path with your run directory. Use the regression drivers against a build with the versions above. [Build instructions](../2026-12-14-integer-like/reproduce.md#build), [PostgreSQL regression driver](../2026-12-13-duckdb-in/postgres.py), [PostGIS regression driver](../2026-12-13-duckdb-comparisons/active.py)
