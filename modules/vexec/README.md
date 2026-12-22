# vexec

`vexec` is the planner and executor behind [pg_vexec](../../README.md).
It adds batch execution to PostgreSQL 19 through planner hooks. You can
use it with ordinary PostgreSQL tables independently of the optional modules.

[Start with Docker](../../README.md#quick-start-with-docker) ·
[Install from source](../../README.md#use-an-existing-postgresql-19-server) ·
[Compare your own report](#compare-your-own-report)

## Choose an execution mode

The default is `off`. Use `SET vexec.mode = auto` in one session to
evaluate a workload. To enable cost-based planning by default, set
`vexec.mode = auto` in `postgresql.conf`. The Docker quick start sets
this option on the server command line.

| `vexec.mode` | Planner behavior |
| --- | --- |
| `off` | Use ordinary PostgreSQL plans. |
| `explain` | Cost and record batch alternatives without selecting them. |
| `auto` | Let the planner choose between batch and row operations by estimated cost. |
| `force` | Prefer available batch alternatives for testing. Queries that read only system catalogs, including expanded metadata views, retain cost-based selection so selective index probes stay available. |

## Read an execution plan

If you ran the [Docker quick start](../../README.md#run-your-first-query),
reuse `demo_orders` in the same connection. Otherwise, create it in `psql`.

```sql
CREATE TEMP TABLE demo_orders AS
SELECT n AS order_id, 100 + (n % 100) AS amount_cents
FROM generate_series(1, 100000) AS orders(n);

ANALYZE demo_orders;
```

Use `EXPLAIN` with the `VEXEC` option to inspect the planner's choices.

```sql
SET vexec.mode = auto;
EXPLAIN (ANALYZE, VEXEC, COSTS OFF)
SELECT sum(amount_cents) FROM demo_orders;
```

Look for `Vec Seq Scan` or `Vec Aggregate` to see which steps ran in batches.
In `auto` mode, PostgreSQL weighs batch execution for scans, filters, joins,
aggregates, and sorts against its usual operations. A plan can use both.
The `VEXEC` details show the alternatives the planner considered.

To compare a query with ordinary PostgreSQL execution, switch off batch
processing for your connection, run the query again, and restore the
session default.

```sql
SET vexec.mode = off;
EXPLAIN (ANALYZE, COSTS OFF)
SELECT sum(amount_cents) FROM demo_orders;
RESET vexec.mode;
```

## Compare your own report

Choose a read-only query that scans, joins or aggregates many rows.
Run the same SQL with `SET vexec.mode = off` and `SET vexec.mode = auto`
in the same session. Check the results in both modes, then compare
`Execution Time` from `EXPLAIN (ANALYZE, TIMING OFF)`. Warm up both
plans and alternate several runs to reduce the effect of caching.

Use `RESET vexec.mode` to return to your configured default. Type `\q`
to leave `psql`. See the [benchmark setup](../../doc/benchmarks/README.md#benchmark-setup)
for the datasets and settings behind the published results.

## Optional modules and tools

| If you want to… | Guide |
| --- | --- |
| Read and write Parquet locally or on S3 | [Parquet tables](../vexec_parquet/README.md) |
| Query Iceberg snapshots or publish changes through a REST catalog | [Iceberg, Lakekeeper, Polaris and Gravitino](../vexec_parquet/README.md#iceberg-snapshots) |
| Version Parquet exports on S3 | [lakeFS branches, tags and commits](../vexec_parquet/README.md#lakefs-versions-of-parquet-exports) |
| Attach an existing Lance dataset or create a table with `USING lance` | [Lance tables and indexes](https://github.com/igor-suhorukov/pg_lance_tam#using-it) |
| Read and update RDF from SQL | [SPARQL queries, updates and mappings](https://github.com/igor-suhorukov/pg_knowledge_base#using-it) |
| Store tables in native DuckDB columnar storage | [DuckDB tables and ClickBench comparison](../vexec_duckdb/README.md) (experimental, separate build) |
| Send or receive Arrow data with a Flight SQL client | [Arrow Flight SQL setup](../vexec_flight/README.md#settings) |
| Use batch execution for pgvector distance calculations | [Supported pgvector versions and functions](../vexec_pgvector/README.md) |
| Find exact neighbors for several vectors in one scan | [pgvector batch_topk](../vexec_pgvector/README.md#exact-batch-nearest-neighbors) |
| Cluster numeric arrays, pgvector or Lance columns | [HDBSCAN and local or distributed K-means](../vexec_cluster/README.md) are **experimental**. The SQL API may change in future releases. |
| Summarize recurring issues for a customer segment | [Lance, SPARQL and HDBSCAN](../vexec_cluster/README.md#analyze-support-tickets-with-lance-and-sparql) |
| Use batch execution for PostGIS spatial queries | [Supported PostGIS versions and functions](../vexec_postgis/README.md) |
| Run SQL over Parquet, CSV or JSON from the shell | [pgvexec CLI](../../cli/pgvexec/README.md) |
| Give an AI agent access to local files or a PostgreSQL server | [CLI skill](../../cli/pgvexec/README.md#agent-skill) or [read-only DBHub MCP configuration](../../mcp/README.md) |
| Run custom functions and aggregates in batches | [Batch UDFs](../../examples/batch_udf/README.md) (experimental) |
| Run a model inside PostgreSQL | [scikit-learn](../../examples/batch_udf/README.md#scikit-learn), [PyTorch](../../examples/batch_udf/README.md#in-database-ml-inference) or [inference from files](../../cli/pgvexec/README.md#ml-inference-from-files) |
| Run a model outside PostgreSQL | [Stream embeddings with Arrow Flight SQL](../vexec_flight/README.md#stream-embeddings-to-ml-frameworks) |
| Query moving objects with MobilityDB | [MobilityDB image](../../README.md#build-and-run-the-mobilitydb-image) |

## Further reading

- Tune [single-server COUNT and top-K queries](../../doc/benchmarks/2026-12-21-topgroups/README.md) with EXPLAIN, shared counters and the optional `vexec.approx_top_k` aggregate.
- Diagnose [underestimated joins on a single server](../../doc/benchmarks/2026-12-21-adaptive/README.md) and compare runtime switching, repeated-key batches and staged replanning.
- Try the opt-in [ASOF join for indexed time-series lookups](../../doc/benchmarks/2026-12-14-asof/README.md#using-the-experimental-operator). See measurements for [per-symbol searches](../../doc/benchmarks/2026-12-21-asof/README.md), [batched quote builds](../../doc/benchmarks/2026-12-21-asof-build/README.md) and [time buckets for shuffled trades and sparse symbols](../../doc/benchmarks/2026-12-21-asof-probe/README.md).
- See how the extension works with PostgreSQL and the Apache Cloudberry port in the [architecture overview](../../doc/vectorized-postgresql-extension.md).
- Compare query timings across configurations in the [ClickBench and TPC-H measurements](../../doc/vectorized-postgresql-extension.md#measurements).
