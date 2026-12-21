# pg_vexec

**Vectorized analytics, machine learning and knowledge graphs on PostgreSQL 19.**

pg_vexec speeds up analytical SQL on standard PostgreSQL by processing rows
in batches. Run reports on your existing tables with the same SQL and drivers.
Optional extensions let you join those tables with data in Parquet, Iceberg
and Lance, cluster embeddings, and query an RDF knowledge graph from SQL.

[Try it with Docker](#quick-start-with-docker) ·
[Install on PostgreSQL 19](#use-an-existing-postgresql-19-server) ·
[Try Lance and SPARQL together](#analyze-support-tickets-with-lance-and-sparql)

In a local ClickBench comparison on a warm 10-million-row Parquet file,
PostgreSQL with pg_vexec and `vexec_parquet` ran all 43 queries in **2.055 s**.
ClickHouse Local took **2.550 s** on the same file, a **1.24×** speedup for
pg_vexec with 16 physical cores available to each engine.
[Benchmark results and setup](#benchmark-totals)

## What you can use it for

- **Reporting and lakehouse analytics.** Join orders in PostgreSQL with
  [Iceberg snapshots](modules/vexec_parquet/README.md#iceberg-snapshots)
  or Parquet files on S3. Pin a snapshot to reproduce a report.
- **Search and clustering.** Find the nearest matches for several query
  vectors in one scan with [`batch_topk`](modules/vexec_pgvector/README.md#exact-batch-nearest-neighbors).
  Use [HDBSCAN](modules/vexec_cluster/README.md#hdbscan) to group similar
  documents and pick one representative from each group.
- **Machine learning.** [Score rows in batches](examples/batch_udf/README.md#scikit-learn)
  with a trained Python model, or [stream embeddings to PyTorch](#stream-embeddings-to-ml-frameworks)
  and write predictions back to PostgreSQL.
- **Knowledge graphs.** Query relationships with SPARQL and join the results
  to SQL tables. [R2RML mappings](https://github.com/igor-suhorukov/pg_knowledge_base#r2rml)
  let you expose existing tables as RDF without copying their rows.
- **AI agents.** Give an agent [a count and an example for each recurring
  support issue](#analyze-support-tickets-with-lance-and-sparql). PostgreSQL
  can process the full set of tickets while the agent reads just the summary.
  Use the [pgvexec skill](cli/pgvexec/README.md#agent-skill) for local files
  in Codex, Claude Code, Qwen Code CLI, OpenCode or Antigravity. For an
  existing PostgreSQL server, use the [read-only DBHub MCP configuration](mcp/README.md).
- **GIS.** Speed up supported spatial joins and proximity queries with
  PostGIS. [Supported spatial operations](modules/vexec_postgis/README.md#spatial-joins)
- **Spatiotemporal analytics.** Find where vehicles were at a given time or
  which locations they passed with MobilityDB.
  [BerlinMOD measurements](doc/benchmarks/2026-12-15-berlinmod-executor/README.md)

## Quick start with Docker

Start PostgreSQL 19 with pg_vexec [v0.7.0](https://github.com/igor-suhorukov/pg_vexec/releases/tag/v0.7.0)
preinstalled. Replace the example password before running these commands.

```sh
image=ghcr.io/igor-suhorukov/pg_vexec:v0.7.0
docker pull "$image"
docker run -d --name vexec \
  -e POSTGRES_PASSWORD='replace-with-your-password' \
  -p 127.0.0.1:5433:5432 \
  -v vexec-data:/var/lib/postgresql \
  "$image" -c vexec.mode=auto
```

The database files are stored in the Docker volume `vexec-data`. To stop the
server and return to it later, use `docker stop vexec` and `docker start vexec`.

Check when PostgreSQL is ready. Once it reports `accepting connections`, open
`psql`, the SQL client included in the container.

```sh
docker exec vexec pg_isready -h 127.0.0.1 -U postgres
docker exec -it vexec psql -U postgres -d postgres
```

You can also connect from a PostgreSQL client on your computer. Use host
`127.0.0.1`, port `5433`, database `postgres`, user `postgres`, and the
password you chose above.

### Run your first query

In `psql`, check that the mode is `auto`. Then create 100,000 sample orders in
a temporary table and add up their amounts. The table lasts for this connection.

```sql
SHOW vexec.mode;

CREATE TEMP TABLE demo_orders AS
SELECT n AS order_id, 100 + (n % 100) AS amount_cents
FROM generate_series(1, 100000) AS orders(n);

ANALYZE demo_orders;
SELECT sum(amount_cents) AS total_cents FROM demo_orders;
```

The total is `14950000` cents. Use `EXPLAIN ANALYZE` in the same connection
to see how PostgreSQL calculated it.

```sql
EXPLAIN (ANALYZE, VEXEC, COSTS OFF)
SELECT sum(amount_cents) FROM demo_orders;
```

Look for `Vec Seq Scan` or `Vec Aggregate` to see which steps ran in batches.
In `auto` mode, PostgreSQL weighs batch execution for scans, filters, joins,
aggregates, and sorts against its usual operations. A plan can use both.
The `VEXEC` details show the alternatives the planner considered.

To compare a query with ordinary PostgreSQL execution, switch off batch
processing for your connection, run the query again, and restore the default.

```sql
SET vexec.mode = off;
EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount_cents) FROM demo_orders;
RESET vexec.mode;
```

Compare execution times in both modes on a report or dashboard query of
your own. Type `\q` when you are ready to leave `psql`.

### Docker image tags

The quick start pins the base image to `v0.7.0`. To use another
[published image](https://github.com/igor-suhorukov/pg_vexec/pkgs/container/pg_vexec),
replace `v0.7.0` in the quick start with a tag from the table. All five
images support Linux on AMD64 and ARM64.

| Pinned tag | Latest stable tags | What's included |
| --- | --- | --- |
| `v0.7.0` | `19`, `latest` | PostgreSQL 19 with pg_vexec for analytics on ordinary tables. |
| `v0.7.0-parquet` | `19-parquet`, `latest-parquet` | Base image plus the `pgvexec` CLI and `vexec_parquet` for local and S3 Parquet files, Iceberg tables and lakeFS exports. |
| `v0.7.0-full` | `19-full`, `latest-full` | Parquet image plus `vexec_cluster`, pgvector 1.0.0, PostGIS, pg_trgm, hstore and pgcrypto. |
| `v0.7.0-mobilitydb` | `19-mobilitydb`, `latest-mobilitydb` | Full image plus MobilityDB 1.3.3 for moving-object trajectories. |
| `v0.7.0-ml` | `19-ml`, `latest-ml` | Parquet image plus `vexec_cluster`, `lance_tam`, `pg_knowledge_base`, PL/Python, NumPy, SciPy, scikit-learn and joblib. |

When publishing images, the [release workflow](.github/workflows/publish-image.yml)
updates `19`, `latest` and their variants only if GitHub lists that release
as the latest stable version. To check the Git revision in an image, run this command.

```sh
docker run --rm --entrypoint cat ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-ml \
  /usr/share/postgresql/19/pg_vexec.commit
```

## Benchmark totals

These local measurements compare the same workloads with pg_vexec disabled
(`vexec.mode = off`) and with cost-based batch execution enabled
(`vexec.mode = auto`). Speedup is the `off` time divided by the `auto` time.

| Workload | pg_vexec off | pg_vexec auto | Speedup |
| --- | ---: | ---: | ---: |
| TPC-DS, SF1 with ORCA, all 99 queries | 43.11 s | 31.68 s | **1.36×** |
| TPC-H, SF1 with ORCA, all 22 queries | 8.09 s | 3.86 s | **2.09×** |
| CH-benCHmark, 10 warehouses, all 22 analytical queries | 6.081 s | 5.431 s | **1.12×** |
| Join Order Benchmark (JOB), IMDb 74.19 million rows, all 113 queries | 59.213 s | 56.340 s | **1.05×** |
| PostgreSQL 19, 243 regression tests | 9.21 s | 8.46 s | **1.09×** |
| PostGIS 3.7.0, 137 core tests and 2 uninstall checks | 10.44 s | 9.56 s | **1.09×** |
| MobilityDB 1.4.0, 190 regression tests | 306.76 s | 122.36 s | **2.51×** |
| BerlinMOD/R, all 17 range queries on 154 trips | 2.698 s | 1.852 s | **1.46×** |
| Apache Sedona SpatialBench, SF1, all 12 queries, heap | 21.018 s | 6.951 s | **3.02×** |
| Apache Sedona SpatialBench, SF1, all 12 queries, GeoParquet | 32.071 s | 8.023 s | **4.00×** |
| ClickBench on Parquet, 10 million rows, all 43 queries, 16 workers requested | 214.515 s | 2.055 s | **104.41×** |
| NYC Taxi, Direct Parquet, 41.17 million rows, all 4 queries | 21.125 s | 0.213 s | **99.07×** |
| TSBS, 4,000 hosts and 4,000 trucks over seven days, all 45 cases | 224.721 s | 61.937 s | **3.63×** |
| TSBS, DevOps and IoT, all 29 distinct query types | 212.033 s | 55.689 s | **3.81×** |
| Star Schema Benchmark, SF1, all 13 queries, serial | 4.440 s | 1.968 s | **2.26×** |
| Star Schema Benchmark, SF1, all 13 queries, two local workers available | 1.643 s | 1.239 s | **1.33×** |
| H2O.ai Database-like Ops, 10 million input rows, all 24 cases, serial | 44.852 s | 27.383 s | **1.64×** |
| H2O.ai `GROUP BY`, 14 of the 24 cases | 24.019 s | 9.294 s | **2.58×** |
| H2O.ai `JOIN`, 10 of the 24 cases | 20.833 s | 18.088 s | **1.15×** |

### Changes since `052b71a`

The JOB and ClickBench rows above use `50d7c8c` for both modes. The
[comparison between commits](https://github.com/igor-suhorukov/pg_vexec/compare/052b71a4d454677c3db96f59df0dc55bfda1ccee...50d7c8c0bfc4f569dacc9689833955071146468d)
below keeps `auto` enabled on both builds. Each workload used identical
inputs and the same PostgreSQL 19 `REL_19_STABLE` revision (`29552d60514`).

| Workload | `052b71a` auto | `50d7c8c` auto | Time saved |
| --- | ---: | ---: | ---: |
| JOB, all 113 queries | 90.209 s | 56.340 s | **37.5%** |
| ClickBench on Parquet, all 43 queries | 2.156 s | 2.055 s | **4.7%** |
| Indexed ASOF, 1 million shuffled trades and 200,000 quotes | 252.348 ms | 30.019 ms | **88.1%** |

The [ASOF test](doc/benchmarks/2026-12-21-readme/asof.csv) enabled the
opt-in `vexec.enable_asof_join` on both builds. The [test harness](doc/benchmarks/2026-12-21-asof/compare.py)
checked the full result against PostgreSQL and timed 20 alternating pairs
after two warmups. The ASOF row reports median server execution times on
one CPU with temporary tables, 8 MB `temp_buffers` and 32 MB `work_mem`.

### Workload details

The TPC totals use the project's distributed Apache Cloudberry port with
ORCA. For queries on a single PostgreSQL server with ordinary tables, see
the [single-node TPC measurements](doc/benchmarks/2026-12-15-local-batches/README.md).

ClickBench used the same `vexec_parquet` table in both modes. The speedup
over `off` includes changes in parallel worker selection and the use of
Parquet metadata. In `auto`, [exact count pruning](doc/benchmarks/2026-12-21-topgroups/README.md)
let workers skip groups that could no longer reach the top ten. On Q19,
the new plan discarded 5.14 million partial groups. Median client time
fell from 109.10 ms to 92.97 ms. Some queries took longer, including Q37
(27.47 ms to 29.54 ms).
[ClickBench timings and PostgreSQL answer hashes](doc/benchmarks/2026-12-21-readme/clickbench.csv)

CH-benCHmark ran on a single PostgreSQL 19 `REL_19_STABLE` server using
BenchBase's ten-warehouse heap fixture, 128 MB `work_mem`, and up to three
workers per Gather. The total sums median server execution times from
three timed pairs per query after a warmup pair. All 22 answers matched.

<details>
<summary>CH-benCHmark per-query timings</summary>

| Query | pg_vexec off (ms) | pg_vexec auto (ms) | Speedup |
| --- | ---: | ---: | ---: |
| Q1 | 68.340 | 36.577 | 1.87× |
| Q2 | 231.664 | 174.262 | 1.33× |
| Q3 | 99.130 | 65.236 | 1.52× |
| Q4 | 456.023 | 433.865 | 1.05× |
| Q5 | 199.222 | 196.201 | 1.02× |
| Q6 | 28.646 | 22.150 | 1.29× |
| Q7 | 85.689 | 81.207 | 1.06× |
| Q8 | 111.316 | 99.151 | 1.12× |
| Q9 | 44.812 | 30.892 | 1.45× |
| Q10 | 1,872.778 | 1,726.855 | 1.08× |
| Q11 | 64.713 | 33.875 | 1.91× |
| Q12 | 28.850 | 21.133 | 1.37× |
| Q13 | 79.567 | 61.156 | 1.30× |
| Q14 | 27.393 | 22.239 | 1.23× |
| Q15 | 513.924 | 398.733 | 1.29× |
| Q16 | 753.680 | 744.981 | 1.01× |
| Q17 | 169.119 | 103.915 | 1.63× |
| Q18 | 559.811 | 571.249 | 0.98× |
| Q19 | 93.604 | 32.821 | 2.85× |
| Q20 | 52.866 | 39.039 | 1.35× |
| Q21 | 501.169 | 499.315 | 1.00× |
| Q22 | 38.806 | 36.201 | 1.07× |
| **Total** | **6,081.122** | **5,431.053** | **1.12×** |

</details>

The OFF/AUTO sweep used pg_vexec `e3067e1` in AUTO. A follow-up on
`62c3d87` retained all 22 plan shapes and matching answers.
[CH-benCHmark measurements](doc/benchmarks/2026-12-18-chbenchmark-optimizations/02-shared-input.md#ch-benchmark-timings) ·
[Regression follow-up](doc/benchmarks/2026-12-18-chbenchmark-optimizations/04-shared-input-regressions.md)

Join Order Benchmark (JOB) ran all 113 original queries on the May 2013
IMDb snapshot, with 74,190,187 rows across 21 heap tables and all 44 standard
indexes. Both builds used copies of the same analyzed database, 128 MB
`work_mem`, 2 GB `shared_buffers`, JIT off and up to three workers per Gather.
Reloading and analyzing the data changed some plans from the earlier run
on `4241ecd`, so the comparison uses a fresh baseline for `052b71a`.
All 113 answers matched the [DuckDB-verified reference](doc/benchmarks/2026-12-18-job-regression-fixes/03-off-auto-measurements.tar.gz)
in `auto` on both builds and in `off` on `50d7c8c`. After the answer check,
each query ran three times per configuration, rotating the order each round.
Totals sum the median server execution times per query.

Queries 20a–20c and 26a–26c accounted for 33.18 s of the 33.87 s saved in
`auto`. On 26a, `052b71a` made 12.7 million index lookups on `keyword`.
The [new join plan](doc/benchmarks/2026-12-21-single-node/README.md#reduce-a-filtered-bridge-to-matching-keys)
finds the matching keywords once and joins on 21,046 distinct movie IDs.
Median execution time fell from 7,886 ms to 123 ms. The largest saving
was on 26c, which went from 25.425 s to 0.782 s.

<details>
<summary>Join Order Benchmark per-query timings</summary>

| Query | pg_vexec off (ms) | pg_vexec auto (ms) | Speedup |
| --- | ---: | ---: | ---: |
| 1a | 16.080 | 9.150 | 1.76× |
| 1b | 14.584 | 7.904 | 1.85× |
| 1c | 15.964 | 8.766 | 1.82× |
| 1d | 14.816 | 7.567 | 1.96× |
| 2a | 160.647 | 157.853 | 1.02× |
| 2b | 159.519 | 165.666 | 0.96× |
| 2c | 153.434 | 154.747 | 0.99× |
| 2d | 214.254 | 220.466 | 0.97× |
| 3a | 53.469 | 45.945 | 1.16× |
| 3b | 37.412 | 34.979 | 1.07× |
| 3c | 99.586 | 97.406 | 1.02× |
| 4a | 37.484 | 34.833 | 1.08× |
| 4b | 26.781 | 12.910 | 2.07× |
| 4c | 33.743 | 31.616 | 1.07× |
| 5a | 32.247 | 20.705 | 1.56× |
| 5b | 29.785 | 20.495 | 1.45× |
| 5c | 40.795 | 20.188 | 2.02× |
| 6a | 4.103 | 3.395 | 1.21× |
| 6b | 70.049 | 66.857 | 1.05× |
| 6c | 2.686 | 2.029 | 1.32× |
| 6d | 1,726.451 | 1,813.338 | 0.95× |
| 6e | 4.852 | 4.010 | 1.21× |
| 6f | 1,733.116 | 1,773.855 | 0.98× |
| 7a | 358.377 | 384.712 | 0.93× |
| 7b | 107.388 | 109.853 | 0.98× |
| 7c | 982.215 | 333.544 | 2.94× |
| 8a | 231.894 | 251.134 | 0.92× |
| 8b | 40.435 | 30.987 | 1.30× |
| 8c | 1,075.829 | 889.931 | 1.21× |
| 8d | 356.242 | 357.676 | 1.00× |
| 9a | 68.237 | 51.901 | 1.31× |
| 9b | 301.243 | 288.962 | 1.04× |
| 9c | 110.775 | 97.057 | 1.14× |
| 9d | 842.009 | 820.888 | 1.03× |
| 10a | 88.876 | 77.966 | 1.14× |
| 10b | 60.538 | 46.505 | 1.30× |
| 10c | 1,877.700 | 1,831.836 | 1.03× |
| 11a | 26.350 | 26.965 | 0.98× |
| 11b | 12.462 | 15.778 | 0.79× |
| 11c | 64.277 | 63.555 | 1.01× |
| 11d | 58.703 | 59.546 | 0.99× |
| 12a | 64.388 | 58.235 | 1.11× |
| 12b | 20.606 | 11.462 | 1.80× |
| 12c | 198.636 | 197.396 | 1.01× |
| 13a | 451.086 | 416.062 | 1.08× |
| 13b | 196.632 | 193.491 | 1.02× |
| 13c | 185.787 | 178.575 | 1.04× |
| 13d | 613.720 | 606.307 | 1.01× |
| 14a | 148.994 | 147.121 | 1.01× |
| 14b | 63.975 | 57.346 | 1.12× |
| 14c | 243.128 | 247.322 | 0.98× |
| 15a | 75.096 | 71.553 | 1.05× |
| 15b | 11.608 | 12.335 | 0.94× |
| 15c | 182.915 | 184.926 | 0.99× |
| 15d | 195.357 | 194.520 | 1.00× |
| 16a | 97.361 | 99.668 | 0.98× |
| 16b | 5,993.160 | 5,976.905 | 1.00× |
| 16c | 545.474 | 573.750 | 0.95× |
| 16d | 436.648 | 438.273 | 1.00× |
| 17a | 3,959.261 | 3,954.009 | 1.00× |
| 17b | 2,688.813 | 2,467.738 | 1.09× |
| 17c | 2,399.021 | 2,638.147 | 0.91× |
| 17d | 2,743.932 | 2,388.120 | 1.15× |
| 17e | 3,824.440 | 3,908.758 | 0.98× |
| 17f | 3,749.252 | 3,731.564 | 1.00× |
| 18a | 1,356.601 | 1,293.726 | 1.05× |
| 18b | 61.711 | 56.327 | 1.10× |
| 18c | 1,567.832 | 1,585.019 | 0.99× |
| 19a | 78.612 | 63.115 | 1.25× |
| 19b | 43.393 | 42.637 | 1.02× |
| 19c | 743.825 | 669.865 | 1.11× |
| 19d | 1,548.675 | 1,727.199 | 0.90× |
| 20a | 837.447 | 563.219 | 1.49× |
| 20b | 698.490 | 387.496 | 1.80× |
| 20c | 388.660 | 230.065 | 1.69× |
| 21a | 22.481 | 22.885 | 0.98× |
| 21b | 20.328 | 21.458 | 0.95× |
| 21c | 22.789 | 21.672 | 1.05× |
| 22a | 160.891 | 157.562 | 1.02× |
| 22b | 107.343 | 100.299 | 1.07× |
| 22c | 558.673 | 560.004 | 1.00× |
| 22d | 306.003 | 301.968 | 1.01× |
| 23a | 60.533 | 105.822 | 0.57× |
| 23b | 19.304 | 17.564 | 1.10× |
| 23c | 80.432 | 61.593 | 1.31× |
| 24a | 156.176 | 155.107 | 1.01× |
| 24b | 8.788 | 9.181 | 0.96× |
| 25a | 686.007 | 694.569 | 0.99× |
| 25b | 72.698 | 73.716 | 0.99× |
| 25c | 2,298.311 | 2,324.602 | 0.99× |
| 26a | 615.804 | 122.608 | 5.02× |
| 26b | 81.667 | 38.716 | 2.11× |
| 26c | 2,322.651 | 782.272 | 2.97× |
| 27a | 7.621 | 7.680 | 0.99× |
| 27b | 3.552 | 3.465 | 1.03× |
| 27c | 11.217 | 11.357 | 0.99× |
| 28a | 288.160 | 295.972 | 0.97× |
| 28b | 174.991 | 171.367 | 1.02× |
| 28c | 623.370 | 351.133 | 1.78× |
| 29a | 8.888 | 26.710 | 0.33× |
| 29b | 8.663 | 7.235 | 1.20× |
| 29c | 113.564 | 427.994 | 0.27× |
| 30a | 495.750 | 851.548 | 0.58× |
| 30b | 111.530 | 106.044 | 1.05× |
| 30c | 983.428 | 1,724.061 | 0.57× |
| 31a | 400.248 | 401.685 | 1.00× |
| 31b | 106.158 | 46.787 | 2.27× |
| 31c | 405.686 | 402.600 | 1.01× |
| 32a | 3.105 | 2.113 | 1.47× |
| 32b | 52.485 | 53.017 | 0.99× |
| 33a | 11.232 | 10.488 | 1.07× |
| 33b | 8.682 | 8.450 | 1.03× |
| 33c | 34.317 | 32.892 | 1.04× |
| **Total** | **59,213.469** | **56,339.923** | **1.05×** |

</details>

[JOB timings and answer hashes](doc/benchmarks/2026-12-21-readme/job.csv) ·
[Streaming index driver study](doc/benchmarks/2026-12-18-job-optimizations/01-streaming-index-driver.md) ·
[Indexed runtime-filter cost study](doc/benchmarks/2026-12-18-job-optimizations/02-indexed-runtime-filter-credit.md) ·
[Parallel runtime-filter fix](doc/benchmarks/2026-12-18-job-regression-fixes/01-partial-star-probes.md) ·
[GEQO filter credit fix](doc/benchmarks/2026-12-18-job-regression-fixes/02-graded-geqo-filter-credit.md)

NYC Taxi ran all four queries on the twelve original 2024 yellow-taxi
Parquet files, containing 41,169,720 rows. Both modes used the same
`vexec_parquet` table and 16 physical cores. The total sums per-query
medians from five timed runs after a warmup. ClickHouse Local took
0.384 s on the same input, making pg_vexec auto **1.80×** faster.
[NYC Taxi Direct Parquet measurements](doc/benchmarks/2026-12-18-nyc-taxi/direct-parquet-current.md)

Apache Sedona SpatialBench v0.1.0 SF1 ran on PostgreSQL 19 `REL_19_STABLE`
with PostGIS 3.7.0, 128 MB `work_mem`, and up to eight parallel workers
total and per Gather. Both modes used the same SQL and indexes. Indexed
joins used shared heap tables. Totals sum per-query median client times
after one warmup and three timed runs per query, with two timed runs for
Q10 and Q11. All 48 query and configuration results matched the published
SF1 answers after normalization.

In `auto`, Q1 and Q3 prune GeoParquet groups before the exact distance
filter. Q5 distributes point collection across workers, and Q7 computes
planar point-pair lengths in the batch. Q10 prepares polygons from the
detoasted GiST key. Q10 and Q11 traverse the prepared edge ranges
iteratively. The inline Q11 query uses one parallel hash join for the
two indexed memberships. Q12 uses a cell-bounded nearest-neighbor search.

<details>
<summary>Apache Sedona SpatialBench SF1 per-query timings</summary>

| Query | Heap off (ms) | Heap auto (ms) | GeoParquet off (ms) | GeoParquet auto (ms) |
| --- | ---: | ---: | ---: | ---: |
| Q1 | 121.516 | 120.692 | 285.037 | 34.649 |
| Q2 | 89.883 | 90.623 | 238.561 | 238.301 |
| Q3 | 148.331 | 144.941 | 314.578 | 26.089 |
| Q4 | 185.813 | 179.128 | 340.032 | 193.600 |
| Q5 | 3,428.080 | 1,000.848 | 3,573.111 | 1,080.448 |
| Q6 | 129.873 | 130.216 | 346.158 | 348.940 |
| Q7 | 188.935 | 189.688 | 375.063 | 190.801 |
| Q8 | 47.064 | 37.237 | 74.779 | 66.802 |
| Q9 | 27.999 | 27.682 | 46.004 | 45.423 |
| Q10 | 5,463.448 | 1,602.725 | 8,792.047 | 1,806.398 |
| Q11 | 10,737.779 | 3,244.314 | 17,187.123 | 3,757.760 |
| Q12 | 449.762 | 182.870 | 498.768 | 233.407 |
| **Total** | 21,018.482 | 6,950.964 | 32,071.261 | 8,022.618 |

</details>

The [SF1 measurement archive](doc/benchmarks/2026-12-16-spatialbench-containment/sf1-measurements.tar.gz) includes
the SQL, plans, raw timings, and answer checks. The
[prepared containment study](doc/benchmarks/2026-12-16-spatialbench-containment/edge-tree.md),
[Q7 point-pair study](doc/benchmarks/2026-12-16-spatialbench-followup/q7-point-pair.md),
and [inline Q11 study](doc/benchmarks/2026-12-16-spatialbench-followup/q11-inline.md)
report the paired optimization measurements. The
[earlier distance pruning](doc/benchmarks/2026-12-15-spatialbench-local-tuning/q1-q3-distance-pruning.md),
[partial collection](doc/benchmarks/2026-12-15-spatialbench-local-tuning/q5-partial-collect.md),
[runtime key](doc/benchmarks/2026-12-15-spatialbench-local-tuning/q10-detoasted-key.md),
[single-row batching](doc/benchmarks/2026-12-15-spatialbench-local-tuning/q11-single-row-batches.md),
and [direct probe studies](doc/benchmarks/2026-12-15-spatialbench-local-tuning/q11-direct-probe.md)
include their paired query measurements. The [earlier fixture run](doc/benchmarks/2026-12-15-spatialbench-off-auto/measurements-current.zip)
and [planner experiments](doc/benchmarks/2026-12-15-spatialbench-planning/README.md)
record the initial plans and inputs. The [run on `76d7656`](doc/benchmarks/2026-12-15-spatialbench-off-auto/measurements.zip)
includes the explicit zone-driven Q11 variant.

In a separate alternating comparison on the shared GeoParquet files,
pg_vexec `auto` completed SF1 in 8.082 s and SedonaDB 0.5.0 in
9.352 s. The [engine comparison](doc/benchmarks/2026-12-16-spatialbench-containment/sedonadb-comparison.md)
includes all per-query timings and plans.

An [earlier SedonaDB run](doc/benchmarks/2026-12-15-spatialbench-sedonadb/README.md)
completed SF1 in 14.138 s on the published Parquet input.

TSBS used 2,854,853,834 rows across 12 measurement tables on one
PostgreSQL 19 server with up to seven workers per Gather.
The complete query matrix covers 16 DevOps cases, 13 IoT cases and 16
CPU-only cases. DevOps loads all nine measurement tables. Its queries
use the same 16 templates as CPU-only on a separate dataset. The DevOps
and IoT subtotal counts each template once. Totals sum median server
times from four timed pairs per case after one warmup pair. All 180
timed pairs passed the answer checks, including eight pairs checked
with a tolerance for floating-point averages.
[All 45 TSBS results, plans and answer checks](doc/benchmarks/2026-12-18-tsbs-complete/README.md)

The Star Schema Benchmark totals sum the median execution times per query
over seven paired runs on one PostgreSQL 19 server with heap tables. All 13
answers matched in both modes. [Single-node SSB measurements](doc/benchmarks/2026-12-15-single-node-ssb/README.md#pg_vexec-off-versus-auto)

H2O.ai ran on PostgreSQL 19 `REL_19_STABLE` with shuffled and key-sorted
heap tables. Totals sum the median server execution times from six paired
runs per case. All 48 result checks matched. In `auto`, J1–J4 used direct
heap-slot probes in both layouts and J5 used PostgreSQL Hash Join.
[H2O.ai per-query timings, plans, and regression checks](doc/benchmarks/2026-12-15-h2o-db-benchmark/join-followup.md#full-h2oai-and-release-checks)

The regression rows report elapsed time. In `auto`, output differed from
upstream expectations in 31 PostgreSQL, 3 PostGIS, and 1 MobilityDB test
files. In a [separate comparison of `17072ca` and `b623d60`](doc/benchmarks/2026-12-21-topgroups/README.md#regression-comparisons),
PostgreSQL and PostGIS produced identical output across builds. In `auto`,
the median change in wall time was +0.10% for PostgreSQL (seven pairs)
and −0.81% for PostGIS (three pairs). These samples are too small to
resolve changes below 1% reliably.

<details>
<summary>Selected queries and tests</summary>

| Query or test | pg_vexec off | pg_vexec auto | Speedup |
| --- | ---: | ---: | ---: |
| TPC-DS Q88 | 1,138 ms | 134 ms | 8.49× |
| TPC-H Q17 | 870 ms | 120 ms | 7.25× |
| PostgreSQL `select_parallel`, one sweep | 326 ms | 301 ms | 1.08× |
| PostGIS `computed_columns` | 213 ms | 168 ms | 1.27× |
| MobilityDB `079_tgeo_deprecated_tbl` | 210.70 s | 33.49 s | 6.29× |
| BerlinMOD/R Q4, vehicles passing query points | 320.31 ms | 38.00 ms | 8.43× |
| BerlinMOD/R Q17, most-visited query points | 322.82 ms | 39.88 ms | 8.10× |
| ClickBench Q21, count rows matching a URL substring | 1,528.99 ms | 63.34 ms | 24.14× |
| ClickBench Q24, wide Parquet top 10 | 1,515.40 ms | 113.86 ms | 13.31× |
| ClickBench Q27, first 10 nonempty search phrases by time | 1,528.42 ms | 16.73 ms | 91.36× |
| TSBS DevOps, hourly averages of ten CPU metrics per host | 3,563.85 ms | 569.14 ms | 6.26× |
| TSBS DevOps, high CPU usage across all hosts | 460.52 ms | 301.20 ms | 1.53× |
| TSBS IoT, average daily driving time | 61,824.09 ms | 9,177.18 ms | 6.74× |
| TSBS IoT, long driving sessions | 4,018.85 ms | 4,331.38 ms | 0.93× |
| TSBS IoT, latest truck locations | 16.25 ms | 8.20 ms | 1.98× |

ClickHouse Local 26.9.13.15 took 126 ms on Q21, 158 ms on Q24 and
44 ms on Q27. Results matched on Q21 and Q27, and the ordered
`WatchID` values matched on Q24.

</details>

<details>
<summary>Benchmark setup</summary>

- Local runs used PostgreSQL 19 and an AMD Ryzen 9 9955HX3D. The TSBS
  run used pg_vexec `27f309f`. The original local runs used `7cf7d53`.
- TPC totals sum one timed sweep per mode on the project's Apache Cloudberry
  port with ORCA, a coordinator, four segments and heap tables. All 121
  answers in both modes matched DuckDB 1.5.5. [TPC runner](test/tpc/run.sh)
- PostgreSQL and PostGIS report median suite wall times over five runs per
  mode after a warmup. MobilityDB reports one full suite wall time per mode.
  [Regression setup](doc/benchmarks/2026-12-15-mobilitydb-local/README.md#release-regression-checks)
- BerlinMOD/R uses all 17 range queries with the local indexed fixture of
  154 trips and five vehicles. The run derives query parameters from those
  trips and uses the array form of MobilityDB's `minDistance` for Q5.
  Totals are medians from five timed sweeps per mode after a warmup, with
  128 MB `work_mem`. The result rows matched in both modes. [Fixture loader](doc/benchmarks/2026-12-15-berlinmod-executor/load-berlin.sql) · [BerlinMOD/R queries](https://github.com/MobilityDB/MobilityDB-BerlinMOD/blob/master/BerlinMOD/berlinmod_r_queries.sql)
- ClickBench used the same warm 10-million-row Parquet file and 16 physical
  cores for both engines. PostgreSQL used `ANALYZE hits`, Arrow batches,
  64 MB `work_mem`, `parallel_workers=16`, `vexec.pool_workers=16` and
  `vexec.enable_agg_split=off`. PostgreSQL planned 16 workers for 35 queries
  in `off`. In `auto`, 41 queries launched 16 workers each and Q01 and Q07
  used Parquet metadata. A [separate check with deterministic tie breakers](doc/benchmarks/2026-12-21-topgroups/bench.py)
  matched all 43 answers in `auto` on both builds and in `off` on `50d7c8c`.
- ClickHouse Local used `File(Parquet)` with `max_threads=16`. Each engine
  used its local client timer and SQL dialect. Totals use one warm `off`
  sweep and the median of five warm sweeps for each `auto` build and
  ClickHouse. The two PostgreSQL builds alternated which ran first.
  [Parquet fixture and SQL](doc/benchmarks/2026-12-14-clickbench-parquet/README.md#reproduction)

</details>

## Use an existing PostgreSQL 19 server

To install the core extension from a checkout, you need a C compiler, GNU
Make, and the server development headers for your PostgreSQL 19 installation.
Use that installation's `pg_config` path in both commands. Run the install
step with permission to write to the PostgreSQL installation.

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS=vexec
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS=vexec install
```

Add `vexec` to `shared_preload_libraries` in `postgresql.conf`, keeping any
libraries already listed. Set `vexec.mode = auto` and restart PostgreSQL.
These settings also apply when attaching an existing PostgreSQL 19 data
volume to the Docker image. The image configures preloading when it
initializes a new database cluster.

Preloading enables the planner. If you also want the SQL functions that
list available operations, run `CREATE EXTENSION vexec;` in your database.

`force` mode exercises vector alternatives for testing. Queries that read
only system catalogs, including expanded metadata views, retain cost-based
selection in this mode so that selective index probes remain available.

## Work with Parquet and other integrations

With the `v0.7.0-parquet` image, enable Parquet once in each database where you
want to use it. This example stores two temperature readings and calculates
their average, 21 °C.

```sql
CREATE EXTENSION IF NOT EXISTS vexec_parquet;
CREATE TABLE readings (station text, temperature_c integer) USING vexec_parquet;
INSERT INTO readings VALUES ('North', 18), ('South', 24);
SELECT avg(temperature_c) FROM readings;
```

| If you want to… | Guide |
| --- | --- |
| Read and write Parquet locally or on S3 | [Parquet tables](modules/vexec_parquet/README.md) |
| Query Iceberg snapshots or publish changes through a REST catalog | [Iceberg, Lakekeeper, Polaris and Gravitino](modules/vexec_parquet/README.md#iceberg-snapshots) |
| Version Parquet exports on S3 | [lakeFS branches, tags and commits](modules/vexec_parquet/README.md#lakefs-versions-of-parquet-exports) |
| Attach an existing Lance dataset or create a table with `USING lance` | [Lance tables and indexes](https://github.com/igor-suhorukov/pg_lance_tam#using-it) |
| Read and update RDF from SQL | [SPARQL queries, updates and mappings](https://github.com/igor-suhorukov/pg_knowledge_base#using-it) |
| Store tables in native DuckDB columnar storage | [DuckDB tables and ClickBench comparison](modules/vexec_duckdb/README.md) (experimental, separate build) |
| Send or receive Arrow data with a Flight SQL client | [Arrow Flight SQL setup](modules/vexec_flight/README.md#settings) |
| Use batch execution for pgvector distance calculations | [Supported pgvector versions and functions](modules/vexec_pgvector/README.md) |
| Cluster numeric arrays, pgvector or Lance columns | [HDBSCAN and local or distributed K-means](modules/vexec_cluster/README.md) are **experimental**. The SQL API may change in future releases. |
| Use batch execution for PostGIS spatial queries | [Supported PostGIS versions and functions](modules/vexec_postgis/README.md) |

The `v0.7.0-full` and `v0.7.0-mobilitydb` images include pgvector 1.0.0 and PostGIS.
With the other image tags, install the extension files separately. To enable
pgvector in a database, run `CREATE EXTENSION vector;`.
[Upgrade instructions for existing databases](modules/vexec_pgvector/README.md#upgrading-to-pgvector-100)

### Analyze support tickets with Lance and SPARQL

Which issues do enterprise customers report most often? Use SPARQL to
select customers from a knowledge graph, join their IDs to tickets in
Lance, then cluster the matching tickets by embedding. An AI agent can
use the counts and one representative subject per cluster to summarize
the results. The agent and any MCP server run outside pg_vexec.

This example uses the [ML image](cli/pgvexec/README.md#ml-docker-image)
and a temporary PostgreSQL database. The two-dimensional embeddings are
illustrative. With your own data, supply embeddings from your model.
Clustering works on `real[]` without pgvector. For
[Lance nearest-neighbor search](https://github.com/igor-suhorukov/pg_lance_tam#vector-search)
on `vector(n)` or `halfvec(n)` columns, install pgvector separately in the ML image.

```sh
docker run --rm -i --network none --user postgres --entrypoint pgvexec \
  ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-ml --profile ml \
  --preload lance_tam --extension lance_tam \
  --extension pg_knowledge_base -bail -csv <<'SQL'
SELECT kb.sparql_update('INSERT DATA { <urn:enterprise> <urn:customerId> 101, 102 }');

CREATE TABLE tickets (id int, customer_id int, subject text, embedding real[]) USING lance;
INSERT INTO tickets VALUES
  (1, 101, 'Invoice missing',       '{0,0}'),
  (2, 102, 'Cannot find invoice',   '{0,1}'),
  (3, 101, 'No invoice for March',  '{0,2}'),
  (4, 102, 'Sign-in takes forever', '{10,0}'),
  (5, 101, 'Slow sign-in',          '{10,1}'),
  (6, 102, 'Login is slow',         '{10,2}'),
  (7, 101, 'Delay after sign-in',   '{10,3}'),
  (8, 102, 'Login stalls',          '{10,4}'),
  (9, 103, 'Login timed out',       '{10,5}');

CREATE TEMP TABLE selected AS
SELECT id, subject, embedding
FROM tickets
JOIN kb.sparql('SELECT ?customer_id WHERE { <urn:enterprise> <urn:customerId> ?customer_id }')
  AS customers(customer_id int) USING (customer_id);

SELECT count(*) AS tickets, max(subject) FILTER (WHERE is_medoid) AS example
FROM vexec_cluster.hdbscan_with_medoids('selected', 'id', 'embedding', 3, 2, 'cpu')
JOIN selected USING (id)
WHERE cluster_id >= 0
GROUP BY cluster_id
ORDER BY tickets DESC, example;
SQL
```

The join excludes customer 103. The final query counts the members of
each cluster and returns the subject of its medoid, the ticket with the
smallest sum of distances to the others in its cluster.

| tickets | example |
| ---: | --- |
| 5 | Login is slow |
| 3 | Cannot find invoice |

[HDBSCAN](modules/vexec_cluster/README.md#hdbscan) is experimental. It keeps
the input matrix in memory. The query excludes tickets it labels as noise
(`cluster_id = -1`).

### Cluster vectors in Docker

GitHub Actions builds `vexec_cluster` with `HDBSCAN_VULKAN=1` for amd64 and arm64
using the [pinned HDBSCAN sources](modules/vexec_cluster/README.md#build-and-install).
The `v0.7.0-full`, `v0.7.0-ml` and `v0.7.0-mobilitydb` images include
`vexec_cluster` and support CPU execution without GPU drivers. The base and
Parquet images omit it. The [CLI profiles](cli/pgvexec/README.md#extensions-and-profiles)
`--profile full` and `--profile ml` enable it automatically in their respective images.

Start a disposable PostgreSQL server with the ML image and check when it
accepts connections.

```sh
docker run -d --rm --network none --name vexec-cluster \
  -e POSTGRES_PASSWORD="$(openssl rand -hex 24)" \
  ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-ml
docker exec vexec-cluster pg_isready -h 127.0.0.1 -U postgres
```

Once the server is ready, try both methods on two groups of six points.

```sh
docker exec -i vexec-cluster psql -X -U postgres -v ON_ERROR_STOP=1 <<'SQL'
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_cluster;
CREATE TABLE samples (id bigint PRIMARY KEY, embedding real[]);
INSERT INTO samples SELECT i, ARRAY[100 * (i / 6), i % 6] FROM generate_series(0, 11) i;
SELECT * FROM vexec_cluster.kmeans('samples', 'id', 'embedding', 2) ORDER BY id;
SELECT * FROM vexec_cluster.hdbscan('samples', 'id', 'embedding', 3, 2) ORDER BY id;
SELECT * FROM vexec_cluster.hdbscan_medoids('samples', 'id', 'embedding', 3, 2);
SQL
```

The two medoids have IDs 2 and 8. Both HDBSCAN and K-means can use Vulkan
directly in PostgreSQL. [K-means](modules/vexec_cluster/README.md#k-means)
uses FP32 by default. Pass `compute_precision => 'fp64'` for double precision.
To try GPU execution, follow the
[GPU container instructions](modules/vexec_cluster/README.md#run-hdbscan-with-vulkan)
for [Intel or AMD](modules/vexec_cluster/README.md#intel-or-amd) or
[NVIDIA](modules/vexec_cluster/README.md#nvidia). The PostgreSQL process
needs access to the GPU when its container starts. Run
`docker stop vexec-cluster` to remove this CPU example first.

### Build and run the MobilityDB image

Run the published MobilityDB image directly.

```sh
docker run -d --name vexec-mobilitydb \
  -e POSTGRES_PASSWORD='replace-with-your-password' \
  -p 127.0.0.1:5434:5432 \
  -v vexec-mobilitydb-data:/var/lib/postgresql \
  ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-mobilitydb
```

The image preloads PostGIS alongside pg_vexec and enables PostGIS and MobilityDB
in the database named by `POSTGRES_DB` when it initializes a new cluster. Once
PostgreSQL accepts connections, verify the installation.

```sh
docker exec vexec-mobilitydb psql -U postgres -d postgres \
  -c 'SELECT mobilitydb_full_version();'
```

For an existing PostgreSQL 19 volume, add `postgis-3` to your existing
`shared_preload_libraries`, restart PostgreSQL, then run
`CREATE EXTENSION IF NOT EXISTS postgis;` and
`CREATE EXTENSION IF NOT EXISTS mobilitydb;` in each database that needs them.

To build the image locally, run this command from the repository root and
use `pg_vexec:local-mobilitydb` in the `docker run` command above.

```sh
docker build --build-arg BASE_IMAGE=ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-full \
  -t pg_vexec:local-mobilitydb - < docker/simple/Dockerfile.mobilitydb
```

## Run SQL from the shell

The [pgvexec CLI](cli/pgvexec/README.md) runs PostgreSQL SQL in an automatically
managed local workspace, with DuckDB-style command-line options. It starts
PostgreSQL with pg_vexec and Parquet enabled and removes temporary storage
when finished.

```sh
pgvexec --parquet sales=sales.parquet -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'

cat sales.jsonl | pgvexec --read-jsonl sales=- -csv -c \
  'SELECT region, sum(amount) FROM sales GROUP BY region'

cat sales.csv | pgvexec --read-csv sales=- --write-parquet result.parquet -c \
  'SELECT * FROM sales WHERE amount > 0'

pgvexec --extension pgvector -csv -c \
  "SELECT '[1,2,3]'::vector <-> '[1,2,4]'::vector AS distance"
```

Build with `make cli`; see the CLI guide for installation requirements,
stdin, persistent workspaces, extension profiles (`vector`, `gis`, `ml`, `full`)
and compatibility details. `--list-extensions` shows available and enabled
extensions, including compatibility with their vexec packs.
For scikit-learn inference, use
`--profile ml --param model_path=/models/score.joblib` with the
[CLI ML examples](cli/pgvexec/README.md#ml-inference-from-files).

## Run user-defined functions in batches

**Vectorized UDF support in pg_vexec is experimental.** Its API may change
between releases without backward compatibility.

A scalar SQL function can call a native, SQL, or PL/Python implementation once
per batch. Put one input column in each array and wrap the call in
`vexec.batch_value(...)`. For example, a native function that counts set
bits in an array of integers can serve this scalar SQL function.

```sql
CREATE FUNCTION count_bits(x integer) RETURNS integer
LANGUAGE SQL STABLE PARALLEL RESTRICTED
RETURN vexec.batch_value(bit_counts(ARRAY[x]));

SELECT count_bits(flags) FROM events;
```

The same definition works in ordinary PostgreSQL plans. Existing databases
can enable the SQL helper with `ALTER EXTENSION vexec UPDATE` after installing
the new library and restarting PostgreSQL. For the complete native CPU/CUDA
implementation, an in-database PyTorch example, and the batch contract, see
[Batch UDFs](examples/batch_udf/README.md).

For CPU inference with scikit-learn, the examples cache a trained
`StandardScaler` + `LinearRegression` pipeline in each backend and call
`predict()` on a batch. Both SQL-array and numeric-buffer functions preserve
NULLs. [scikit-learn examples](examples/batch_udf/README.md#scikit-learn)

Use a standard PostgreSQL `CREATE AGGREGATE` for batch aggregation. Its scalar
transition can call `vexec.batch_state(reducer(state, ARRAY[x], ...))`.
VecAgg passes one group's selected rows to the reducer and uses the declared
combine and final functions. A native transition can also expose an array
overload through `SUPPORT vexec.batch_aggregate`, including for an `internal`
state. The examples include a SQL dot product, a CPU/CUDA bit-count aggregate
and grouped PyTorch inference. [User-defined aggregates](examples/batch_udf/README.md#user-defined-aggregates)

Native functions can also read PostgreSQL or Arrow column buffers directly.
In vexec 1.3, declare `SUPPORT vexec.vector_function` on a scalar C function
or on the `SFUNC` of a standard `CREATE AGGREGATE`. A scalar handler writes
into the executor's output vector. A transition receives the input columns
and the state and row membership of each participating group. Both forms
avoid packing input columns into SQL arrays. The native bit-count example
implements both forms on CPU and CUDA. [Direct vector functions](examples/batch_udf/README.md#direct-vector-functions)

vexec 1.4 accepts aggregate-local `DISTINCT` and `ORDER BY` for batch and
native aggregate transitions. A C `WINDOW` function can consume ordered,
deduplicated frame batches or compute several results in one call.
`vexec.count_distinct` and `vexec.array_agg_by` expose both uses in SQL.
[Ordered aggregates and windows](examples/batch_udf/README.md#ordered-aggregates-and-windows)

## Stream embeddings to ML frameworks

Use SQL to select features and stream the results to a training or inference
process over Arrow Flight SQL. The model runs in the client process. To
store predictions in PostgreSQL, send an Arrow table of IDs and scores with
the Flight SQL ADBC driver's `adbc_ingest()` method.

On the server, preload `vexec` and `vexec_flight`, set
`vexec_flight.listen_addresses`, and use `vexec.mode = auto` or `force`.
Numeric embedding output is enabled by default. [Flight SQL setup](modules/vexec_flight/README.md#settings)

| PostgreSQL column | Arrow result |
| --- | --- |
| `vector(N)` or `halfvec(N)` | A fixed-shape tensor with `N` elements per row, in `float32` or `float16` respectively. |
| `vector` or `halfvec` without a declared dimension | A list of numbers per row. Lengths can vary. |
| `real[]` | A struct containing the numeric values, dimensions, and lower bounds. It preserves empty arrays and NULL elements. |

The example below uses a Flight SQL ADBC connection `conn`, an
`items.embedding` column of type `vector(768)`, and a trained PyTorch model
on the CPU. With PyArrow 26, each batch becomes a tensor of shape
`(batch_rows, 768)` that shares the Arrow values buffer.

```python
import torch

model.eval()
with conn.cursor() as cur, torch.inference_mode():
    cur.execute("SELECT id, embedding FROM items WHERE embedding IS NOT NULL")
    for batch in cur.fetch_record_batch():
        ids = batch.column(0)
        features = torch.from_dlpack(batch.column(1))
        scores = model(features)  # One score for each ID in this batch.
```

The PyTorch path has been tested end to end. TensorFlow and XGBoost can
consume the data through their Python APIs.

- **TensorFlow / Keras** can consume the fixed-shape column via
  `tf.convert_to_tensor(batch.column(1).to_numpy_ndarray())`. [TensorFlow tensor conversion](https://www.tensorflow.org/api_docs/python/tf/convert_to_tensor)
- **XGBoost** accepts a `pyarrow.Table` as input to `xgboost.DMatrix`.
  Select one numeric SQL column per feature for tabular training or scoring. [XGBoost input types](https://xgboost.readthedocs.io/en/release_3.0.0/python/python_intro.html#supported-data-structures-for-various-xgboost-functions)

Clients that expect text can select `embedding::text` or set
`vexec.arrow_embeddings = off` before preparing a query. [Embedding formats and compatibility](modules/vexec_flight/README.md#embeddings-and-real-arrays)

## Further reading

- Tune [single-server COUNT and top-K queries](doc/benchmarks/2026-12-21-topgroups/README.md) with EXPLAIN, shared counters and the optional `vexec.approx_top_k` aggregate.
- Diagnose [underestimated joins on a single server](doc/benchmarks/2026-12-21-adaptive/README.md) and compare runtime switching, repeated-key batches and staged replanning.
- Try the opt-in [ASOF join for indexed time-series lookups](doc/benchmarks/2026-12-14-asof/README.md#using-the-experimental-operator). See measurements for [per-symbol searches](doc/benchmarks/2026-12-21-asof/README.md), [batched quote builds](doc/benchmarks/2026-12-21-asof-build/README.md) and [time buckets for shuffled trades and sparse symbols](doc/benchmarks/2026-12-21-asof-probe/README.md).
- See how the extension works with PostgreSQL and the Apache Cloudberry port in the [architecture overview](doc/vectorized-postgresql-extension.md).
- Compare query timings across configurations in the [ClickBench and TPC-H measurements](doc/vectorized-postgresql-extension.md#measurements).
- To build a Docker image yourself, see the [base image Dockerfile](docker/simple/Dockerfile.base), [Parquet, full and ML build instructions](cli/pgvexec/README.md#build-the-docker-images), or [MobilityDB image Dockerfile](docker/simple/Dockerfile.mobilitydb).

## License

pg_vexec is licensed under Apache 2.0. Bundled third-party code retains its
license notices. The [Flight SQL authentication code](modules/vexec_flight/src/hba.c)
also carries the PostgreSQL License.
