# pg_vexec

## Vectorized analytics, machine learning and knowledge graphs on PostgreSQL 19.

pg_vexec is an open-source extension that adds [vectorized execution](doc/vectorized-postgresql-extension.md)
to PostgreSQL 19. It processes rows in batches to speed up scans, joins
and aggregations on your existing tables. Keep your SQL, drivers and BI
tools. After installation and a server restart, you can enable pg_vexec
for a single reporting connection.

A report on average daily driving time for 4,000 trucks took **9.2 seconds**
with pg_vexec, down from **61.8 seconds**. That [local benchmark](doc/benchmarks/2026-12-18-tsbs-complete/README.md)
used seven days of simulated data. Across all 45 fleet and monitoring
test cases, total query time fell from 225 to 62 seconds (**3.63×**).

[Try the sales report demo](cli/pgvexec/README.md#compare-a-sales-report-in-docker) ·
[Benchmark totals](#benchmark-totals) ·
[Docker quick start](#quick-start-with-docker) ·
[Build from source](#build-from-source) ·
[Modules and integrations](modules/vexec/README.md#optional-modules-and-tools)

## What you can do with pg_vexec

### Reporting and historical data

- **Keep sales dashboards current.** Break down today's orders by store,
  product or region directly on your application tables. [Compare the same
  sales report](cli/pgvexec/README.md#compare-a-sales-report-in-docker) with
  batch execution on and off.
- **Export and recover a database snapshot.** Use [pg_dump_parquet](modules/pg_dump_parquet/README.md)
  to write Parquet files or Iceberg tables locally or to S3. Restore the
  schema and rows in one transaction, or read the files directly with Arrow.
- **Move a table or query result.** With the optional `vexec_parquet` module,
  use [COPY with Parquet or Iceberg](modules/vexec_parquet/README.md#copy-with-parquet-or-iceberg)
  for server files and S3. Use `psql \copy` for a Parquet file on the client.
- **Compare this season with last year.** Query recent orders in PostgreSQL
  alongside archived orders in [Parquet on S3](modules/vexec_parquet/README.md#quick-start).
  Compare revenue by product category without importing the archive first.
- **Revisit a month-end report.** Pin the [Iceberg snapshot](modules/vexec_parquet/README.md#iceberg-snapshots)
  used at close or tag a [Parquet export in lakeFS](modules/vexec_parquet/README.md#lakefs-versions-of-parquet-exports).
  Compare that version with today's figures to see how late orders and
  corrections changed the totals.

### Data lake analytics with Lakekeeper

Connect [`vexec_parquet`](modules/vexec_parquet/README.md#iceberg-snapshots)
to Lakekeeper's Iceberg REST catalog. Lakekeeper can issue temporary S3
credentials so PostgreSQL can read the data directly from storage.

- **Report on revenue by country.** Join orders in an Iceberg table with
  customer records in PostgreSQL. Run the query from your existing BI tool
  without importing the order history.
- **Manage access for each analyst.** Configure a separate Lakekeeper token
  for each PostgreSQL login. You can then grant or revoke access to Iceberg
  tables and registered Parquet exports in Lakekeeper. Changes take effect
  when the next transaction loads the table.
- **Investigate a change in report totals.** Enable catalog auditing to
  match a PostgreSQL query ID to the Lakekeeper request and Iceberg snapshot.
  Compare snapshot IDs to see whether two runs used the same table version.

### Time series and location data

- **Investigate a spike in CPU usage.** Find the busiest hosts during an
  incident and compare their hourly averages with the previous week.
  The [monitoring benchmark](doc/benchmarks/2026-12-18-tsbs-complete/README.md#devops)
  covers both individual servers and a fleet of 4,000 hosts.
- **Find gaps in delivery coverage.** Match stops to service areas with
  [PostGIS](modules/vexec_postgis/README.md#spatial-joins). Count deliveries
  outside each depot's assigned area to see where boundaries need adjusting.
- **Review fleet performance.** Compare [actual and projected fuel consumption](doc/benchmarks/2026-12-18-tsbs-complete/README.md#iot)
  by truck. Use [MobilityDB](#build-and-run-the-mobilitydb-image) to
  reconstruct where a vehicle was at a given time or which stops it passed.
- **Match trades to market prices.** For each trade, look up the most recent
  quote for the same instrument at or before the trade time. The
  [experimental ASOF join](doc/benchmarks/2026-12-14-asof/README.md#using-the-experimental-operator)
  handles this lookup in batches when enabled.

### Search and clustering

- **Search a knowledge base by meaning.** Match a customer's question to
  help articles using [pgvector](modules/vexec_pgvector/README.md) embeddings.
  Filter by language and product version in SQL, then rank the matching
  articles by cosine distance.
- **Recommend products that are in stock.** Find alternatives for every
  item in a shopping cart with [one scan of the catalog](modules/vexec_pgvector/README.md#exact-batch-nearest-neighbors).
  Use a SQL view to limit the search to the customer's local inventory.
- **Measure search quality as you tune an index.** Use `batch_topk` to
  find the ten closest matches by Euclidean distance for each test query.
  Check how many of those ten an approximate index retrieves at each setting.
- **Discover recurring themes in product reviews.** Use [HDBSCAN](modules/vexec_cluster/README.md#hdbscan)
  to group review embeddings without choosing the number of topics in advance.
  [Cluster each product separately](modules/vexec_cluster/README.md#cluster-each-group)
  and read one representative review from each group.
- **Build customer segments for a campaign.** Choose how many segments
  you want and use [K-means](modules/vexec_cluster/README.md#k-means) to
  group customers by purchase frequency, spending and time since their
  last order. Join the results to campaign responses by customer ID to
  compare response rates across segments.

[Try clustering in Docker](modules/vexec_cluster/README.md#cluster-vectors-in-docker)
with sample data. HDBSCAN and K-means are experimental.

### Machine learning

- **Prioritize customers for follow-up.** Apply a trained churn model to
  account activity with [scikit-learn in PostgreSQL](examples/batch_udf/README.md#scikit-learn).
  The experimental batch functions let you rank accounts by predicted
  risk in the same SQL query.
- **Run inference on a separate ML server.** Select documents in SQL,
  [stream their embeddings to PyTorch](modules/vexec_flight/README.md#stream-embeddings-to-ml-frameworks)
  over Arrow Flight SQL and write predictions back by document ID.

### Knowledge graphs and AI agents

- **Identify customers affected by an outage.** Follow service dependencies
  in a knowledge graph with SPARQL, then join the affected account IDs to
  customer records in SQL. [R2RML mappings](https://github.com/igor-suhorukov/pg_knowledge_base#r2rml)
  let you expose existing tables as RDF without copying their rows.
- **Find recurring issues for a customer segment.** Use SPARQL to select
  enterprise accounts from a knowledge graph, then group their support
  tickets by similarity. The [Lance and SPARQL example](modules/vexec_cluster/README.md#analyze-support-tickets-with-lance-and-sparql)
  uses experimental clustering to return a count and one representative
  subject per issue.
- **Give an agent access to approved reports.** Connect an AI assistant
  through [MCP](mcp/README.md) with a dedicated read-only PostgreSQL role.
  Ask which regions missed their sales targets and let PostgreSQL return
  the totals for each region.
- **Analyze files on your laptop.** Ask an agent using the [pgvexec skill](cli/pgvexec/README.md#agent-skill)
  to check the dates in a shipment export, flag duplicate orders and save
  the exceptions as Parquet. The [CLI](cli/pgvexec/README.md) runs SQL on
  CSV, JSON and Parquet files in a temporary local database.

## Benchmark totals

These local measurements compare the same workloads with pg_vexec disabled
(`vexec.mode = off`) and with cost-based batch execution enabled
(`vexec.mode = auto`). Speedup is the ratio of `off` to `auto` time,
calculated before rounding.

| Workload | pg_vexec off | pg_vexec auto | Speedup | Speedup (under QEMU ARM64) |
| --- | ---: | ---: | ---: | ---: |
| TPC-DS, SF1, heap, 99/99 completed pairs | 217.88 s | 44.71 s | **4.87×** | **12.54×** |
| TPC-H, SF1, indexed heap, 22/22 completed pairs | 14.91 s | 8.80 s | **1.69×** | **2.76×** |
| CH-benCHmark, 10 warehouses, all 22 analytical queries | 11.662 s | 10.361 s | **1.13×** | **0.99×** |
| Join Order Benchmark (JOB), IMDb 74.19 million rows, all 113 queries | 203.513 s | 92.804 s | **2.19×** | **2.95×** |
| PostgreSQL 19, 243 regression tests | 5.315 s | 5.308 s | **1.00×** | **1.11×** |
| PostGIS 3.7.0, 137 core tests and 2 uninstall checks | 8.887 s | 7.904 s | **1.12×** | **1.32×** |
| MobilityDB 1.4.0, 190 regression tests | 313.789 s | 161.213 s | **1.95×** | **1.87×** |
| BerlinMOD/R, all 17 range queries on 154 trips | 3.439 s | 2.370 s | **1.45×** | **1.69×** |
| Apache Sedona SpatialBench, SF1, all 12 queries, heap | 29.481 s | 10.660 s | **2.77×** | **4.85×** |
| Apache Sedona SpatialBench, SF1, all 12 queries, GeoParquet | 43.241 s | 13.524 s | **3.20×** | **3.55×** |
| ClickBench on Parquet, 10 million rows, all 43 queries, 16 workers requested | 241.259 s | 2.081 s | **115.92×** | **268.97×** |
| NYC Taxi, direct Parquet, 41.17 million rows, all 4 queries, warm cache | 16.010 s | 0.120 s | **133.14×** | **125.54×** |
| TSBS, 4,000 hosts and 4,000 trucks over seven days, all 45 cases | 337.800 s | 129.063 s | **2.62×** | **2.67×** |
| TSBS, DevOps and IoT, all 29 distinct query types | 312.020 s | 120.048 s | **2.60×** | **2.80×** |
| Star Schema Benchmark, SF1, all 13 queries, serial | 3.251 s | 1.146 s | **2.84×** | **7.08×** |
| Star Schema Benchmark, SF1, all 13 queries, two local workers available | 1.423 s | 0.864 s | **1.65×** | **3.73×** |
| H2O.ai Database-like Ops, 10 million input rows, all 24 cases, serial | 38.213 s | 24.028 s | **1.59×** | **1.78×** |
| H2O.ai `GROUP BY`, 14 of the 24 cases | 20.189 s | 7.925 s | **2.55×** | **3.36×** |
| H2O.ai `JOIN`, 10 of the 24 cases | 18.025 s | 16.103 s | **1.12×** | **1.01×** |

TPC-DS and TPC-H used PostgreSQL 19's native planner. The QEMU runs explicitly
set `vexec.orca = off` in both modes. TPC-DS ran with `enable_nestloop = off`
and TPC-H used three supporting indexes. All 121 queries ran once per mode
on each platform and matched DuckDB's reference answers.
[Run details](doc/benchmarks/README.md#tpc-ds-and-tpc-h) ·
[x86-64 timings (CSV)](doc/benchmarks/2027-01-01-tpc-sf1-complete.csv) ·
[QEMU ARM64 timings (CSV)](doc/benchmarks/2027-01-01-tpc-sf1-qemu-arm64.csv)

The QEMU column compares `off` and `auto` on the same ARM64 build for each
workload. Several suites ran concurrently on the x86-64 host. The emulated
regression timings include failed tests. From `off` to `auto`, failures rose
from 10 to 38 in PostgreSQL, from 0 to 3 in PostGIS and from 5 to 6 in MobilityDB.

The [December 30 runs](doc/benchmarks/2026-12-30-readme.csv) for the other
workloads used a Ryzen 9 9955HX3D with telemetry and work profiling disabled.
The `off` runs used `5f0f514` and the `auto` runs used `e889884`. Single-server
tests ran on PostgreSQL 19 (`29552d6`). Some suites shared the
machine, so cache and I/O contention affected the totals. ClickBench
and Taxi ran separately. Some individual queries were slower in `auto`.

The CSV gives milliseconds per run. PostgreSQL and PostGIS use the
median suite time over six runs per mode. ClickBench uses the median
of three `auto` totals with the worker pool enabled. Taxi sums each
query's median over three `auto` runs. Other timings use one sweep.
The TSBS fixture includes the four measurement tables read by the 45 cases.

In `auto`, 31 PostgreSQL tests, three PostGIS tests and one MobilityDB
test differed from upstream expectations. These differences were also
present before the heap scan changes.

[Benchmark setup](doc/benchmarks/README.md) ·
[December 22 timings (CSV)](doc/benchmarks/2026-12-22-readme.csv) ·
[Regression test differences](doc/benchmarks/README.md#regression-tests) ·
[Compare your own workload](modules/vexec/README.md#compare-your-own-report)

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

Once `pg_isready` reports `accepting connections`, open `psql`.

```sh
docker exec vexec pg_isready -h 127.0.0.1 -U postgres
docker exec -it vexec psql -U postgres -d postgres
```

Point your BI tool at `127.0.0.1:5433`. Use `postgres` for both the database
and user, and enter the password you chose. The `vexec-data` volume keeps
your data between `docker stop vexec` and `docker start vexec`.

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
EXPLAIN (ANALYZE, COSTS OFF) SELECT sum(amount_cents) FROM demo_orders;
```

The total is `14950000` cents. Look for `Vec Seq Scan` or `Vec Aggregate` in
the plan to see which steps ran in batches. [Compare your own report](modules/vexec/README.md#compare-your-own-report)
with batch execution on and off. Type `\q` to leave `psql`.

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

[Query local files](cli/pgvexec/README.md) ·
[Cluster vectors in Docker](modules/vexec_cluster/README.md#cluster-vectors-in-docker) ·
[Run ML inference](cli/pgvexec/README.md#ml-docker-image)

<details>
<summary>How image tags and revisions work</summary>

When publishing images, the [release workflow](.github/workflows/publish-image.yml)
updates `19`, `latest` and their variants only if GitHub lists that release
as the latest stable version. To check the Git revision in an image, run this command.

```sh
docker run --rm --entrypoint cat ghcr.io/igor-suhorukov/pg_vexec:v0.7.0-ml \
  /usr/share/postgresql/19/pg_vexec.commit
```

</details>

## Build from source

### Use an existing PostgreSQL 19 server

From the repository root, build the core extension with a C compiler, GNU
Make, and the server development headers for your PostgreSQL 19 installation.
Use that installation's `pg_config` path in both commands. Run the install
step with permission to write to the PostgreSQL installation.

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS=vexec
make PG_CONFIG=/usr/local/pgsql/bin/pg_config EXTENSIONS=vexec install
```

Add `vexec` to `shared_preload_libraries` in `postgresql.conf`, keeping any
libraries already listed, and restart PostgreSQL. Docker configures
preloading for new clusters only. For an existing PostgreSQL 19 volume,
make the same configuration change.

Run `SET vexec.mode = auto;` in one session to [test your workload](modules/vexec/README.md#compare-your-own-report).
To enable it by default, set `vexec.mode = auto` in `postgresql.conf` and
reload the configuration.

Preloading enables the planner. If you also want the SQL functions that
list available operations, run `CREATE EXTENSION vexec;` in your database.

### Build Docker images

To build the [base image](docker/simple/Dockerfile.base) from the current
Git commit, run these commands from the repository root.

```sh
revision=$(git rev-parse HEAD)
git archive "$revision" | docker build -f docker/simple/Dockerfile.base \
  --build-arg REVISION="$revision" -t pg_vexec:19 -
```

In the [Docker quick start](#quick-start-with-docker), set `image=pg_vexec:19`
and skip `docker pull`. See the [CLI guide](cli/pgvexec/README.md#build-the-docker-images)
to build the Parquet, full and ML images.

### Build and run the MobilityDB image

<details>
<summary>Build and start MobilityDB 1.4 on PostgreSQL 19</summary>

Use the MobilityDB image to [query vehicle trajectories](doc/benchmarks/2026-12-15-berlinmod-executor/README.md).
The Dockerfile in this checkout pins [MobilityDB 1.4.0-beta1](https://github.com/MobilityDB/MobilityDB/releases/tag/v1.4.0-beta1).
It reports SQL extension version `1.4.0`. The published
`v0.7.0-mobilitydb` image contains 1.3.3.

Build on a full image from the same checkout to include the
[single-server trajectory optimizations](doc/benchmarks/2026-12-22-mobilitydb/README.md).
For long planar tracks, see the [grouped route minimum measurements](doc/benchmarks/2026-12-22-route-minimum/README.md)
and the `EXPLAIN` counters for tree reuse, ties and crossings.
The [image workflow](.github/workflows/publish-image.yml) builds the
base, Parquet, cluster and full images in order. To add MobilityDB to
an existing full image, set `BASE_IMAGE` to its tag. This keeps its
installed pg_vexec version.

```sh
docker build --build-arg BASE_IMAGE=pg_vexec:19-full \
  -t pg_vexec:19-mobilitydb - < docker/simple/Dockerfile.mobilitydb
```

Use a fresh data volume and replace the example password. Changing the
container image alone does not upgrade an existing extension.

```sh
docker run -d --name vexec-mobilitydb \
  -e POSTGRES_PASSWORD='replace-with-your-password' \
  -p 127.0.0.1:5434:5432 \
  -v vexec-mobilitydb-14-data:/var/lib/postgresql \
  pg_vexec:19-mobilitydb -c vexec.mode=auto
```

The image preloads PostGIS alongside pg_vexec and enables PostGIS and MobilityDB
in the database named by `POSTGRES_DB` when it initializes a new cluster. Once
PostgreSQL accepts connections, verify the installation.

```sh
docker exec vexec-mobilitydb psql -U postgres -d postgres \
  -c "SELECT extversion FROM pg_extension WHERE extname = 'mobilitydb';"
```

For an existing PostgreSQL 19 volume, add `postgis-3` to your existing
`shared_preload_libraries`, restart PostgreSQL, then run
`CREATE EXTENSION IF NOT EXISTS postgis;` and
`CREATE EXTENSION IF NOT EXISTS mobilitydb;` in each database that needs them.

</details>

## License

If you build on pg_vexec, we appreciate a link to
[pg_vexec by Igor Suhorukov](https://github.com/igor-suhorukov/pg_vexec)
in your README or product documentation. See [AUTHORS](AUTHORS) for
contributors and [CITATION.cff](CITATION.cff) for citation details.

Original pg_vexec code is licensed under [Apache 2.0](LICENSE). Third-party
code retains its own terms. Portions of the [aggregate executor](modules/vexec/exec/aggtrans.c),
[join planner](modules/vexec/plan/join.c) and [Flight SQL authentication code](modules/vexec_flight/src/hba.c)
carry the PostgreSQL License. See [NOTICE](NOTICE) for the full text and
third-party credits.

The core extension installs `LICENSE` and `NOTICE` in
`$(pg_config --sharedir)/pg_vexec/`. Flight SQL, `pg_dump_parquet` and the
optional `vexec_postgres_fdw` build install their own copies in separate
directories under `$(pg_config --sharedir)`.

Created by [Igor Suhorukov](https://github.com/igor-suhorukov) ·
[Apache 2.0](LICENSE) · [Cite pg_vexec](CITATION.cff)

### Check the installed build

After installing this checkout and restarting PostgreSQL with `vexec`
preloaded, you can read the library metadata in any database.

```sql
SHOW vexec.version;
SHOW vexec.author;
SHOW vexec.homepage;
```

For a single row with the project name and license as well, install the
SQL extension with `CREATE EXTENSION vexec;`. In a database with an older
version, run `ALTER EXTENSION vexec UPDATE;` to get the function added in 1.10.

```sql
SELECT * FROM vexec.about();
```

The version reported here is the loaded library version. PostgreSQL tracks
the SQL extension version separately in `pg_extension.extversion`.
Run `pgvexec -version` to identify the command line client.
