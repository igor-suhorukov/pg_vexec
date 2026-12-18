# pg_vexec

**Faster analytics on standard PostgreSQL 19.**

pg_vexec is an extension that speeds up analytical queries by processing
rows in batches. Run reports directly on your existing tables and keep the
SQL, drivers, and tools your team already knows.

[Try it with Docker](#quick-start-with-docker) ·
[Install on PostgreSQL 19](#use-an-existing-postgresql-19-server)

In a local ClickBench comparison on a warm 10-million-row Parquet file,
PostgreSQL with pg_vexec and `vexec_parquet` ran all 43 queries in **2.17 s**.
ClickHouse Local took **2.56 s** on the same file, a **1.18×** speedup for
pg_vexec with 16 physical cores available to each engine.
[Benchmark results and setup](#benchmark-totals)

## What you can use it for

- **Product analytics.** Summarize events and orders for product reports and
  customer-facing dashboards.
- **GIS.** Speed up supported spatial joins and proximity queries with
  PostGIS. [Supported spatial operations](modules/vexec_postgis/README.md#spatial-joins)
- **Spatiotemporal analytics.** Find where vehicles were at a given time or
  which locations they passed with MobilityDB.
  [BerlinMOD measurements](doc/benchmarks/2026-12-15-berlinmod-executor/README.md)
- **BI and ML.** Run reporting joins and rollups, prepare model features with
  SQL, or score rows in batches with a trained Python model.
  [Batch inference examples](examples/batch_udf/README.md#scikit-learn)

We believe modern LLMs understand and work with PostgreSQL's SQL dialect
better than they do with the dialect of any other production OLTP or OLAP
database.

Use a schema-aware assistant to draft and refine queries faster. Your team
can review and test each change in the PostgreSQL tools it already knows.

## Quick start with Docker

Start PostgreSQL 19 with pg_vexec preinstalled. Replace the example password
before running these commands.

```sh
image=ghcr.io/igor-suhorukov/pg_vexec:19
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

The quick start uses the base image. Choose another tag for additional
integrations. All tags support Linux on AMD64 and ARM64.

| Image tag | When to use it |
| --- | --- |
| `19` | Run analytical queries on ordinary PostgreSQL tables. |
| `19-parquet` | Also read or write Parquet data on local storage or Amazon S3. |
| `19-full` | Parquet, `vexec_cluster`, pgvector 1.0.0, PostGIS, pg_trgm, hstore and pgcrypto. |
| `19-mobilitydb` | Everything in `19-full`, plus MobilityDB 1.3.3 for moving-object trajectories. |
| `19-ml` | Parquet, `vexec_cluster`, PL/Python, NumPy, SciPy, scikit-learn and joblib for batch inference. |

These tags follow the project's `main` branch. To keep a deployment on a
specific release, use its Git tag and add `-parquet`, `-full`, `-mobilitydb`,
or `-ml` for the corresponding image.

## Benchmark totals

These local measurements compare the same workloads with pg_vexec disabled
(`vexec.mode = off`) and with cost-based batch execution enabled
(`vexec.mode = auto`). Speedup is the `off` time divided by the `auto` time.

| Workload | pg_vexec off | pg_vexec auto | Speedup |
| --- | ---: | ---: | ---: |
| TPC-DS, SF1 with ORCA, all 99 queries | 43.11 s | 31.68 s | **1.36×** |
| TPC-H, SF1 with ORCA, all 22 queries | 8.09 s | 3.86 s | **2.09×** |
| CH-benCHmark, 10 warehouses, all 22 analytical queries | 6.081 s | 5.431 s | **1.12×** |
| PostgreSQL 19, 243 regression tests | 9.21 s | 8.46 s | **1.09×** |
| PostGIS 3.7.0, 137 core tests and 2 uninstall checks | 10.44 s | 9.56 s | **1.09×** |
| MobilityDB 1.4.0, 190 regression tests | 306.76 s | 122.36 s | **2.51×** |
| BerlinMOD/R, all 17 range queries on 154 trips | 2.698 s | 1.852 s | **1.46×** |
| Apache Sedona SpatialBench, SF1, all 12 queries, heap | 21.018 s | 6.951 s | **3.02×** |
| Apache Sedona SpatialBench, SF1, all 12 queries, GeoParquet | 32.071 s | 8.023 s | **4.00×** |
| ClickBench on Parquet, 10 million rows, all 43 queries, 16 workers requested | 218.00 s | 2.17 s | **100.55×** |
| NYC Taxi, Direct Parquet, 41.17 million rows, all 4 queries | 21.125 s | 0.213 s | **99.07×** |
| TSBS, 4,000 hosts and 4,000 trucks over seven days, all 45 cases | 224.721 s | 61.937 s | **3.63×** |
| TSBS, DevOps and IoT, all 29 distinct query types | 212.033 s | 55.689 s | **3.81×** |
| Star Schema Benchmark, SF1, all 13 queries, serial | 4.440 s | 1.968 s | **2.26×** |
| Star Schema Benchmark, SF1, all 13 queries, two local workers available | 1.643 s | 1.239 s | **1.33×** |
| H2O.ai Database-like Ops, 10 million input rows, all 24 cases, serial | 44.852 s | 27.383 s | **1.64×** |
| H2O.ai `GROUP BY`, 14 of the 24 cases | 24.019 s | 9.294 s | **2.58×** |
| H2O.ai `JOIN`, 10 of the 24 cases | 20.833 s | 18.088 s | **1.15×** |

The ClickBench baseline uses the same `vexec_parquet` table. The timing
includes changes in parallel worker selection and the use of Parquet
metadata. The TPC totals use the project's distributed Apache Cloudberry
port with ORCA. For queries on a single PostgreSQL server with ordinary
tables, see the [single-node TPC measurements](doc/benchmarks/2026-12-15-local-batches/README.md).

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

In `auto`, upstream expected-output checks reported differences in 31
PostgreSQL, 3 PostGIS, and 1 MobilityDB test files. The regression rows
report elapsed time.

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
| ClickBench Q21, count rows matching a URL substring | 1,575.11 ms | 64.11 ms | 24.57× |
| ClickBench Q24, wide Parquet top 10 | 1,588.66 ms | 125.74 ms | 12.63× |
| ClickBench Q27, first 10 nonempty search phrases by time | 1,497.30 ms | 21.77 ms | 68.77× |
| TSBS DevOps, hourly averages of ten CPU metrics per host | 3,563.85 ms | 569.14 ms | 6.26× |
| TSBS DevOps, high CPU usage across all hosts | 460.52 ms | 301.20 ms | 1.53× |
| TSBS IoT, average daily driving time | 61,824.09 ms | 9,177.18 ms | 6.74× |
| TSBS IoT, long driving sessions | 4,018.85 ms | 4,331.38 ms | 0.93× |
| TSBS IoT, latest truck locations | 16.25 ms | 8.20 ms | 1.98× |

ClickHouse Local 26.9.13.15 took 124 ms on Q21, 172 ms on Q24, and 40 ms on
Q27. Results matched on Q21 and Q27, and the ordered `WatchID` values
matched on Q24.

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
- ClickBench uses the same warm 10-million-row Parquet file and 16 physical
  cores for both engines. PostgreSQL uses `vexec_parquet` with `ANALYZE hits`,
  `parallel_workers=16` and `vexec.enable_agg_split=off`. ClickHouse Local
  uses `File(Parquet)` with `max_threads=16`. Plans launched 16 workers on
  35 queries in `off` and 41 in `auto`. The other `off` plans ran serially, and
  `auto` answered Q01 and Q07 from Parquet metadata. The table uses one warm
  `off` sweep and the median of three warm sweeps for `auto` and ClickHouse.
  Each engine uses its local client timer and SQL dialect. [Parquet fixture and harness](doc/benchmarks/2026-12-14-clickbench-parquet/README.md#reproduction)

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

With the `19-parquet` image, enable Parquet once in each database where you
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
| Query existing Parquet files or configure S3 storage | [Parquet tables](modules/vexec_parquet/README.md) |
| Send or receive Arrow data with a Flight SQL client | [Arrow Flight SQL setup](modules/vexec_flight/README.md#settings) |
| Use batch execution for pgvector distance calculations | [Supported pgvector versions and functions](modules/vexec_pgvector/README.md) |
| Cluster numeric arrays, pgvector or Lance columns | [HDBSCAN and local or distributed K-means](modules/vexec_cluster/README.md) are **experimental**. The SQL API may change in future releases. |
| Use batch execution for PostGIS spatial queries | [Supported PostGIS versions and functions](modules/vexec_postgis/README.md) |

The `19-full` and `19-mobilitydb` images include pgvector 1.0.0 and PostGIS.
With the other image tags, install the extension files separately. To enable
pgvector in a database, run `CREATE EXTENSION vector;`.
[Upgrade instructions for existing databases](modules/vexec_pgvector/README.md#upgrading-to-pgvector-100)

### Cluster vectors in Docker

GitHub Actions builds `vexec_cluster` with `HDBSCAN_VULKAN=1` for amd64 and arm64
using the [pinned HDBSCAN sources](modules/vexec_cluster/README.md#build-and-install).
The `19` and `19-parquet` images build and run without `vexec_cluster`.
The `19-full`, `19-ml` and `19-mobilitydb` images include it and support
CPU execution without GPU drivers. The
[CLI profiles](cli/pgvexec/README.md#extensions-and-profiles)
`--profile full` in `19-full` and `--profile ml` in `19-ml` enable it automatically.

Start a disposable PostgreSQL server with the ML image and check when it
accepts connections.

```sh
docker run -d --rm --network none --name vexec-cluster \
  -e POSTGRES_PASSWORD="$(openssl rand -hex 24)" ghcr.io/igor-suhorukov/pg_vexec:19-ml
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

From the repository root, build on the published full image.

```sh
docker build --build-arg BASE_IMAGE=ghcr.io/igor-suhorukov/pg_vexec:19-full \
  -t pg_vexec:19-mobilitydb - < docker/simple/Dockerfile.mobilitydb

docker run -d --name vexec-mobilitydb \
  -e POSTGRES_PASSWORD='replace-with-your-password' \
  -p 127.0.0.1:5434:5432 \
  -v vexec-mobilitydb-data:/var/lib/postgresql \
  pg_vexec:19-mobilitydb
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

- Try the opt-in [ASOF join for indexed time-series lookups](doc/benchmarks/2026-12-14-asof/README.md#using-the-experimental-operator) and review its measurements and limitations.
- See how the extension works with PostgreSQL and the Apache Cloudberry port in the [architecture overview](doc/vectorized-postgresql-extension.md).
- Compare query timings across configurations in the [ClickBench and TPC-H measurements](doc/vectorized-postgresql-extension.md#measurements).
- To build a Docker image yourself, see the [base image Dockerfile](docker/simple/Dockerfile.base), [Parquet, full and ML build instructions](cli/pgvexec/README.md#build-the-docker-images), or [MobilityDB image Dockerfile](docker/simple/Dockerfile.mobilitydb).

## License

pg_vexec is licensed under Apache 2.0. Bundled third-party code retains its
license notices. The [Flight SQL authentication code](modules/vexec_flight/src/hba.c)
also carries the PostgreSQL License.
