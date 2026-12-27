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
| Limit concurrent work and buffer memory on one PostgreSQL server | [vexec_resource](../vexec_resource/README.md) |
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
In auto mode the estimate compares local kernel savings with batch setup,
the projected column count, row conversion and estimated demand. A direct
`LIMIT` or `OFFSET` bounds each request by the number of output rows still
needed. The parent Limit node enforces the result and checks ties. An
opaque bound or a volatile expression can require single-row reads.
PostgreSQL evaluates scalar targets and qualifications on demand alongside
vector expressions. The executor replays failed rows in input order.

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
across batches.

`VecForeignWindow` also reads ordered batches. A ring of owned rows
supports `lag` and `lead` with constant offsets up to 4096 in either
direction and optional constant defaults. The estimated ring must fit in
`work_mem`. For `ROWS UNBOUNDED PRECEDING` it can stream `first_value`,
`last_value` and `nth_value` with a positive constant position.

The buffered path holds one partition at a time in a PostgreSQL tuplestore
and spills under `work_mem` pressure. It supports ranks, `ntile` with a
positive constant, `percent_rank`, `cume_dist`, frame value functions,
counts, smallint and integer sums and averages, and integer minima and
maxima. It handles `ROWS`, `GROUPS` and `RANGE`, including exclusions.
Offsets must be nonnegative integer constants within the int32 range.
Offset RANGE uses the ordering operator family's built-in in-range
function. Frames with moving extrema or large exclusions may require
revisiting rows. See `Window Batches`, `Window Partitions`, `Spilled
Partitions` and `Peak Window Space` in EXPLAIN ANALYZE.

Window functions must appear directly in the window output and use
supported column arguments. Other combinations, dynamic bounds,
`FILTER`, null treatment clauses and window run conditions retain the
PostgreSQL window node when no specialized path applies. Its input may
still use vector scans and sorts.

Row locks, cursors, system columns and asynchronous scans retain their
original paths. The adapter changes local projections and filters only
for file_fdw, postgres_fdw and wrappers with a batch reader or adapter.
Parallel-aware scans require a native v2 reader. The ForeignScan owns the
shared state, including when it runs below a Gather.

Use `EXPLAIN (ANALYZE, VERBOSE)` on a query such as
`SELECT sum(amount) FROM foreign_sales WHERE region_id = 7`. Look for
`Vec Foreign Scan`, the filter and the `Foreign Input` property.

* `FDW slots` copies ordinary ForeignScan output into batches where there
  is no applicable column reader or a reader declines before the first row.
* `FDW columns` obtains columns from the wrapper or an independent adapter.
  Both bypass per-row iteration and preserve remote filters.

### Adapters for unmodified wrappers

On PostgreSQL 19.0 the standard vexec build recognizes the stock
`file_fdw` and `postgres_fdw` modules. They keep their installed libraries,
servers, user mappings and foreign tables. Check `Foreign Adapter` in
`EXPLAIN (ANALYZE, VERBOSE)` to see which reader ran.

* The file adapter uses the wrapper's open COPY decoder for text, CSV
  and binary. Programs, soft error handling and default expressions
  retain the wrapper's row path.
* The remote adapter runs the FDW's generated SQL in a dedicated cursor
  on the connection already acquired for the scan. It respects the
  wrapper's fetch size and uses PostgreSQL text input functions. The
  adapter closes its cursor on rescan or early shutdown. Parameterized
  remote SQL and pending asynchronous requests retain row execution.
  Building this adapter requires the libpq headers and library.

These two adapters read private PostgreSQL 19.0 scan-state fields. They
check the compiled version, loaded module version and callback identity.
Other versions require a layout review before enabling these adapters.
Set `vexec.enable_fdw_adapters = off` on installations with customized
contrib layouts or to compare with the ordinary slot path. Wrapper-provided
readers take precedence and remain available with adapters disabled.

A separate C module can register a static `VexecFdwAdapter` using
`vexec_fdw_publish_adapter` from [vexec_fdw.h](../../include/vexec_fdw.h).
Bind it to the actual IterateForeignScan function. Its begin callback
receives the initialized scan and projected attributes. It can decline
before advancing the source. Its next callback supplies native columns,
and its end callback runs before the wrapper rescans or closes. The
adapter needs access to the source's buffers or decoder and must preserve
the wrapper's visibility, restrictions, permissions and snapshot. PostgreSQL
has no general column interface for a row-only wrapper.

### Native readers

Version 1 uses arrays of Datums and NULL flags. Version 2 negotiates
per-column layouts through `VexecFdwRequest` and accepts `VexecColumn`
buffers, constant values, dictionary codes, validity and a visibility
bitmap. Allocate in the callback's batch context or register a single
loan using `vexec_fdw_borrow`. Compatible buffers can be read directly.
Release runs on reset, rescan, early shutdown or error. Set `may_raise`
for readers whose decoding can raise a data error. The planner and
executor can then preserve the order of local errors. Inspect
`Foreign Batch API`, `Foreign Batches`, `Foreign Rows Read`, `Maximum
Fetch Rows`, `Borrowed Batches` and `Batch Reader Declines` with
`EXPLAIN (ANALYZE, VERBOSE)`. Rows read counts physical input before
selection. A wrapper may perform its own remote prefetch.

* [vexec_file_fdw](../vexec_file_fdw/README.md) is an independent PGXS
  extension. Text, CSV and binary feed COPY's decoder into native columns.
  Headerless text can use parallel byte ranges.
* [The optional postgres_fdw build](../vexec_postgres_fdw/README.md)
  adds cursor-to-column decoding and type-checked binary fetches to a
  matching PostgreSQL 19 contrib source tree staged in a build directory.
  Its install target replaces the library in that PostgreSQL installation.
  The default project build leaves stock postgres_fdw unchanged.

The [test wrapper](../vexec_test/fdw_test.c) implements both paths.
[test/vexec/fdw.sql](../../test/vexec/fdw.sql) compares results with
vectorization off, including a zero-column count, NULLs, short batches,
text, local filters, joins, full and bounded sorts, window frames, prepared
execution and callback fallback. The [frame sweep](../../test/vexec/fdw_frames.sql)
adds 140 combinations. On a disposable server with vexec preloaded and
vexec_test installed, run the differential benchmark with

```sh
psql -X -v repetitions=5 -f test/vexec/fdw_bench.sql
```

The benchmark checks duplicate-preserving result equality for each mode
before reporting median execution times for nine synthetic queries. The
batch and row counts refer to the first foreign scan in each plan.
