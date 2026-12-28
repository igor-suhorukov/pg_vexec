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

## Hashed window partitions on PostgreSQL 19

The standard PostgreSQL planner can use `Vec Window Hash Agg` without
installing `gp_orca` or building Cloudberry with `-Dorca_single_node`.
Try a running total on the `demo_orders` table above.

```sql
BEGIN;
SET LOCAL vexec.mode = auto;
EXPLAIN (ANALYZE, VERBOSE, VEXEC, COSTS OFF, TIMING OFF)
SELECT order_id, sum(order_id) OVER (
  PARTITION BY amount_cents ORDER BY order_id
) AS running_total
FROM demo_orders;
ROLLBACK;
```

Look for `Vec Window Hash Agg` below `WindowAgg`. It reads the input once,
hashes rows by `amount_cents`, then sorts each partition by `order_id`.
Without a window `ORDER BY`, in-memory partitions need no sort.
PostgreSQL evaluates the functions and frames. Supported functions such
as `row_number()` can also use `StreamingWindow` above the hashed input.
Only a query-level `ORDER BY` guarantees the order of returned rows.

At `UPPERREL_WINDOW`, vexec compares a full sort with hashing on an
unordered local input. The estimate uses the partition count, average
partition size and expected spill I/O. If a later step needs the same
global order, PostgreSQL can keep the full sort and reuse it. Existing
ordered inputs, incremental sorts, unhashable partition keys and windows
sharing a sort across different partition keys keep their original paths.

Both `vexec.enable_window` and `enable_hashagg` must be on. In `auto` mode
the input must also reach `vexec.min_rows` and average at least eight
estimated rows per partition to amortize the hash table allocations.
Use `vexec.mode = explain` to inspect the estimate without changing the
plan. With `EXPLAIN ANALYZE`,
check `Spill Files` and `Spill Depth` when the hash table exceeds its
memory budget. Partitions still too large after three passes use
PostgreSQL's disk-backed sort on the partition and order keys.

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
| Install functions from Git, OCI, Nexus Raw or a Python index | [UDF registry](../vexec_udf_registry/README.md) (experimental, separate build) |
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
opaque bound can require single-row reads. The planner charges for source
calls, scalar evaluation and conversion, including deferred decoding.
PostgreSQL evaluates volatile expressions in row order when the consumer
requests a row. A reader that supports safe read-ahead can still supply
multiple rows at once. The executor replays failed rows in input order.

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

The buffered path shares a sorted partition, peer boundaries and frame
edges across navigation, ranking and aggregate functions. A PostgreSQL
tuplestore spills under `work_mem` pressure. Calls at the same position
can share a cursor even after a spill. Navigation supports row-dependent
offsets and defaults. Value functions recognize `IGNORE NULLS` and
`RESPECT NULLS`. Ranks, `ntile` with a positive constant, `percent_rank`
and `cume_dist` can use the same partition.

`ROWS`, `GROUPS` and `RANGE` support exclusions and eligible integer
constants or external parameters. Offset RANGE calls the order operator
family's built-in in-range function. Eligible immutable aggregate inputs
and filters run in a vector projection. A false or NULL filter masks
the argument. For example, the following query uses a single ordering.

```sql
SELECT k, x, lag(x, k % 3) IGNORE NULLS OVER w AS previous,
       rank() OVER w AS position,
       sum(x * 2) FILTER (WHERE k > 1) OVER w AS total
FROM foreign_sales
WINDOW w AS (PARTITION BY k ORDER BY x ROWS 5 PRECEDING);
```

Aggregate support includes counts, integer minima and maxima, Boolean
aggregates, and sums, averages, variance and standard deviation for
integer, numeric and floating-point inputs. The extended aggregates use
PostgreSQL's transition and final functions. Moving frames without an
inverse transition can revisit all rows in the frame. Check `Frame
Rebuilds`, `Native Window Functions`, `Window Value Cursors`, `Spilled
Partitions` and `Peak Window Space` with `EXPLAIN ANALYZE`.

A top-level `row_number()` with a constant `<` or `<=` run condition can
stop after the first failing row or skip the rest of a partition. A
partitioned query still reads the input to find the next partition.
Where direct window outputs mix supported and unsupported functions,
a PostgreSQL WindowAgg can consume native results and evaluate the
remaining functions. Auto mode accounts for the extra row handoff.
Complex expressions, unsupported run conditions and unsafe projections
can retain PostgreSQL evaluation over vector input.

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

### Optional fetch capabilities

Publish a static `VexecFdwCapabilities` with
`vexec_fdw_publish_capabilities` after registering a reader. Set
`reader` to the address of the registered descriptor and `iterate` to the
wrapper callback. V1, V2 and adapter layouts remain unchanged. Older
readers work without registering capabilities. If the reader declines,
the executor drops its capabilities before calling the row interface.

| Flag | Reader contract |
| --- | --- |
| `VEXEC_FDW_SAFE_READAHEAD` | Reading later rows has no observable side effects. |
| `VEXEC_FDW_DEFERRED_DECODE` | The demand callback can request that uncertain input stay undecoded. |
| `VEXEC_FDW_ORDERED_ERRORS` | Return the successful prefix and report a later error on the next request. |
| `VEXEC_FDW_EXACT_DEMAND` | Honor the physical row budget at the source cursor. |

The optional `set_demand` callback receives the current room, remaining
local demand, ordering requirement and decode mode before each fetch.
Local filters can require more fetches. The executor permits one-row
probes after the bound for ties. Readers that can raise during conversion
need ordered error handling to batch error-sensitive local expressions.
Sources with observable read side effects keep ordered single-row reads
for volatile expressions. Check `Initial Foreign Demand`, `Foreign Fetch
Calls`, `Ordered Multirow Batches` and `Deferred Decode` in the plan.

The file readers can decode a prefix of complete LF-terminated COPY text
records already present in the input buffer. The fast path handles plain
integer, Boolean and text fields. A conversion error or a complex record
ends the batch. PostgreSQL decodes that record on the next request and
reports any error with the original COPY context. Ordered CSV, binary
and unsupported type conversions can produce single-row batches.

### Reader implementations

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
before reporting median execution times for 15 synthetic queries. It
includes mixed windows, filtered frames, partitioned top-N and ordered
projections. Batch and row counts refer to the first foreign scan.
