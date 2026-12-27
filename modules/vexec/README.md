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

## Repeated MIN and MAX reports on local tables

If many paths through a join reach the same row, a minimum or maximum only
needs to see that row once. In `auto` mode, `vexec.enable_bridge_feedback`
defaults to `on`. It applies to eligible inner joins of at least four local
heap tables with integer keys, a selective text equality and extrema from
one table. Keep `vexec.enable_robust_transfer` at its default of `off` to
let the observed workload guide this choice.

The first complete serial execution uses the original join. After at least
65,536 index searches on the table supplying the extrema, a fresh plan in
the same session can try two sets of distinct keys. The next plans revert
if that trial saves less than about a fifth of the searches. This measures
index work, so even a retained plan may cost more time on some data.

Run the report again on the same connection. Use `EXPLAIN (VEXEC)` on
the SQL to see the `Bridge` decision. Observations expire after eight
fresh planning decisions, including plain EXPLAIN. A custom plan can
distinguish constant text parameters. Generic plans with unresolved
parameters keep their original path. No statement is replayed or forced
to replan. To disable this choice, run
`SET vexec.enable_bridge_feedback = off` before planning the query.

See the [paired experiments and limitations](../../doc/benchmarks/2026-12-22-bridge-feedback/README.md).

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
| Reuse a materialized view without changing reporting SQL | [vexec_matview](../vexec_matview/README.md) (experimental, also works on vanilla PostgreSQL 19) |
| Try a report across PostgreSQL 19 workers | [vexec_dist prototype](../vexec_dist/README.md) and [distributed execution design](../../doc/distributed-execution.md) |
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

## Foreign scan batches

A top-level SELECT can compute projections such as `x * 2 + 1` or
`length(label)` in `VecForeignScan`. The reader requests each input
column once and shares it across expressions. Local comparisons, NULL
tests and Boolean combinations can filter the batch before projection.
Columns used only in a filter are requested from the wrapper too.
In auto mode the estimate compares local kernel savings with batch setup
and row conversion.

A local `VecSort` accepts foreign batches for a full sort or a bounded
ORDER BY with LIMIT and OFFSET. Computed sort keys can run in the scan,
including keys omitted from the final output. PostgreSQL's ordering
operators and NULL placement still determine the result.

A plain or hashed `VecAgg` can also read foreign batches. In a local
`VecHashJoin`, both build and probe can read batches from foreign tables.
A probe under LIMIT or inside a subquery keeps its original scan. A join
already pushed to a server stays there. The FDW chooses its path, remote
restrictions, user mapping and cursor. Pushed-down aggregates remain
eligible too.

For window queries, a local sort orders the foreign batches by partition
and peer keys. `StreamingWindow` reads the resulting columns directly for
eligible `row_number`, `rank`, `dense_rank`, counts and bounded integer
`ROWS` frames with `sum`, `min` and `max`. Frame and peer state persist
across batches. With `EXPLAIN (ANALYZE, VERBOSE)`, look for `Window Input:
batches` and `Window Batches`. PostgreSQL's `WindowAgg` can still evaluate
other functions such as `lag` over a vectorized foreign input.

Parallel-aware, asynchronous and parameterized foreign scans keep their
existing paths. Streaming LIMIT, row locks, cursors, volatile projections
and system columns keep ordinary scans. The adapter only changes local
projections and filters for file_fdw, postgres_fdw and wrappers that
publish a batch reader.

Use `EXPLAIN (ANALYZE, VERBOSE)` on a query such as
`SELECT sum(amount) FROM foreign_sales WHERE region_id = 7`. Look for
`Vec Foreign Scan`, the filter and the `Foreign Input` property.

* `FDW slots` copies ordinary ForeignScan output into batches. This works
  with unmodified wrappers. Simple local comparisons on file_fdw and
  postgres_fdw can run as vector filters. Remote filters stay with the FDW.
* `FDW columns` uses an optional column callback, bypassing per-row
  iteration and tuple slots. Implement the installed
  [vexec_fdw.h](../../include/vexec_fdw.h) interface and publish a static
  descriptor from the handler. Implement the same remote restrictions and
  visibility as normal iteration. The existing scan state is shared with
  PostgreSQL's begin, rescan and end callbacks. The reader can decline
  before advancing the cursor. It must allow extra projected columns for
  local filters.

The [test wrapper](../vexec_test/fdw_test.c) implements both paths.
[test/vexec/fdw.sql](../../test/vexec/fdw.sql) compares results with
vectorization off, including a zero-column count, NULLs, short batches,
text, local filters, joins, full and bounded sorts, window frames, prepared
execution and callback fallback.
