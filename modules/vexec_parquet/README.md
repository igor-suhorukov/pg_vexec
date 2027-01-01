# vexec_parquet

A PostgreSQL 19 table access method, `vexec_parquet`, of Parquet files read
and written by [Apache Arrow C++](https://arrow.apache.org/docs/cpp/) alone
(26.0, its Parquet and S3 libraries), on the local filesystem or S3, with
[vexec](../../README.md)'s batch source and batch sink.  It serves vexec the
same internal contracts as ch_table_engines' `parquet` access method does
(`include/vexec_source.h` at minor 31, `include/vexec_sink.h` at minor 0),
without ClickHouse: no engine library, no ClickHouse code, no ClickHouse
setting.

Table options select how files are managed.

- **A table of its own files** (no `location`), read and written: INSERT,
  COPY, UPDATE, DELETE, MERGE, ON CONFLICT, TRUNCATE, indexes, constraints,
  foreign keys, triggers, savepoints, prepared transactions, SERIALIZABLE,
  as heap's.  Its rows are written as Parquet files under a storage root of
  the local filesystem or S3.
- **A table that reads files** (`location`): a file, a directory (every
  `*.parquet` under it), or a glob, local or S3, written by any writer:
  read-only, its columns matched to the files' by name.
- An [Iceberg table](#iceberg-snapshots) uses field IDs. It can follow
  a REST or Hadoop catalog, pin a version, or use PostgreSQL as its catalog.

## Quick start

Follow the [Docker quick start](../../README.md#quick-start-with-docker)
with the `v0.7.0-parquet` tag or [install just the storage module](#standalone-on-vanilla-postgresql-19)
on an existing server. For optional vectorized execution, preload `vexec`
before `vexec_parquet` in `postgresql.conf` and restart PostgreSQL. Keep
any other libraries already listed.

```ini
shared_preload_libraries = 'vexec,vexec_parquet'
```

The library uses hooks to parse table options and write buffered rows
at the end of each statement. Enable the extension once per database.
This example stores two temperature readings and returns an average of
21 °C.

```sql
CREATE EXTENSION IF NOT EXISTS vexec_parquet;
CREATE TABLE readings (station text, temperature_c integer) USING vexec_parquet;
INSERT INTO readings VALUES ('North', 18), ('South', 24);
SELECT avg(temperature_c) FROM readings;
```

To query files written by another system, define a read-only table with
a `location`. Inspect the columns first and adjust the example schema to
match your files. For S3, configure [credentials and access](#options-and-settings)
on the server.

```sql
SELECT vexec_parquet.column_list('s3://bucket/events/');
CREATE TABLE events_lake (id int8, at timestamptz, kind text)
    USING vexec_parquet WITH (location = 's3://bucket/events/*.parquet');
SELECT kind, count(*) FROM events_lake GROUP BY kind;
```

For local files, the [pgvexec CLI](../../cli/pgvexec/README.md) can infer
the schema and start a temporary server. See the [ClickBench](../../doc/benchmarks/README.md#clickbench-on-parquet)
and [NYC Taxi](../../doc/benchmarks/README.md#nyc-taxi) measurements for
examples of querying Parquet directly. The [trace analysis example](../../doc/benchmarks/2026-12-30-parquet-traces/README.md)
shows how to query trace files by span ID, time window and plan node
with a table that declares only the fields you need.

## COPY with Parquet or Iceberg

Build and install [the storage module](#standalone-on-vanilla-postgresql-19)
from this checkout, preload `vexec_parquet`, restart PostgreSQL and run
`CREATE EXTENSION IF NOT EXISTS vexec_parquet` in the database.
Only then does the module handle explicit
`FORMAT parquet` and `FORMAT iceberg` options on PostgreSQL 19's `COPY`.
The vectorizer is optional. Other formats go through PostgreSQL as usual.
File extensions never select a format.

For example, export the readings from the quick start and load a subset
into an ordinary PostgreSQL table. Use an existing writable directory
on the database server.

```sql
COPY readings TO '/data/readings.parquet'
  WITH (FORMAT parquet, compression 'zstd:3', dictionary on);
CREATE TABLE warm_readings (LIKE readings);
COPY warm_readings FROM '/data/readings.parquet'
  WITH (FORMAT parquet) WHERE temperature_c >= 20;
```

Both formats accept absolute paths, `file:///...` and `s3://bucket/key`.
S3 uses the module's [S3 settings](#options-and-settings). Server-side
imports require `pg_read_server_files`. Exports require
`pg_write_server_files`, plus `pg_read_server_files` for Iceberg.
Table and column permissions still apply. Row security filters exports
and prevents `COPY FROM` when active on the destination.

```sql
COPY (SELECT station, temperature_c FROM readings ORDER BY station)
  TO 's3://my-bucket/exports/readings.parquet'
  WITH (FORMAT parquet, compression snappy, row_group_size '32MB');
COPY readings (station, temperature_c)
  FROM 's3://my-bucket/exports/readings.parquet' WITH (FORMAT parquet);
```

Parquet input accepts a file, directory or glob. Input columns match by
name using the external table reader. Use a column list to select fields.
PostgreSQL applies defaults to omitted columns, computes generated
columns, runs triggers, checks constraints and routes partitions.
Export queries need unique column names. For types without a native
mapping in the chosen format, including unconstrained `numeric`, the writer uses the
PostgreSQL text representation. Cast to `numeric(p,s)` for a Parquet
decimal with up to 38 digits.

### Distributed COPY consumers

The utility hook delegates a COPY with a `distributed` option in either
option order. An extension that coordinates worker execution can also use
the [v1 split API](../../include/vexec_copy.h). Install the vexec development
headers, rebuild the consumer and preload `vexec_parquet` on every reader.
The consumer discovers the provider through `VEXEC_COPY_API` and checks
its version before planning.

Call `plan` once per immutable Parquet file or Iceberg metadata location.
It emits file numbers and contiguous row-group intervals weighted by the
projected compressed column sizes. Preserve the emitted snapshot, field
selection, metadata version and original snapshot selector for each
`scan` call. A branch uses the current schema and a snapshot ID uses the
historical schema. The scan verifies the snapshot, opens the assigned data
file and applies its delete files using absolute row offsets. Copy or consume
the typed slots before returning from the batch callback.

The caller supplies a range reader for every input, including manifests and
delete files. Pin the metadata dependencies before `begin_file`, add the
applicable data and delete objects until the next file boundary, and bind
those versions to the emitted work. Executors must reject unplanned inputs.
Range callbacks return a negative result on failure so the Arrow stack can
unwind before PostgreSQL reports an error. The provider releases scan
resources and resets its storage binding at the end of each call.

### Parquet on the client

`COPY ... TO STDOUT` and `COPY ... FROM STDIN` transfer a single raw Parquet
file through the binary COPY protocol. No server file privileges are
needed. Use `\copy` in psql to read or write a path on the client.

```psql
\copy readings TO 'readings.parquet' WITH (FORMAT parquet, compression gzip, compression_level 5)
\copy warm_readings FROM 'readings.parquet' WITH (FORMAT parquet)
```

STDOUT sends bytes as the writer flushes batches. For STDIN the backend
spools the input to a PostgreSQL temporary file to read the footer and
seek to row groups. Allow enough temporary disk space and check
`temp_file_limit`. Server-side `PROGRAM` is unsupported for both formats.

### Iceberg locations

Use a fresh directory or S3 prefix for each export. Reserve it for one
writer. The module creates an Iceberg v2 table with Parquet data files,
Avro manifests and `metadata/v1.metadata.json`. A nonempty metadata
directory is an error. Iceberg needs a location for these files, so
STDIN and STDOUT are available only with Parquet.

```sql
COPY readings TO 's3://my-bucket/iceberg/readings'
  WITH (FORMAT iceberg, partition_by 'bucket(4, station)', compression 'zstd:4');
COPY warm_readings FROM 's3://my-bucket/iceberg/readings'
  WITH (FORMAT iceberg, iceberg_ref 'main');
```

For input, specify a Hadoop table root with numbered metadata or a
committed metadata JSON path. Select the current snapshot by default,
or specify either `snapshot_id` or `iceberg_ref` (a branch or tag).
Iceberg creation requires a UTF8 database. See the module's
[Iceberg type and partition rules](#iceberg-snapshots).
For appends or updates to an existing catalog table, use a writable
Iceberg table registration. COPY exports do not update a REST catalog.

### COPY TO options

These writer settings apply to Parquet files in both formats. Size
values accept bytes or quoted PostgreSQL sizes such as `'1MB'`.

| Option | Meaning |
|---|---|
| `compression` | `none`, `snappy`, `lz4`, `gzip`, `zstd` or `brotli`. Defaults to `'zstd:1'`. |
| `compression_level` | Supply separately or in `compression`, e.g. `'gzip:5'`. Gzip accepts 1–9, Brotli 0–11 and Zstandard −131072–22. |
| `row_group_rows` | Maximum rows per group, default `vexec_parquet.row_group_rows`. |
| `row_group_size` | Approximate uncompressed bytes per group. Mutually exclusive with `row_group_rows`. |
| `page_size` | Target encoded data page size, default 1 MB. |
| `dictionary` | Default `off` uses delta encoding for integer and temporal columns. Use `on` to enable dictionaries. |
| `bloom_filter` | Comma-separated output column names, e.g. `'id,account_id'`. Repeatable. Excludes boolean and nested fields. |
| `target_file_size` | Approximate uncompressed bytes per file. For Parquet, give an empty directory or S3 prefix to receive `part-*.parquet`. |
| `partition_by` | Iceberg partition spec, e.g. `'month(day), bucket(8, id)'`. |

When adapting a [pg_dump_parquet](../pg_dump_parquet/README.md) command,
you can also use `compress`, `parquet_row_group_size`, `parquet_page_size`,
`parquet_dictionary` and `parquet_bloom_filter` as COPY option names.

Buffer limits, partition boundaries and variable-width values affect
the actual sizes. A single Parquet export replaces the destination
when the writer finishes and survives a subsequent SQL rollback.
For split files and Iceberg, the module schedules new files for deletion
on rollback. External readers can see exported files before SQL commit.

## Standalone on vanilla PostgreSQL 19

`vexec_parquet` can read and write Parquet and Iceberg tables on unmodified
PostgreSQL 19 without building or installing the `vexec` vectorizer.
PostgreSQL uses its standard planner and row executor. Iceberg support is
built into the same table access method. Both formats work on local storage
and S3.

Build from the repository root with PostgreSQL 19 server headers, PGXS,
Apache Arrow C++ with Parquet and S3 support, and the libraries listed in
[Building and testing](#building-and-testing). The build uses the shared
headers in [`include/`](../../include/). Set `PG_CONFIG` to the path for
your server.

```sh
export PG_CONFIG=/usr/local/pgsql/bin/pg_config
make EXTENSIONS=vexec_parquet
make EXTENSIONS=vexec_parquet install
```

Add `vexec_parquet` to `shared_preload_libraries` in `postgresql.conf`,
preserve any existing entries and restart PostgreSQL. This is the only
library required from this project.

```ini
shared_preload_libraries = 'vexec_parquet'
```

Run this example as a superuser in a UTF8 database. Replace the example
path with an empty directory writable by the PostgreSQL server.
PostgreSQL acts as the Iceberg catalog and stores the path to the current
metadata file in the table's `iceberg_metadata` option.

```sql
CREATE EXTENSION IF NOT EXISTS vexec_parquet;
CREATE TABLE sales (id bigint, amount integer) USING vexec_parquet;
INSERT INTO sales VALUES (1, 10), (2, 20);

CREATE TABLE sales_iceberg (id bigint, amount integer) USING vexec_parquet
    WITH (iceberg_create = '/data/iceberg/sales');
INSERT INTO sales_iceberg SELECT * FROM sales;
SELECT sum(amount) FROM sales_iceberg;
```

The query returns `30`. See [Iceberg snapshots](#iceberg-snapshots) for
writer privileges and how to connect to an existing REST catalog.
For [registered Iceberg materialized views](../vexec_matview/Iceberg.md),
build `vexec_parquet` and `vexec_matview` from the same checkout, install
both extensions and preload them in that order. The vectorizer remains
optional.

## Dictionary-encoded doubles

On a local scan of multiple columns, the streaming reader can decode one
small Parquet `DOUBLE` dictionary directly. The row group must contain at
least 65,536 rows. The reader validates the codes and fills a flat Arrow
array in row order. PostgreSQL still computes `round`, `avg` and other
expressions on the original values. Mixed encodings, nested fields and
remote reads use Arrow's regular record batch reader. Use
`SET vexec_parquet.enable_double_dict = off` to compare the two paths.

## Fixed binary length sums

For an external Parquet column declared as `bytea`, a plain aggregate can
use the file's fixed binary width and the row group's non-null count.

```sql
EXPLAIN (ANALYZE, VERBOSE, TIMING OFF)
SELECT sum(length(id)), sum(octet_length(parent_id)) FROM events;
```

Look for `Rows From Statistics` on the scan. A group with only NULLs
contributes no value to the sum. Variable-width binary columns, missing
null counts, and groups with visible deletions use the normal reader.
A filter on the scan or the aggregate also requires reading rows.
Set `vexec.aggregate_statistics = off` to compare the two paths.

## Time filters on Parquet row groups

For a plain `count(*)`, use direct comparisons with constants of the column's
type. The reader can use a group's exact minimum, maximum and NULL count
to prove that every visible row qualifies. This works for `timestamp` and
`timestamptz` and for conjunctions with supported integer comparisons.
Groups that overlap a boundary still go through the normal scan. A
parameter in a generic plan, a residual expression, or an
incomplete set of statistics prevents a count from that evidence alone.

A stepped vector scan can also avoid reading the leading timestamp column
of an external file when only filters use it. It supplies the group's
minimum as a constant only after proving every comparison on that column
true for the entire group. Projecting the timestamp, using it in an
aggregate or ordering by it requires the original values.

In `EXPLAIN (ANALYZE, VERBOSE)`, look for `Units From Statistics` and
`Rows From Statistics` for counts, and `Filter Batches From Statistics`
for batches that skipped timestamp decoding. For a comparison, disable
`vexec.enable_count_under_quals` for counts or
`vexec_parquet.enable_pruning` for both optimizations and row-group pruning.
See [time-window measurements](../../doc/benchmarks/2026-12-30-parquet-traces/windows.md)
for sample queries and the effect of window width.

## Calendar years across local files

For an unfiltered vector scan whose only use of a timestamp column is
`date_part('year', column)`, the reader can skip the timestamp chunk
when trusted bounds prove a single calendar year with no NULLs. On a full
read of other chunks, it can remember one year and up to 256 exceptions
in the shared footer cache. Subsequent queries on the same local files
can reuse this information across connections and parallel workers.
Each query still processes the rows and computes its own aggregates.

This applies to immutable external files, including globs, with microsecond
timestamps without time zone. A nullable chunk containing NULLs, infinities
or too many exceptions keeps the ordinary path. Replace files between
queries only. Reuse checks the file version, database, user, table, physical
column and row group. `SET vexec_parquet.enable_year_cache = off` disables
learning and reuse while retaining the optimization based on footer bounds.
`EXPLAIN (ANALYZE, VERBOSE)` reports groups from statistics, built or reused
groups, exceptions and compressed bytes skipped for the reporting process.

## Repeated reports on one local file

Version 1.5 adds optional session-local projections. After installing the
updated libraries and restarting PostgreSQL, use
`ALTER EXTENSION vexec_parquet UPDATE` on an existing installation.
For example, given an immutable local file with a text column named
`category`, prepare the projection once and repeat the report on the
same connection.

```sql
SET vexec.mode = auto;
CREATE TABLE activity (category text COLLATE "C") USING vexec_parquet
  WITH (location = '/data/activity.parquet');
SELECT vexec_parquet.prepare_codes('activity', 'category');
EXPLAIN (ANALYZE, TIMING OFF)
SELECT category, count(*) AS n FROM activity
GROUP BY category ORDER BY n DESC LIMIT 10;
SELECT vexec_parquet.clear_projection();
```

Look for `Projection Active` and `Keys Fetched`. The original plan remains
available for fallback. Prepare before planning a statement. Replacing or
clearing the projection disables its use in existing prepared plans.
End the session or clear the projection when it is no longer needed.

| Preparation function | Eligible reports |
|---|---|
| `prepare_codes(table, column)` | Exact count of distinct text values, or top groups by count with LIMIT 1–64 |
| `prepare_like(table, column, pattern)` | COUNT(*) with that exact LIKE predicate |
| `prepare_lengths(table, column)` | Unfiltered SUM or AVG of length(column) |
| `verify_unique(table, column)` | Grouping by a verified integer or bigint key with COUNT(*) DESC and LIMIT 1–64 |

Preparation requires table SELECT and explicit function EXECUTE privileges.
It reads the full column and replaces the session's previous projection.
Text columns require C collation. Use a single immutable local file, without
row security, partitions or Hive discovery. Keep the file unchanged during
queries. A changed file identity disables reuse. The projection is a
session cache and survives transaction rollback. Budget at least four
bytes per row in `work_mem` and allow space in `maintenance_work_mem` for
the temporary dictionary or unique key sort. See the
[paired experiments](../../doc/benchmarks/2026-12-22-local/README.md)
for preparation costs, memory use and query restrictions.

## lakeFS versions of Parquet exports

Use the gateway credentials in the normal S3 settings. Configure the
lakeFS HTTP API separately, with either `vexec_parquet.lakefs_token`
or the pair `vexec_parquet.lakefs_access_key` and
`vexec_parquet.lakefs_secret_key` supplied securely on the server.
The API requires HTTPS except on 127.0.0.1. The S3 endpoint must be
set explicitly. The bucket is the repository and the path after it
omits the ref.

```sql
SET vexec_parquet.s3_endpoint = 'https://s3.lakefs.example';
SET vexec_parquet.s3_virtual_addressing = off;
SET vexec_parquet.lakefs_api_url = 'https://lakefs.example/api/v1';

CREATE TABLE events_export (id bigint) USING vexec_parquet
  WITH (location = 's3://analytics/exports/events/*.parquet',
        lakefs_ref = 'branch:main');
SELECT count(*) FROM events_export;
ALTER TABLE events_export SET (lakefs_ref = 'tag:release');
```

A branch or tag resolves to its committed head once per repository and
ref per transaction, shared by all tables. Workers use the leader's file
paths. A new transaction observes a moved branch. Uncommitted changes
are excluded. With `commit:<64 lowercase hex digits>` only the gateway
is needed. Keep the referenced objects available until readers finish.

Setting or changing the ref requires `pg_read_server_files`. Use
`ALTER TABLE ... SET` to change it. Parquet exports exclude Hive
partition inference and Iceberg metadata. For
Iceberg tables, use the catalog and `iceberg_ref` so manifests and deletes
determine the live rows.

### Append to a lakeFS branch

Enable `lakefs_writable` on a branch with a directory ending in
`/*.parquet`. Writers need both `pg_read_server_files` and
`pg_write_server_files`. The lakeFS identity needs permission to create,
commit, merge and delete temporary branches and upload objects.

```sql
ALTER TABLE events_export SET (lakefs_ref = 'branch:main', lakefs_writable = true);
BEGIN;
INSERT INTO events_export VALUES (42);
SELECT count(*) FROM events_export;
COMMIT;
```

INSERT and COPY stage new files in the PostgreSQL temporary directory.
Reads of the same export include staged files. Rollback to a savepoint
discards files written after that savepoint. At pre-commit the extension
checks the branch head, uploads to a temporary `vpq-...` branch, commits
the files, merges into the destination and removes the temporary branch.
A changed head at the check raises `40001`. Concurrent changes after
that check use lakeFS merge semantics. A crash can leave a staging branch.

One transaction can append to multiple exports on the same repository
and branch. Keep repository operations and local database writes separate.
The same pre-commit limits apply as for deferred repository operations.
Tags and commit IDs are read-only. UPDATE and DELETE require an Iceberg
table or a table of its own files.

### lakeFS repository operations

After installing the new library and restarting PostgreSQL, run
`ALTER EXTENSION vexec_parquet UPDATE` in existing databases to install
the 1.3 SQL functions. Each function uses the configured lakeFS API
identity. EXECUTE is revoked from PUBLIC. Grant only individual functions
to roles trusted for **every repository that identity can access**.

```sql
SELECT vexec_parquet.lakefs_resolve('analytics', 'branch:main');
SELECT vexec_parquet.lakefs_create_branch('analytics', 'review', 'main');
-- Stage the files on review through the lakeFS gateway before committing.
SELECT vexec_parquet.lakefs_commit('analytics', 'review', 'Publish reviewed exports');
SELECT vexec_parquet.lakefs_create_tag('analytics', 'release', 'review');
SELECT vexec_parquet.lakefs_diff('analytics', 'main', 'review');
SELECT vexec_parquet.lakefs_merge('analytics', 'review', 'main');
```

Resolution uses the same transaction pin as table reads. Diff returns
one JSONB page of the lakeFS two-dot comparison. When `pagination.has_more`
is true, pass `pagination.next_offset` as the fourth argument. Use commit
IDs for stable comparisons. Branch creation, tag creation, commit and
merge return the resulting commit ID. `lakefs_revert(repo, branch, ref,
parent_number)` creates a revert on the branch and returns void. The
parent number defaults to 1.

Inside `BEGIN`, one mutation can be deferred to pre-commit. It returns
SQL NULL because the remote commit ID does not exist yet. A rollback,
including rollback to an earlier savepoint, discards the request. A
standalone call executes immediately and returns its normal result. The
remote API has no prepare phase. A deferred operation cannot share a
transaction with a PostgreSQL XID, an Iceberg write or PREPARE TRANSACTION.
Once lakeFS accepts the request a later local failure cannot undo it.
The client never retries or forces a merge. If SQLSTATE `40003` reports
an unknown outcome, inspect the repository before retrying.

## Iceberg snapshots

For automatic refresh from an Iceberg REST catalog, configure the URL
including its API version and optional prefix. Set these superuser settings
consistently for all readers. Configure `vexec_parquet.iceberg_catalog_token`
securely on the server if the catalog needs a bearer token.

```sql
SET vexec_parquet.iceberg_catalog_url = 'https://catalog.example/v1/warehouse';
SET vexec_parquet.iceberg_warehouse = 's3://warehouse';
CREATE TABLE sales (id bigint) USING vexec_parquet
  WITH (iceberg_table = 'org.sales.events');
```

The first access in a transaction calls the REST LoadTable endpoint. All
scans of that identifier in the transaction use its returned metadata
location. Subsequent transactions see catalog changes, including prepared
queries. Catalog errors fail the query. Names are dot-separated ASCII
letters, digits, hyphens and underscores. Only HTTPS and loopback HTTP on
127.0.0.1 are allowed. Metadata must be within the configured warehouse.
By default the server uses its own storage credentials. To require
temporary S3 credentials from LoadTable, set `vexec_parquet.iceberg_vending = on`
(`VPQ_ICEBERG_TEST_VENDING=on` in the live test). Configure the trusted S3
endpoint and region on the server. The client ignores endpoint overrides in
the response and uses only a matching `storage-credentials` prefix covering
the whole table or the legacy `config` session. The leader shares the session
with parallel workers. Missing or expired credentials fail the operation.
Start a new transaction to obtain a fresh session.

**Catalog read restrictions**

The REST reader binds `read-restrictions` to the snapshot schema by top-level
field ID. Row filters read original values (including unprojected fields)
and exclude positions through the same visibility checks as Iceberg deletes.
Parallel workers use the leader's restrictions. Column projections supply
constants before user predicates and aggregates see a column.

- Predicates support booleans, `and`, `or`, `not`, `is-null`, `not-null` and
  `eq`, `not-eq`, `lt`, `lt-eq`, `gt`, `gt-eq` on int, long, boolean and
  string fields. Use `child` or `left`/`right` with an ID reference and literal.
- `replace-with-null` requires an optional field and a nullable SQL column.
  `mask-to-fixed-value` supplies zero, false or the text `XXXXXXXX` for
  integer, boolean or string fields. Unsupported expressions, duplicate
  masks, initial defaults and policies over 16 KiB fail the read.
- Use read-only bindings. File statistics are unavailable on restricted
  tables. Avoid shared statistics collected under different credentials,
  including statistics predating a switch to per-login authentication.
  Physical TIDs, planner estimates and timing can reveal table size.
  Restrict raw storage access independently.

**Correlate catalog requests with SQL**

Enable `vexec_parquet.iceberg_audit` and `compute_query_id` on the server.
Discovery, table loads and publication send an X-Request-ID UUID. Look for
`vexec_parquet catalog` in the PostgreSQL log. Resolution records include
the session and effective role OIDs, query ID, table and selected snapshot.
A transaction can reuse a LoadTable request ID across statements. These
events include planning and are not evidence of returned rows. A snapshot
of -1 is absent, HTTP 0 means no response, query ID 0 means unavailable.
A failed publication may have an unknown remote outcome.

**Export logical dataset lineage**

Configure `compute_query_id = on` and set
`vexec_parquet.lineage_namespace = 'postgres://analytics.example.org:5432'`
to emit [OpenLineage events](https://openlineage.io/docs/spec/examples/)
for queries reaching ExecutorFinish. The empty default disables export.
Use the PostgreSQL log collector to forward the JSON after
`vexec_parquet lineage `. No outbound connection is made. Use a distinct
namespace for each installation and catalog configuration. The setting
applies to all executed SQL plans with relation permissions in that backend.

Each COMPLETE event has a fresh run UUID and a job named `query.<query_id>`.
Inputs and outputs are logical relations from the executed plan's SELECT
and DML permissions, including views and possibly pruned relations. REST
tables use catalog identifiers. Loaded Iceberg input versions use the
[version facet](https://openlineage.io/docs/spec/facets/dataset-facets/version_facet/).
Use the audit log and backend PID for request correlation. The event
records statement execution before commit. A later rollback can discard
writes. Utility commands, column mappings and row-level provenance are
outside this export. Protect the log as sensitive metadata.

**Authenticate as the PostgreSQL login**

Set `vexec_parquet.iceberg_token_directory` to a trusted absolute directory
instead of configuring a shared bearer or OAuth client. Have the credential
provider atomically install a private file owned by the PostgreSQL OS user
(mode 0600), named by the session user's numeric role OID. Its contents are
a single bearer token with an optional trailing newline. Remove stale files
when dropping roles. Protect the directory and its parents from other writers.
Use separate database logins for separate people, including in connection pools.
The trusted provider is responsible for matching the token subject to the login.

The first catalog access pins the token for the transaction. SET ROLE and
definer functions keep the login's identity. Missing credentials cause an
error, with no shared fallback. Refresh files between transactions. For S3
also enable vending and remove ambient storage credentials.

**Use OAuth client credentials**

For OAuth 2.0, reset `iceberg_catalog_token` and configure
`vexec_parquet.iceberg_client_id` and `vexec_parquet.iceberg_client_secret`
securely on the server. Supply the token endpoint explicitly, for example
with Polaris.

```sql
SET vexec_parquet.iceberg_oauth_url = 'https://polaris.example/api/catalog/v1/oauth/tokens';
SET vexec_parquet.iceberg_scope = 'PRINCIPAL_ROLE:ALL';
```

The client uses the client credentials grant with form-encoded credentials.
It caches bearer tokens within a transaction, refreshing before expiry on
the next request. It uses a token without an expiry once. It never replays
a commit to refresh authentication. The live test accepts
`VPQ_ICEBERG_TEST_OAUTH_URL`, `VPQ_ICEBERG_TEST_CLIENT_ID`,
`VPQ_ICEBERG_TEST_CLIENT_SECRET` and `VPQ_ICEBERG_TEST_SCOPE`.

**Import a table schema**

With the 1.4 library installed and preloaded, update older installations
with `ALTER EXTENSION vexec_parquet UPDATE`. Configure REST as above.

```sql
SELECT vexec_parquet.iceberg_column_list('sales.daily');
SELECT vexec_parquet.import_iceberg('sales.daily', 'public', 'daily');
SELECT * FROM public.daily LIMIT 10;
```

The import creates a read-only local binding in the named schema. It
reads the current Iceberg schema, including required fields, through the
transaction's authenticated catalog pin. Both functions require EXECUTE
and `pg_read_server_files`. The caller needs CREATE on the destination
schema. No existing relation is replaced. Column names stay fixed until
the binding is recreated. Supported fields include primitive numbers,
decimal up to 38 digits, strings, binary, UUID, boolean, dates, times,
timestamps and lists of integers. Unsupported types fail the import.

**Discover a Lakekeeper warehouse**

Supply the API root through `/v1` and set the logical warehouse separately.
The allowed storage root remains a server setting.

```sql
SET vexec_parquet.iceberg_catalog_url = 'https://lakekeeper.example/catalog/v1';
SET vexec_parquet.iceberg_catalog_name = 'analytics';
SET vexec_parquet.iceberg_warehouse = 's3://analytics-bucket/warehouse';
CREATE TABLE daily (id bigint) USING vexec_parquet
  WITH (iceberg_table = 'sales.daily');
```

The client URL-encodes the name (including any project ID and slash),
requests `/v1/config?warehouse=...` and uses the returned prefix for
LoadTable and commits. Discovery runs once per catalog identity per
transaction. An advertised endpoint list restricts reads and commits.
The configured origin and storage root stay fixed. To use a manually
configured prefix again, reset `iceberg_catalog_name` and include the
prefix in `iceberg_catalog_url`.

**Read a Lakekeeper generic Parquet table**

Configure warehouse discovery as above, with an S3 root and the trusted
endpoint and region. A registered directory of Parquet files can be read
using the same PostgreSQL login credentials as Iceberg.

```sql
SET vexec_parquet.iceberg_vending = on;
CREATE TABLE daily_export (k bigint) USING vexec_parquet
  WITH (lakekeeper_table = 'sales.daily');
SELECT sum(k) FROM daily_export;
```

This read-only binding uses the separate `/lakekeeper/v1` Generic Table API
and requires format `parquet` and a temporary S3 grant. It recursively
lists Parquet files under the registered directory. It has no snapshot
or delete-file semantics. Use `iceberg_table` for Iceberg and the
[private CLI process](../../cli/pgvexec/README.md#lakekeeper-lance-tables)
for a registered Lance dataset.

**Connect to Apache Polaris**

Use the catalog name as the logical warehouse. If the server requires a
realm, set it alongside the bearer token. The client sends `Polaris-Realm`
on discovery, table loads and all commits. The realm is pinned with the
catalog identity. The live test accepts `VPQ_ICEBERG_TEST_REALM`.

```sql
SET vexec_parquet.iceberg_catalog_url = 'https://polaris.example/api/catalog/v1';
SET vexec_parquet.iceberg_catalog_name = 'sales';
SET vexec_parquet.iceberg_catalog_realm = 'POLARIS';
SET vexec_parquet.iceberg_warehouse = 's3://analytics-bucket/sales';
```

Polaris supplies the encoded prefix in `overrides`. The client preserves
its encoding and accepts a single path segment. Use a managed catalog
for multi-table writes. Federated catalogs may refuse atomic commits.

**Connect to the Apache Gravitino Iceberg REST service**

Use the Iceberg service URL. For its default catalog, request discovery
without a warehouse parameter. For a named catalog, set
`iceberg_catalog_name` to the catalog name, for example `reports`.

```sql
SET vexec_parquet.iceberg_catalog_url = 'https://gravitino.example/iceberg/v1';
RESET vexec_parquet.iceberg_catalog_name;
RESET vexec_parquet.iceberg_catalog_realm;
SET vexec_parquet.iceberg_discovery = on;
SET vexec_parquet.iceberg_warehouse = 's3://analytics-bucket/reports';
```

The live test accepts `VPQ_ICEBERG_TEST_DISCOVERY=on`. When the service
advertises only single-table commits, writing a second table raises an
error before publication. Unsupported `read-restrictions` cause a load error. To return to manual routing, reset both discovery
and the catalog name.

For a Hadoop table with numbered metadata, use the table root.

```sql
CREATE TABLE events (id bigint) USING vexec_parquet
  WITH (iceberg_location = 's3://warehouse/events');
```

The reader checks `metadata/version-hint.text` on first use in each
transaction, starting at version 1 if missing. It follows consecutive
`vN.metadata.json` files beyond a stale hint, including
`vN.gz.metadata.json` and legacy `vN.metadata.json.gz`. It keeps that version until
transaction end and reuses the parsed manifests while the version stays
unchanged. Use this only for tables published with Hadoop's numbered-file
protocol. Listing UUID-named metadata can expose uncommitted snapshots.

For an explicit version use the **committed metadata JSON path** from the catalog of the Iceberg
table. Pointing `location` at the data directory would also scan old,
uncommitted and orphan files. The same SQL works with an absolute local
path, a `file:///` URI or an `s3://` URI and the existing S3 settings.

```sql
CREATE TABLE lake_events (id bigint, event_day date, kind text)
  USING vexec_parquet
  WITH (iceberg_metadata = 's3://warehouse/events/metadata/v42.metadata.json');

SELECT count(*), sum(id) FROM lake_events
WHERE event_day >= DATE '2026-12-01';

-- Pin a snapshot present in that metadata file, then return to its current snapshot.
ALTER TABLE lake_events SET (iceberg_snapshot_id = '1852021276567276625');
ALTER TABLE lake_events RESET (iceberg_snapshot_id);

-- Select a named Iceberg branch or tag recorded in this metadata.
ALTER TABLE lake_events SET (iceberg_ref = 'release');
ALTER TABLE lake_events RESET (iceberg_ref);

-- Advance to a newly committed metadata file.
ALTER TABLE lake_events SET
  (iceberg_metadata = 's3://warehouse/events/metadata/v43.metadata.json');
```

Named refs are read-only and mutually exclusive with `iceberg_snapshot_id`.
A branch uses the current schema. A tag uses the snapshot schema when
available. A missing ref raises an error. REST and Hadoop tables resolve
the ref against the metadata pinned for each transaction.

Use the snapshot ID from your own metadata. Setting either option requires
`pg_read_server_files` privileges. Changing table options requires
ownership. Declare the desired columns by exact
Iceberg name, quoting mixed-case names. The current view follows the
table schema. An explicitly selected snapshot uses its recorded schema
when available. The reader binds these names to top-level field IDs and
uses the IDs in each Parquet footer for both reads and statistics. This
handles reordered and renamed columns and a nullable column absent in an
older file. File types are checked when their columns are read.

The backend reads the [Iceberg metadata](https://iceberg.apache.org/spec/)
and [Avro containers](https://avro.apache.org/docs/1.12.0/specification/)
once per cached relation descriptor. It reads independent manifests in
bounded batches using `vexec_parquet.footer_threads`. Only live entries
contribute rows. The leader sends file identities, counts, field IDs and
bounds to parallel workers. File order and TIDs stay stable across filters.
Use immutable paths and keep the snapshot and all its files available
until readers finish. For pinned metadata, changing versions requires an explicit
`ALTER TABLE` here.

Planning uses manifest file sizes and row counts. With vexec enabled, an
unfiltered `count(*)` can use record counts alone. For constant predicates,
the reader first checks available integer, bigint and date bounds. Only
surviving files need Parquet footers. Missing or incompatible bounds keep
the file. Row-group pruning, Bloom filters, projection, late reads and
predicate rechecks then follow the existing scan path. Plain PostgreSQL
scans read every live file. `vexec_parquet.files('lake_events')` also opens
footers to report actual row group counts.

To measure file pruning in a fresh backend, use a selective range on a
column with Iceberg bounds. Use a single process so its counters include
the entire scan.

```sql
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
SELECT * FROM vexec_parquet.read_stats(true);
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF) SELECT count(*) FROM lake_events;
SELECT footers_read, facts_opened FROM vexec_parquet.read_stats(true);
SELECT sum(id) FROM lake_events WHERE id BETWEEN 0 AND 10;
SELECT footers_read, facts_opened FROM vexec_parquet.read_stats(true);
```

To reproduce a local test in the Parquet development image, run
`/opt/arrow/bin/python -I test/data/make_iceberg.py /tmp/ice-on 128` from
the module directory. Repeat with `/tmp/ice-off` for a separate cold cache.
Declare each table as `(k bigint, d date, label text)` using the metadata
file under `iceberg/metadata/table.metadata.json` in its directory. Run the
queries above using `k` as the key, with `vexec_parquet.enable_pruning` on
for the first table and off for the second.

On PostgreSQL 19.0 with Arrow 26.0.0, both counts returned 524,288 with zero
Parquet footer reads. Both range sums returned 55. Pruning reduced the
number of footers read from 128 to one. These counts measure file selection
on a local dataset with disjoint key ranges. They exclude Iceberg metadata
reads.

The write regression also checks pruning on 160,000 interleaved keys.
With `iceberg_partition_by = 'truncate(10000, k)'` one flush produces
16 files. A range query for keys 29001 through 29010 reads one footer
with pruning enabled and returns ten rows with sum 290055. The test then
moves rows between partitions and checks the remaining keys after deletes.

**Merge-on-read deletes**

Iceberg v2 Parquet position and equality delete files are applied to
vector, PostgreSQL, parallel and TID scans. Position deletes use physical
offsets and apply even at the same data sequence number. Equality deletes
apply only to older data. The reader matches partition spec and tuple,
including the global scope of unpartitioned equality deletes. It reads
key columns by field ID even when omitted from the SQL projection,
matches NULLs, and deduplicates overlapping deletes. Delete indexes and
matching positions are built lazily and cached in each backend for the
snapshot. Allow memory for the delete keys and matching positions.
Counts with deletes include the work of resolving the affected rows.

**Publishing a snapshot through PostgreSQL**

With vexec_matview 1.7, the writer also supports
[Iceberg materialized views](../vexec_matview/Iceberg.md) on local storage
and S3. Registration and refresh publish immutable generations. The same
module can publish a copy to an existing writable REST catalog table.

To create a v2 table, reserve a fresh local directory or S3 prefix for
one PostgreSQL table. Omit `iceberg_partition_by` for an unpartitioned
table. For partitioned tables, list column names or transforms in the
same style as pg_lake. Use simple identifiers with the stored spelling.

```sql
CREATE TABLE events (id bigint NOT NULL, event_day date, label text)
  USING vexec_parquet WITH (iceberg_create = 's3://warehouse/events',
                            iceberg_partition_by = 'month(event_day), bucket(8, id)');
```

PostgreSQL assigns field IDs in declaration order and stores the new
metadata location and write flag in the table options. Creation rejects
an occupied metadata directory. Rollback removes the new metadata file.
DROP TABLE leaves the Iceberg files in place.

To take over an existing Iceberg table as its sole catalog,
register the current metadata file with writes enabled. Declare each
required field with its corresponding PostgreSQL type. INSERT and COPY
write nulls for omitted optional fields. UPDATE needs every field so
the replacement row preserves all values. This example assumes a
table with exactly two fields of types long and date.

```sql
CREATE TABLE daily (id bigint, event_day date) USING vexec_parquet
  WITH (iceberg_metadata = 's3://warehouse/daily/metadata/v1.metadata.json',
        iceberg_writable = true);
INSERT INTO daily VALUES (1, DATE '2026-12-01');
SELECT unnest(reloptions) FROM pg_class WHERE oid = 'daily'::regclass;
```

INSERT and COPY write Parquet data, Avro manifests and versioned JSON.
For v1 tables these operations preserve format version 1 and carry
forward both direct manifest arrays and manifest lists. UPDATE and
DELETE require a v2 table for position deletes. DELETE writes a sorted
position delete file per affected partition. UPDATE publishes both the
position deletes and replacement rows in one snapshot. Memory for deleted
row IDs and paths grows with the number of affected rows. Delete targets
must use the current partition spec.

Each buffer flush groups rows by the current Iceberg partition tuple.
The writer supports identity on common primitive columns, year/month/day
on dates and timestamps, hour on timestamps, bucket on integers, temporal
types, strings, binary and UUID, and truncate on integers, strings and
binary. Compound keys and nulls are supported. High cardinality produces
many small files. Grouping can reorder buffered rows, so use logical keys
instead of retaining `ctid` across statements.

PostgreSQL publishes the new `iceberg_metadata` in the table options.
Savepoints and rollbacks restore the old pointer and clean up staged
files. DROP TABLE leaves Iceberg files intact. Other catalogs and Hadoop
version hints do not advance. Do not use multiple writable registrations
for the same table. Retain historical files as long as readers need them.

Writers require `pg_read_server_files` and `pg_write_server_files` and
take an exclusive table lock for PostgreSQL catalog writes through
transaction end. REST catalog writers use optimistic concurrency. Retry a conflicting
write in a new transaction. Use UTF8 and matching types. Integer columns
can use `smallint`, `integer` or `bigint` for Iceberg int or long. Values
must fit the destination type on both reads and writes. Creation maps
`smallint` to Iceberg int. Alongside primitive types, the writer
supports one-dimensional, one-based `integer[]` and
`bigint[]` lists and UTF8 `hstore` string maps. Child field IDs and
nullability come from the Iceberg schema. Other nested types and writes
to historical snapshots are unsupported.

**Publishing through a REST catalog**

Use `iceberg_table` and `iceberg_writable` together to publish into an
existing v2 REST table. The same schema, permissions and
locking rules apply.

```sql
CREATE TABLE daily_rest (id bigint, event_day date) USING vexec_parquet
  WITH (iceberg_table = 'sales.daily', iceberg_writable = true);
BEGIN;
INSERT INTO daily_rest VALUES (1, DATE '2026-12-01');
UPDATE daily_rest SET event_day = DATE '2026-12-02' WHERE id = 1;
COMMIT;
```

The transaction sees its staged snapshots. Just before PostgreSQL commits,
the extension sends one CommitTable request for a single table or one
`transactions/commit` request for all tables written in the same catalog.
The catalog must still have the original UUID, main snapshot, schema,
spec and assigned field IDs. HTTP 409 raises SQLSTATE `40001`. If the
outcome is unknown (`40003`), check the catalog before retrying. Files
that could be visible are retained and may need orphan cleanup.

The first access pins the URL, warehouse and token for that table until
transaction end. Use a single catalog and identity across writes. Multiple tables require a
catalog with atomic transactions. A rejected batch aborts all changes. The
extension never falls back to individual table commits. PREPARE TRANSACTION is
unsupported. The REST protocol has no PostgreSQL prepare phase. REST writes
use only a virtual transaction ID. Before publishing, the extension rejects
transactions that acquired a PostgreSQL XID, including local writes, DDL,
temporary table writes or an explicit `pg_current_xact_id()` call. Use
`pg_current_xact_id_if_assigned()` for inspection. Use PostgreSQL as the
catalog when changes to Iceberg and local tables must commit together.

**Scope and limits**

- Reads cover Iceberg v1 and v2 snapshots with Parquet data files, including
  partitioned data whose selected columns are present in the files. There
  is no partition-transform pruning. Hive directory inference is a separate mode.
- Delete keys must be top-level integers, booleans, strings, binary, fixed,
  UUID, date, microsecond time or timestamps, or decimal128. Other file
  formats and newer table versions are rejected. Parquet field IDs are required.
  Name mappings and nested schema evolution are unsupported.
- The metadata file must be directly under the table's `metadata/`
  directory. Manifest lists, manifests and data must remain under that
  table root. Use S3 settings for credentials and endpoints. URI query
  strings, fragments and escaped S3 keys are unsupported.
- Table metadata can be plain or gzip-compressed JSON. Gzip is detected
  by its header. The 128 MiB limit applies before and after decompression.
  PostgreSQL writes `.gz.metadata.json` when the table property
  `write.metadata.compression-codec` is `gzip`, or when the previous
  metadata was compressed and the property is absent. REST catalogs
  choose their own published encoding.
- The projected Avro reader supports Iceberg writer
  schemas with inline types, field IDs and uncompressed, deflate, Snappy
  or sized Zstandard blocks. Each metadata object and decompressed block
  is limited to 128 MiB.

## How vexec reads and writes it

vexec finds a table's batch source and sink by its access method, in its
registries, which a library fills while the postmaster preloads it
(`vexec_register_source()`, `vexec_register_sink()`).  ch_table_engines'
`parquet` access method fills them from `src/vexec.c`, over ClickHouse's
Parquet reader; this module fills them from its own `src/vexec.c`, over
Arrow's:

| The contract | ch_table_engines' `parquet` | vexec_parquet |
|---|---|---|
| begin/next/retain/release/rescan/end | ClickHouse's columns cut into batches | Arrow's arrays cut into batches of `max_rows`, each column pointing into Arrow's buffers where vexec's layout is Arrow's (FIXED, SCALED, OFFSETS, VIEW), the rest converted |
| units | ClickHouse's parts and granules | row groups, from the listing a scan takes as it begins; a parallel scan's shared by an atomic counter |
| `estimate`, `estimate_ex` | parts' rows and bytes | row groups' rows and the spec's columns' compressed bytes, in the units its quals keep, plus the largest reported single-column distinct count per unit rounded down to a power of two for planning |
| `aggregate` | part statistics | count(*) from the row-group count less snapshot-visible deletions. Column counts, extrema and fixed binary length sums use statistics from intact row groups |
| `set_keys`, `set_join_keys` | granule pruning | row groups whose min/max no key meets passed over |
| steps (`next_rest`) | columns in steps | a later step's columns read for a batch only where a row is left |
| `fetch_columns`, `estimate_ex`'s `fetch` | a fetch's columns decoded alone (VC16), a row read where it lies (VC34) | a fetch's named columns alone, each from the data page holding its row -- found by the offset index, or by the pages' headers -- that page kept for the next fetch in it; priced as a page of each column |
| `next_unit`, `read_unit`, `unit_tids` | the GPU tier's units | a local file's row group as `VEXEC_UNIT_PARQUET`, its deleted rows as bits, where the GPU's executor makes its values as the CPU's reader does (below) |
| the sink | VecInsert into ClickHouse's columns | VecInsert into the write buffer by column, in its files' layouts |

For a bounded sort that defers wide columns, VecSort fetches the winning
Parquet rows in batches of up to 32 TIDs. Within each batch it reads in TID
order so nearby winners can reuse decoded pages, then evaluates the output
in sort order. `EXPLAIN (ANALYZE, VERBOSE)` reports `Late Fetch Batches`
when multiple rows were fetched together.

For a threaded fetch of at least 16 uncached columns, the reader can skip
to the requested row in an unindexed page larger than 8,192 rows and
materialize at most 256 rows from there. This saves work when winners are
scattered across row groups. A subsequent miss on a cached column in the
same row group restores full-page caching for that fetch.

Each row group is pruned by its statistics against the spec's quals:
comparisons of a column with a constant (commuted too, and across the types
of a btree family), `= ANY`, `IS [NOT] NULL`, boolean columns, AND and OR;
text by its bytes under a deterministic collation, and ranges of text under
C's only.  Without vexec the plain scan reads every row group.

A vector scan of external Parquet files can also use standard split-block
Bloom filters for equality and IN lists of up to 32 non-NULL integers.
This applies to matching signed smallint, integer and bigint columns. The
reader probes a filter after the row group's statistics allow a match.
The scan rechecks surviving rows with PostgreSQL's predicate. The source's
`units_pruned` and `units_read` counters include this pruning.

### The GPU tier

With vexec_gpu preloaded and `vexec.gpu` on, VecAgg's device strategy and a
scan's own device read take a scan's row groups from `next_unit()`, and
vexec_gpu's executor reads them from their files with libcudf; the rows the
snapshot does not see go with each as its deleted bits, and its TIDs come
from its rows' places (`unit_tids()`).  A row group goes to the device only
where it is a local file's and the executor makes each of its columns'
values as `src/read.c` does; any other is the CPU's, read by the next
batches:

- each column of the file's own type of the table's -- an integer widened
  where every value of its type is one of the column's (a signed one no
  wider, an unsigned one narrower), no dictionary-typed strings -- and a
  decimal at the column's scale;
- text from elsewhere only in a UTF-8 database and of no varchar's length:
  the CPU's reader makes it the database's encoding, or cuts it to the
  length, as input does;
- dates and timestamps the row group's statistics show finite -- the
  executor keeps no infinity -- and, from elsewhere, within PostgreSQL's
  range, of seconds, milliseconds or microseconds; and integers of days or
  of seconds since 1970 declared dates and timestamps (below), their
  statistics within PostgreSQL's range;
- no chunk under snappy or LZ4 whose first data page is of version 2, as
  its header says (Arrow's writer counts every data page as of version 1 in
  the footer): libcudf 25.06 never finished reading pyarrow's
  dictionary-encoded ones under snappy, holding the device until its
  executor was killed, and fails to decompress LZ4's.

### What a scan reads of a footer

A process's first query of a table reads no footer it need not
(pg_vector_executor.md §3.34, PQ1 to PQ4):

- **An own file's facts in its catalog row.**  As a file is written its
  facts -- its columns as Arrow's reader makes them, their names and field
  ids, its codec, its data pages of version 1, which the writer makes -- go
  into its `vexec_parquet.files` row beside its statistics, and a scan opens
  the file of them: planning and pruning read the catalog's statistics, a
  device unit is handed from the facts and the statistics of its dates and
  timestamps, and only a unit read on the CPU, or a fetch, reads the footer
  -- as Arrow's reader opens on the file.  `vexec_parquet.verify_facts()`
  checks them against the footer read again.  A file written before them
  is read by its footer.
- **Arrow's reader opened as a unit is first read on the CPU**, not as its
  file is opened.
- **An own table's listing kept for its snapshot**: the planner's estimates
  and the scan's start read the catalog once where their snapshots see the
  same rows of it -- of the transaction, its command, the same transactions
  in progress -- and the process wrote none in between; a column's
  statistics are decoded as they are first asked for.
- **External files' facts in shared memory**, every chunk's statistics among
  them: the first process that reads a file's footer keeps them under its
  location, size and modification time, and the next plans, prunes and
  hands device units without reading it.  `vexec_parquet.footer_cache_size`
  of the server's shared memory, the oldest entries going first.
- **A footer of the scan's columns alone** (pg_vector_executor.md §3.37,
  PQ11): beside an external file's facts its footer's index -- where each
  schema element, row group and column chunk lies in the footer's bytes,
  walked once by the process that reads the footer -- so that the next
  process opens Arrow's reader for a unit on the CPU over a footer of the
  file's row groups and the scan's columns, made of the footer's bytes by
  the index, rather than parsing the whole footer: each participant of a
  parallel scan of ClickBench's own file of 226 row groups by 105 columns
  parsed 2.4 MB of it, about 16 ms.  The key-value metadata is left out of
  it, an Arrow schema there naming every column: a column whose type Arrow
  makes otherwise of its Parquet type alone -- a large string, a
  dictionary -- has its file read through the footer whole.  So is a file
  with encrypted metadata or without a cached index. A scan of top-level
  scalar fields can use the projected footer even when other fields contain
  nested attributes. Selecting a nested field requires the full footer.

### How a scan reads on the CPU

pg_vector_executor.md §3.37 (PQ8, PQ9, PQ12 to PQ14):

- **Arrow's buffers from a pool of the engine's own:** a block of 256 kB or
  more is mapped, grown and shrunk by `mremap()` -- a column chunk's
  strings grow by doubling as Parquet's decoder appends to them, and shrink
  to fit as the builder finishes, which glibc's allocator made a copy into
  new pages each time -- and a freed one is kept for the process's next
  reads, `vexec_parquet.read_memory_mb` of them, all given back as the
  transaction ends.
- **Another writer's text checked a batch at once:** a batch's strings, one
  run of bytes in Arrow's string layout, checked as the database's UTF-8
  once, each one's first byte none of a character's continuation bytes --
  which makes each string whole -- and where that fails each string alone,
  for its own error.
- **And once a column chunk:** a scan that checked every value of a column
  chunk, its row group read whole, marks the chunk so in the file's facts
  in the shared footer cache (`vexec_parquet.footer_cache_size`), and a
  later reader -- the next process, which takes the facts from there --
  passes its check over.  A chunk with a value that fails is never marked;
  the mark goes with the file's facts, its path, size and modification
  time.
- **A later step's columns by the pages its batches need:** where vexec
  reads a scan's columns in steps, a later step's are read forward through
  the unit by one page reader a column -- its dictionary decoded once, the
  data pages wholly before a batch with a row left passed over
  undecompressed, a batch's rows read as its own arrays -- not the column
  chunk decoded whole as its first batch asks.  A local file's columns that
  are not repeated, nor read as dictionaries, nor INT96; else whole.
  With offset indexes, sparse later steps containing text, bytea or matching
  signed 16-, 32- and 64-bit integers can read individual pages on local files
  or S3. Each column uses its own page boundaries. Columns whose selected
  rows touch more than half their pages use the contiguous batch range when
  another column in the step benefits from sparse reads.
- **Row groups cut into ranges of rows where few are kept:** a parallel
  scan whose quals keep fewer row groups than twice the participants a
  gather may have reads them as ranges of 64K rows or more, each
  participant decoding a range's pages alone -- all of them cut alike, by
  the listing the leader hands its workers, the quals and the settings.
  Not where a device may read the scan's units (`vexec.gpu` on, with device
  units), whose units stay row groups; not where the quals keep every row
  group, whose units `aggregate()` may answer from their statistics.

## Options and settings

| Option | Of | |
|---|---|---|
| `location` | a table that reads files | a path, a `file://` or an `s3://` URI: a file, a directory, or a glob (`*`, `?`, `[...]`, `**`); set again by ALTER TABLE, its files checked as CREATE TABLE checks them; never reset |
| `iceberg_metadata` | an external Iceberg table | committed metadata JSON file, mutually exclusive with `location` |
| `iceberg_location` | a Hadoop Iceberg table | root with numbered metadata files |
| `iceberg_table` | a REST Iceberg table | namespace and table name |
| `iceberg_writable` | a current unpartitioned v2 table | enable writes, default off |
| `lakefs_ref` | an external S3 Parquet table | `branch:name`, `tag:name` or `commit:id` in the lakeFS repository |
| `iceberg_ref` | an external Iceberg table | read a branch or tag from the pinned metadata |
| `iceberg_snapshot_id` | an external Iceberg table | optional snapshot ID from the metadata, reset for the current snapshot |
| `storage` | a table of its own files | the root of its files: a directory or an `s3://` URI; changed only while the table has no file |
| `codec` | " | `lz4` (default), `zstd`, `snappy`, `gzip`, `brotli`, `none` |
| `compression_level` | " | the codec's level |
| `row_group_rows` | " | the rows of a row group, 1024 to 67108864 (131072) |
| `page_bytes` | " | a data page's uncompressed bytes, 1024 to 67108864 (1048576): a fetch by TID reads one page of each column it reads |

| Setting | |
|---|---|
| `vexec_parquet.storage` | the root of the files of tables without `storage` (superuser): empty, each database's own directory |
| `vexec_parquet.codec`, `.row_group_rows` | the defaults of the options |
| `vexec_parquet.buffer_rows`, `.buffer_mb` | the rows and memory a table's buffered rows take before they are written as a file (1048576 rows, 256 MB) |
| `vexec_parquet.sync` | whether a local file is synced before its row commits (on) |
| `vexec_parquet.enable_pruning` | whether a scan passes over row groups by their statistics (on) |
| `vexec_parquet.enable_device_units` | whether vexec's GPU tier may read a scan's local files itself (on) |
| `vexec_parquet.enable_point_reads` | whether a fetch by TID reads each column's data page holding its row alone (on) |
| `vexec_parquet.enable_fetch_columns` | read the projected columns for late sort fetches and read-only GiST scans, including index rechecks and ordering expressions (on) |
| `vexec_parquet.fetch_threads` | the threads a fetch by TID reads its columns' data pages on, at once, the engine's own; 1, a page at a time (16) |
| `vexec_parquet.footer_threads` | concurrent uncached footer reads when listing external files (8 by default, 1 for serial reads); file and TID order follow the listing |
| `vexec_parquet.footer_cache_size` | the shared memory keeping external files' facts, so that a process reads no footer another has read (64 MB; 0 none; at server start) |
| `vexec_parquet.enable_footer_cache` | whether a scan reads and fills it (on) |
| `vexec_parquet.enable_projected_footers` | whether a scan reads an external file's row groups through a footer of its columns alone, of the footer's index in the shared footer cache (on) |
| `vexec_parquet.read_memory_mb` | the memory of Arrow's freed large buffers a process keeps for its next reads, given back as the transaction ends; 0 keeps none (256 MB) |
| `vexec_parquet.enable_step_pages` | whether a scan's later steps decode only the data pages their batches need (on) |
| `vexec_parquet.enable_row_ranges` | whether a parallel scan that keeps few row groups reads them as ranges of rows, where no device may read its units (on) |
| `vexec_parquet.enable_text_marks` | whether another writer's text a scan found UTF-8 whole is marked so in the shared footer cache, a column chunk at a time, and not checked again (on) |
| `vexec_parquet.s3_endpoint`, `.s3_region`, `.s3_scheme`, `.s3_virtual_addressing` | S3's endpoint (or `AWS_ENDPOINT_URL`), region (or `AWS_REGION`), `https`, path-style addressing |
| `vexec_parquet.s3_access_key_id`, `.s3_secret_access_key`, `.s3_session_token`, `.s3_anonymous` | credentials, superuser-only, the secrets never shown; empty for the AWS SDK's chain |
| `vexec_parquet.s3_io_threads`, `.s3_prefetch`, `.s3_connect_timeout`, `.s3_request_timeout` | Arrow's I/O threads, prefetch of S3 ranges, and timeouts. Sparse page reads initially coalesce gaps up to 64 KiB and adapt to measured GET latency and throughput on the same S3 client (4 KiB–1 MiB). Concurrent point reads cap the gap at 64 KiB. Merged reads are capped at 4 MiB each and 16 MiB per fetch. |

An `s3://` URI's query may name its own `region`, `endpoint_override` and
`scheme`; credentials in a URI are refused.  In an `s3://` URI `?` begins
the query, never a wildcard: a glob there uses `*` and `[...]`.

## Tables of their own files

- **Writes.**  A statement's rows go into a per-backend write buffer, one per
  table, and become a file when the statement ends, before a scan whose
  snapshot would see them, and at the buffer's limits.  A file's rows take
  consecutive row ids; a row's TID is its row id (291 to a block number).
  A local file is written to a temporary name, synced, renamed and its
  directory synced before the row naming it commits.
- **MVCC by catalogs.**  The extension's heap catalogs say what exists:
  `vexec_parquet.files` (a file, its first row id, its rows, its row
  groups' statistics), `vexec_parquet.tombstones` (a deleted, updated or
  locked row), `vexec_parquet.storages` (each storage's next row id and
  file), with UNLOGGED twins for UNLOGGED and temporary tables.  A file's
  rows are visible where its catalog row is; a row is deleted where a
  visible tombstone names it.  An update is a tombstone that names the new
  version's row id and the new row; a row lock is a tombstone of the
  running transaction, deleted before it commits.  Writers of one row
  serialize on a tuple lock and wait for each other's transactions as
  heap's do: EvalPlanQual follows an update to the newest version,
  REPEATABLE READ fails with a serialization error, SERIALIZABLE takes
  relation-level predicate locks.  Every update takes the strongest row
  lock: a `FOR KEY SHARE` lock makes it wait, as it would not heap's no-key
  update.
- **System columns.**  `ctid` the row id's TID; `xmin` the transaction
  that wrote the row's file (frozen for a table that reads files); `xmax` the
  deleting, updating or locking transaction, as heap's shows it, so that an
  upsert's `RETURNING xmax = 0` tells an insert from an update; `cmin` and
  `cmax` 0.
- **Storage.**  `$PGDATA/base/<db>/vexec_parquet/<relfilenumber>` (or the
  tablespace's), or `<root>/<system identifier>/<db>/<spc>_<relfilenumber>`
  under a `storage` root; each file `<file id>_<FullTransactionId>.parquet`;
  a temporary table's directory `_t<backend>`.  TRUNCATE, VACUUM FULL,
  CLUSTER and a rewriting ALTER TABLE make a new directory and drop the old
  one when the transaction commits; an aborted transaction's files go when
  it aborts, and VACUUM deletes a file no catalog row names whose writer
  has ended -- a crash's.
- **Columns by field id.**  A file's columns are named by the attributes'
  names and carry their attribute numbers as Parquet field ids, so that a
  column renamed, added (its default as the missing value of older files),
  dropped or retyped (by a rewrite) reads older files right.

| PostgreSQL | Arrow, in the files a table writes |
|---|---|
| bool, int2, int4, int8, float4, float8 | bool, int16, int32, int64, float, double |
| oid, "char" | uint32, int8 |
| date, time, timestamp, timestamptz | date32, time64[us], timestamp[us], timestamp[us, UTC] |
| numeric(p,s), p ≤ 38, 0 ≤ s ≤ p | decimal128(p,s); a file with a NaN keeps the column's binary images |
| text, varchar, bpchar | string; binary in a database of another encoding |
| bytea | binary |
| uuid, json | Arrow's `arrow.uuid` and `arrow.json` extension types |
| any other fixed-length type (interval, timetz, money, name, macaddr, point, an enum, ...) | fixed_size_binary(its length): its bytes |
| any other variable-length type (numeric otherwise, jsonb, arrays, composites, ranges, inet, ...) | binary: its varlena image |
| a domain | its base type's |

The images are this access method's to read, in this database: an enum's
or a composite's values name its OIDs.  A table that reads files reads
another writer's types: every integer width, signed and unsigned (to the
column's range), half and single floats, decimal32 to 256, every time unit,
dates of both widths, string, large string, string view and dictionary
columns, fixed_size_binary(16) as uuid, any string column through the
column type's input function, any binary column through its receive
function, as COPY BINARY reads a value (pg_vector_executor.md §3.39, PQ15),
and lists and maps of flat children as arrays, hstore and jsonb (§3.40,
below); any other nested column is refused.  A timestamp
without a time zone read into timestamptz is taken as UTC.  An integer
column declared `date` counts days since 1970, and one declared `timestamp`
or `timestamptz` seconds since 1970 -- ClickHouse's Date and DateTime, as
ClickBench's own Parquet file holds EventDate and EventTime -- read so by the
CPU and by the GPU's executor, a value past PostgreSQL's range an error, and
their statistics prune as a date's and a timestamp's do (pg_vector_executor.md
§3.35, PQ6):

```sql
CREATE TABLE hits (..., eventtime timestamp NOT NULL, eventdate date NOT NULL, ...)
  USING vexec_parquet WITH (location = '/data/hits.parquet');   -- int64 seconds, uint16 days
```

### GeoParquet: PostGIS's geometry

A column of WKB declared PostGIS's `geometry` or `geography` is read through
the type's receive function, with the column's typmod (pg_vector_executor.md
§3.39, PQ15-PQ18).  A file column is one of geometries where GeoParquet's
metadata names it -- the footer's key `geo`, of every version, the only sign
of one in GeoParquet 1.x's files ("V1", DuckDB's default) -- or where its
type is Parquet's GEOMETRY or GEOGRAPHY (GeoParquet 2.0's, and DuckDB's
"BOTH" and "V2"); the key is kept in the file's facts with the types' CRSs
and each row group's GeospatialStatistics, so that no process reads a
footer for them.  For `geometry`:

- **The SRID is the file's CRS's**: the logical type's where it writes one,
  else GeoParquet's `crs` of the column, else -- neither names one --
  OGC:CRS84, both formats' default, SRID 4326.  EPSG's codes (`EPSG:<n>`, a
  PROJJSON's `id`), Parquet's `srid:<n>` and OGC:CRS84 are known; GeoParquet's
  `null`, and any other CRS, are unknown.
- **A typmod with an SRID** reads no file of another known SRID: an error as
  the file is opened, at CREATE TABLE for its first file.  **A column without
  one** gives the file's SRID to every value of WKB without an SRID of its
  own; an EWKB's own SRID stays.  An unknown CRS changes nothing: the typmod's
  SRID, or 0, as COPY BINARY gives.
- **A value PostGIS refuses** -- another geometry type than the typmod's, a
  line of one point, WKB that does not parse, an EWKB of another SRID -- is
  PostGIS's own error, as COPY BINARY's is, with the column and the file it
  was read from.
- **Spherical edges** (Parquet's GEOGRAPHY, GeoParquet's `edges: "spherical"`)
  are not a geometry's: declared `geometry` they are an error; `geography`
  reads them.
- **`&&` against a constant prunes row groups** where vexec reads the table
  in `vexec.mode=auto` or `force`. The reader uses the row group's
  GeospatialStatistics, then a GeoParquet 1.1 covering box, then the file's
  `bbox`. It rounds boxes outward to floats for PostGIS's `&&`.
  For a covering box, all four leaves must have exact, finite extrema and zero
  nulls. The footer can exclude a group before reading any covering values
  when it also records zero NaNs and proves every box is ordered on both axes.
  Otherwise a row-level covering scan retains unknown or wrapped boxes for
  PostGIS. If a full scan verifies every box against the footer extrema, later
  scans in the same backend can use those extrema while the footer is cached.
- `ST_Intersects(g, literal)` and `ST_Intersects(literal, g)` can skip
  disjoint row groups when the geometry column and literal have the same
  positive SRID. A full forward read of a group's geometry column checks
  every WKB against its declared type and records that fact in the shared
  footer cache. Subsequent scans can prune that group while the entry is
  cached. Within a validated group, a required intersection filter can also
  use GeoParquet covering columns to skip disjoint row ranges. Missing or
  uncertain covering bounds keep the row. Surviving rows still run the
  original predicate, including holes and boundaries.
- `ST_DWithin` can use the same validated groups for an XY `Point` column
  and an XY point or axis-aligned rectangle literal with a matching positive
  SRID. The reader expands the literal's bounds by the constant radius,
  then PostGIS evaluates the exact distance on the remaining rows. The first
  scan of an unvalidated group checks its WKB. Both native and vector scans
  can record that validation.
- A required `ST_Intersects` or the above `ST_DWithin` with constant
  radius can also take a scalar subquery
  or a correlated executor parameter on either side. Once PostgreSQL
  supplies the geometry, a vector scan can skip validated groups outside
  its XY bounds. Top-level AND conditions can also compare a date,
  timestamp, timestamptz or integer column with a constant of the same
  type using a built-in B-tree comparison. The source forgets the box
  on rescan. This requires a known matching SRID and excludes row
  security and policy filters.
  Validated GeoParquet 1.1 covering columns can then skip disjoint
  ranges within groups. A window covering the entire group avoids
  reading these columns. The first group may be needed to evaluate
  a lazy subquery. When two validated groups are disjoint, the planner
  discounts at most one
  average group, capped at 5% of the scan.
- A direct vector scan on the probe side of a two-argument
  `SpatialBoxJoin` can skip validated groups outside the current block.
  The probe can have the same safe comparisons as a runtime window.
  Up to 32 build rows use separate boxes. Larger builds check the
  packed tree for a matching box after testing the root. This never
  drops a preserved row from a left join. Look for `Spatial Probe Units
  Skipped` in EXPLAIN ANALYZE. Set `vexec.enable_source_join_keys=off`
  to compare with the same join reading all groups.
- In `EXPLAIN ANALYZE`, the vector scan reports nonzero counts across
  participants and rescans. Each claimed unit (a group or a parallel
  range) has one dynamic outcome before any ordinary filters. Look for
  `Spatial Units Skipped`, `Spatial Units Overlapping`, `Spatial Units
  Before Parameter`, `Spatial Units Without Window` (including NULL),
  `Spatial Units Awaiting Validation` or `Spatial Units Without Bounds`.
  The join's skip count refers to the same exclusions. `Spatial Covering
  Rows Excluded` separately counts physical rows ruled out by the
  dynamic window within surviving units, before combining page indexes.
- `vexec_parquet.columns()` and `column_list()` declare such a column
  `geometry`, of GeoParquet's `geometry_types` and the SRID where they are
  known, wherever PostGIS is installed; `bytea` for spherical edges.

```sql
CREATE EXTENSION postgis;
SELECT vexec_parquet.column_list('/data/ways/');   -- ..., linestring geometry(LineString,4326), ...
CREATE TABLE ways (id int8, h33 int2, linestring geometry(LineString, 4326))
  USING vexec_parquet WITH (location = '/data/ways/');
SELECT count(*) FROM ways WHERE linestring && ST_MakeEnvelope(100.50, 13.70, 100.52, 13.72, 4326);
```

Without PostGIS a column of WKB is `bytea`, or any type with a receive
function of its own.

#### Clustering a local GeoParquet file

For repeated spatial queries, [cluster_geoparquet.py](tools/cluster_geoparquet.py)
can write a new file with tighter group bounds. Run it offline with NumPy,
Shapely 2 and PyArrow 26. It reads one file into memory and needs room for
the reordered copy and sort keys. It requires GeoParquet 1.x with planar
binary WKB and the default CRS (no explicit `crs` key) for every geometry
column. It keeps the GeoParquet metadata, writes Parquet GEOMETRY statistics
and compresses with Zstandard. It refuses an existing destination.

```sh
python3 modules/vexec_parquet/tools/cluster_geoparquet.py input.parquet sorted.parquet --row-group-size 65536
```

The default `--order auto` compares the input order, Morton (`z`) and Hilbert
order on the primary geometry's bounding box center. It counts how many
output groups intersect each window and chooses the lowest total, preferring
input order on ties. The JSON report shows these counts. By default it
samples up to 128 centers with a fixed seed and uses windows spanning 1%
of each axis. Supply `--windows queries.json` with an array such as
`[[-112, 34, -110, 36], [-75, 40, -73, 42]]` to score your own workload.
You can force `--order input`, `--order z` or `--order hilbert`.

Measure your date and full scans as well. Spatial ordering can spread
timestamps across more groups. Point a separate external table at the new
file for comparison. Keeping both files in a directory read as one dataset
would duplicate the rows.

### Lists and maps

Set `vexec_parquet.write_nested = on` in loading sessions to write integer arrays
as Parquet LISTs and UTF-8 hstore as MAPs. This lets vector scans use the nested
kernels directly, including integer-list overlap with a constant array. For
hstore, both server and client encoding must be UTF-8. An array column with
multiple dimensions or a nonstandard lower bound in any row keeps its binary
representation for that file. Existing and new files may coexist. The default
stays off because a random point read of a repeated field can decode its whole
column chunk.

A list (and a large list) of flat elements is read as an array of the
declared element type, one-dimensional, of lower bound 1: each element as
a column of that type reads it -- `bigint[]` of int64's, `smallint[]` or
`"char"[]` of int8's, `text[]` or `varchar(n)[]` of strings (their encoding
checked, a typmod applied), a string element of another type through that
type's input function -- its NULLs kept, an empty list an empty array.  A map
of strings to strings is read as `hstore`, made by hstore's own constructor,
`hstore(text[], text[])`, which keeps one of a key given twice; any map of
flat keys and values -- or of strings, declared so -- as a `jsonb` object:
its keys as text, its values JSON's own (numbers, booleans, strings, null;
dates and times in ISO 8601, a float's NaN and infinities as text, as
`to_jsonb()` makes them), a key given twice its last value (§3.40, PQ19 and
PQ20).  A list of lists or of structs, and a map of nested values, are
refused.  The file's children's types are kept in its facts with the rest.

```sql
CREATE EXTENSION hstore;
SELECT vexec_parquet.column_list('/data/ways/');  -- ..., tags hstore, "pointIdxs" bigint[], "h38Indexes" integer[], ...
CREATE TABLE ways (id int8, tags hstore, "pointIdxs" int8[]) USING vexec_parquet WITH (location = '/data/ways/');
SELECT count(*) FROM ways WHERE tags -> 'highway' = 'residential';
```

Their values are made a row at a time, and their operators -- hstore's
`->` and `?`, `cardinality()`, `= ANY` -- run as PostgreSQL runs them, in
vexec's batches too: hstore's functions are not leakproof, so vexec runs a
qual of them lazily.  The plain scan makes every column of a row, a
nested one among them; `vexec.mode` auto or force reads only those a query
asks for.

## Functions

| Function | |
|---|---|
| `vexec_parquet.columns(location)` | the columns of a location's first file, as a table would declare them -- a GeoParquet column `geometry(type,srid)` where PostGIS is installed, a list an array of its elements' type, a map of strings `hstore` where hstore is installed, any other map `jsonb` -- and their Arrow types |
| `vexec_parquet.column_list(location)` | the same, as CREATE TABLE's column list |
| `vexec_parquet.files(regclass)` | the files a scan of the table now reads: id, path, rows, bytes, row groups, first row id |
| `vexec_parquet.file_schema(path)`, `vexec_parquet.file_row_groups(path)` | a file's columns as Arrow's reader makes them; its row groups' rows, bytes and writer |
| `vexec_parquet.fetch_stats(reset)` | the process's fetches by TID: rows, the columns read for them, data pages read alone and those of them the offset index found, columns a kept page or chunk answered, column chunks read whole; reset where asked |
| `vexec_parquet.read_stats(reset)` | what the process read to plan and scan: footers read from files, files opened of their facts, footers read later for Arrow's reader, own tables' listings read from the catalog, columns' statistics decoded; the shared footer cache's entries, bytes, finds, misses and entries kept |
| `vexec_parquet.scan_stats(reset)` | how the process's scans read (§3.37): Arrow's large blocks mapped, reused and moved, the bytes kept; text checked a batch at once or a value at a time, batches of text found UTF-8 whole before and column chunks marked so; readers over footers of their columns, and those refused for a type; units cut into ranges of rows; batches whose later steps were read by pages, and the data pages decoded and passed over |
| `vexec_parquet.verify_facts(regclass)` | an own table's files: whether the catalog keeps each one's facts, whether they are its footer's read again, whether every data page is of version 1 |

## Privileges

Setting a table's `location` takes the privileges of `pg_read_server_files`,
its `storage` those of `pg_write_server_files`, as file_fdw's `filename`
does; so do `columns()`, `column_list()`, `file_schema()`,
`file_row_groups()` and `verify_facts()`, which PUBLIC may not execute.
`files()` answers for a table its caller may read, the paths only to those
who may read the server's files.  The catalogs are the access method's
alone.

## Limitations

- **Not in WAL.**  A local table's files are not WAL-logged: a standby, a
  logical decoder, point-in-time recovery past a base backup and pg_upgrade
  see no row of them.  Move such tables with dump and restore.  A database
  with them is no template for CREATE DATABASE, and moves to no other
  tablespace.
- **Compaction.** VACUUM with index cleanup retires a file when every row is
  dead to every snapshot. A subsequent VACUUM can unlink it after readers
  of the old file catalog entry have finished. For mixed live and dead files,
  `SELECT * FROM vexec_parquet.compaction_stats('ways_000')` reports the file
  count, compressed file bytes, live rows and dead rows. For example,
  `SELECT * FROM vexec_parquet.compact('ways', 0.2, 1)` rewrites at most one
  managed leaf with at least 20% dead rows, preferring the largest estimated
  reclaimable byte count. It skips busy or external leaves and returns the
  relations it rewrote. This requires MAINTAIN on the selected leaves and
  uses PostgreSQL REPACK, including its index rebuild, transaction-scoped
  exclusive lock, and visibility rules for snapshots older than the rewrite.
  Install this SQL API with `ALTER EXTENSION vexec_parquet UPDATE`.
- **Refused:** CREATE INDEX CONCURRENTLY and REINDEX CONCURRENTLY (a
  concurrent build reads no consistent set of files), writes to plain
  `location` tables, indexes and partitions of external tables
  (ordinary table-form COPY TO returns no rows to keep external data
  out of pg_dump. Explicit Parquet and Iceberg exports read the rows.
  TRUNCATE leaves the files in place).
- **No pages.**  No TOAST table, `pg_relation_size()` 0, no buffer reads or
  hits in `pg_statio_*` or `pg_stat_io`; TABLESAMPLE SYSTEM samples blocks
  of 291 row ids.
- **Timestamps** past 294247 AD, which Arrow's microseconds since 1970 do not
  reach, are refused as a row is written; so is text not valid in the
  database's encoding, which only a C function can make -- a Parquet string
  is UTF-8, and a scan vouches for its files' text to vexec whole.
- **A table of no columns** keeps its rows' count in a hidden column,
  `_vpq_rows`.

## Building and testing

The Iceberg metadata reader also uses libcurl, nlohmann JSON, zlib, Zstandard and
Snappy. Debian build packages are `libcurl4-openssl-dev nlohmann-json3-dev zlib1g-dev libzstd-dev
libsnappy-dev`. Both Parquet build images include them.

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config        # Arrow C++ by pkg-config: arrow parquet arrow-s3
make PG_CONFIG=... install
make PG_CONFIG=... installcheck                      # a server with vexec and vexec_parquet preloaded
test/vexec/run.sh parquet                            # the leg, in docker/Dockerfile.parquet's image
```

For a live integration run with disposable services, run
[`test/vexec/catalogs-live.sh`](../../test/vexec/catalogs-live.sh) from the
repository root on a Docker host. It uses the local
`pg_accel/vexec-dev:vanilla-parquet` image (override with `VPQ_DEV_IMAGE`)
and pulls missing provider images. Containers share a private loopback
interface and expose no host ports. The test bootstraps an empty Lakekeeper
installation with the provider's example license flag.

The runner creates gzip Iceberg v2 tables and tests rollback, publication,
reads and deletes. Lakekeeper v0.13.4 uses Silo STS sessions, Polaris uses
OAuth client credentials, and both exercise two-table commits. Gravitino
1.3.0 uses the JDBC backend with SQLite and a single S3 table per commit.
The lakeFS quickstart test covers branch writes, savepoints, repository
operations, tag reads and temporary branch cleanup.

Run `VPQ_OPENFGA=1 test/vexec/catalogs-live.sh` for an isolated Lakekeeper
authorization test instead. It starts OpenFGA, an ephemeral loopback OIDC
issuer and a private S3 service. An owner publishes a row. A second login
with PostgreSQL SELECT sees a catalog denial, gets the row after a namespace
grant, then sees a denial on the next transaction after revocation.

For an independent S3 round trip, use a disposable bucket with list,
read, write and delete permissions. In the Parquet development image
after building, use a Python environment with boto3, PyArrow and
PyIceberg (tested with PyIceberg 0.12). This example targets LocalStack
on the loopback interface with test credentials.

```sh
export AWS_ENDPOINT_URL_S3=http://127.0.0.1:4566 AWS_REGION=us-east-1
export AWS_ACCESS_KEY_ID=test AWS_SECRET_ACCESS_KEY=test
VPQ_ICEBERG_TEST_BUCKET=vpq-test-roundtrip test/vexec/iceberg-s3.sh
```

`VPQ_PYTHON` selects the interpreter. The test starts its own PostgreSQL
instance, writes under a unique prefix, checks rollback, reads every row
of three partitioned v2 snapshots with both engines, verifies v1 appends
and deletes the test objects.
Versioned buckets may retain old versions. The test is separate from the
default Moto suite and runs only when explicitly invoked.

For a live REST catalog test, provision a disposable v2 table with
`k long`, `d date` and `label string`. Supply a bearer token through
`VPQ_ICEBERG_TEST_TOKEN` or configure OAuth. Supply storage credentials
in the environment or enable vending. Run this in the same build image.

```sh
export VPQ_ICEBERG_TEST_REST_URL=https://catalog.example/v1/warehouse
# For discovery use the URL through /v1 and set VPQ_ICEBERG_TEST_CATALOG_NAME.
export VPQ_ICEBERG_TEST_WAREHOUSE=s3://scratch/warehouse
export VPQ_ICEBERG_TEST_TABLE=tests.first
# Optional second scratch table exercises atomic multi-table commits.
export VPQ_ICEBERG_TEST_SECOND=tests.second
test/vexec/iceberg-rest.sh
```

The test uses an isolated PostgreSQL cluster and commits INSERT, UPDATE
and DELETE. It prints a unique label to identify test rows if interrupted.
On success it removes the rows. Snapshots and their files remain in the
scratch catalog. Neither external test runs as part of normal regression.

`engine/` is the only C++, behind a C interface (`engine/engine.h`); it
catches every exception and blocks signals while Arrow's and the AWS SDK's
threads may start, so that they inherit masks PostgreSQL's handlers need.
Arrow's pools start in each process as it first reads or writes, never in
the postmaster.

The leg (`test/vexec/parquet.sh`):

- `suite` -- vexec's own regression suite, vexec_parquet preloaded beside it.
- `parquet` -- the module's suite (`test/sql`): `types` (every type class
  round trip and the Arrow type it is written as), `dml`, `mvcc`, `options`
  (with privileges), `external` (over its own files), `vexec` (force mode
  in both batch formats against the plain executor, statistics, pruning,
  parallel units, the sink), `fetch` (fetches by TID: point reads, kept
  pages, vexec's late columns), `external_arrow` (pyarrow's files,
  `test/data/make_files.py`), `encodings` (their text in LATIN1 and
  SQL_ASCII databases), `geo` (GeoParquet's files of every form read as
  PostGIS's types, their CRSs, refused values, && pruning; where the image
  has PostGIS, as docker/Dockerfile.parquet's does), `nested` (lists of
  every flat element type and maps read as arrays, hstore and jsonb, the
  shapes refused, their operators, vexec's source in both formats), `s3`
  (moto's S3 server on the loopback), `iceberg` (the
  [pg_lake Spark fixture](test/data/pg_lake/README.md) on Moto and generated
  local snapshots covering evolution, time travel, pruning, deletes, DML,
  transaction rollback and REST refresh and commit errors), `catalogs`
  (Lakekeeper, Polaris and Gravitino routing and Iceberg refs), `lakefs`
  (loopback repository API and Moto gateway paths), and
  the isolation specs (`test/specs`): concurrent updates, row locks,
  upserts and foreign keys, SERIALIZABLE.
- `differential` -- the differential runner's sessions over tables of their
  own files: PostgreSQL's schedule and vexec's corpus with
  `default_table_access_method = vexec_parquet`, every force session
  answering as off but where a difference is kept, reviewed
  (`test/vexec/differential/kept/pg_parquet`: plans handed as rows, ties'
  order, a case-insensitive group's representative).

## Licence

Apache-2.0, as Apache Arrow C++ is.

For a Hive dataset such as `/data/events/year=2026/month=12/*.parquet`,
create its parent with `PARTITION BY LIST (year)`, including both directory
keys in the schema. Run `CALL vexec_parquet.refresh_hive('events', '/data/events',
ARRAY['year','month']::name[])` to register the directories and again after
adding partitions. PostgreSQL prunes the registered partitions. Their typed
partition bounds supply the directory columns. Row identity is the usual
partitioned-table pair `(tableoid, ctid)`. For S3 use the endpoint GUC and an
`s3://bucket/prefix` root.
