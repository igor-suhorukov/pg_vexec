# vexec_matview

An experimental [Apache-2.0](LICENSE) PGXS extension for PostgreSQL 19.
A report can keep querying its source table while PostgreSQL reads a smaller
materialized view. The planner compares the original plan with each matching
fresh view and keeps the one with the lowest estimated total cost. A tie
keeps the original plan.

The module builds independently with PostgreSQL 19 server headers and PGXS.
The optional extensions below participate through PostgreSQL's planner hooks
and table access methods.

## Comparison with native PostgreSQL materialized views

Both approaches use ordinary PostgreSQL materialized views. With native
PostgreSQL 19, a report must reference the view to read its stored results.
With `vexec_matview`, you can register the view and enable substitution
without changing the report's SQL.

| Capability | PostgreSQL 19 alone | With `vexec_matview` |
| --- | --- | --- |
| Create a materialized view | ✅ `CREATE MATERIALIZED VIEW` | ✅ Same command |
| Full refresh | ✅ `REFRESH MATERIALIZED VIEW` | ✅ Same command |
| `REFRESH MATERIALIZED VIEW CONCURRENTLY` on heap | ✅ Requires a populated view and a qualifying unique index | ✅ Same requirements |
| Automatically substitute a view for a query on its sources | ❌ | ✅ For matching queries |
| Compare the original plan with plans using different views | ❌ | ✅ Chooses the lowest estimated total cost |
| Detect when local writes make a view stale | ❌ | ✅ Triggers track writes to source tables |
| Fall back to the original plan when a view becomes stale | ❌ | ✅ Includes prepared queries |
| Refresh only changed keys | ❌ | ✅ [Incremental maintenance](#incremental-maintenance) for single tables and fact tables in eligible joins |
| Automatically roll up finer groups into coarser totals | ❌ | ✅ For supported aggregates |
| Substitute views in joins, CTEs and subqueries | ❌ | ✅ Subject to [matching limits](#matching-limits) |
| Check external source freshness before substitution | ❌ | ✅ Through [external freshness providers](#external-freshness-providers) |

In the [regional sales report](#try-a-regional-sales-report), `sales`
holds 100,000 rows. With substitution enabled, PostgreSQL can apply the
date filter to at most 210 rows in `sales_daily` and sum the daily totals
by region. After a write to `sales`, the same query reads `sales` again
until the view is refreshed.

**A direct query against `sales_daily` still reads its stored rows**, which
may be stale. If reports already name the view and can use the results
of the last refresh, native PostgreSQL avoids the extra planning work,
write triggers and change log that come with registration.

### Recommendations by workload

| Scenario | Recommendation |
| --- | --- |
| A few fixed reports can use data as of the last refresh | Use native PostgreSQL materialized views and query them directly. |
| Many analytical queries share the same aggregates | Use `vexec_matview` so several reports can reuse one detailed summary. |
| You cannot change the application's SQL | Register a matching view with `vexec_matview` and enable substitution in the application's sessions. |
| A BI tool generates SQL with different filters and grouping levels | Use `vexec_matview` for [supported queries](#matching-limits). Check which views the reports scan with `EXPLAIN`. |
| Only a few keys change in a large table between refreshes | Use `vexec_matview` with [incremental maintenance](#incremental-maintenance). An index on the source key can reduce the work. |
| A critical OLTP workload has frequent writes | Start with native PostgreSQL. Before adopting `vexec_matview`, measure trigger overhead and how long incremental refresh blocks writers. |

The main benefit is **cost-based query rewrite**. Like an index, a
registered view can speed up a query without the application naming it.
The planner can choose the view when it is fresh, matches the query and
lowers the estimated cost.
This works on [vanilla PostgreSQL 19](#standalone-on-vanilla-postgresql-19)
without the pg_vexec vectorizer.

## Install

Point `PG_CONFIG` at your PostgreSQL 19 installation. Run these commands in
`modules/vexec_matview` with permission to install server extensions.

```sh
make PG_CONFIG=/usr/local/pgsql/bin/pg_config
make PG_CONFIG=/usr/local/pgsql/bin/pg_config install
```

From the repository root, `make EXTENSIONS=vexec_matview` and
`make EXTENSIONS=vexec_matview install` build and install the same module.

### Standalone on vanilla PostgreSQL 19

`vexec_matview` runs on unmodified PostgreSQL 19 without the pg_vexec
vectorizer (`vexec`) or any other module from this project. You can copy
just the `modules/vexec_matview` directory and build it with the commands
above. PostgreSQL uses its standard planner and row executor for both the
original query and the materialized view plan.

To try it without a server restart, connect to a scratch database as a
superuser and run these commands in one session.

```sql
CREATE EXTENSION vexec_matview;
SET vexec_matview.enabled = on;
```

Run the [regional sales report](#try-a-regional-sales-report) as written
in the same session. Both `sales` and `sales_daily` use the default heap
storage. After registration, look for a scan of `sales_daily` in `EXPLAIN`
even though the query names `sales`. A write to `sales` makes the view
ineligible until refresh. [Incremental maintenance](#incremental-maintenance)
also works on heap tables.

`CREATE EXTENSION` loads the library for the current session. In a new
superuser session without preloading, run `LOAD 'vexec_matview';` before
enabling substitution. For reporting roles, the only library you need
to preload from this project is `vexec_matview`.

### Preload configurations

Set `shared_preload_libraries` in `postgresql.conf` using the order below.
Preserve unrelated entries and restart the server after changing the list.

| Configuration | Libraries in preload order | Additional SQL before installing vexec_matview |
| --- | --- | --- |
| PostgreSQL 19 | `vexec_matview` | None |
| PostgreSQL 19 with batch execution | `vexec,vexec_matview` | `CREATE EXTENSION vexec;` |
| PostgreSQL 19 with managed Parquet | `vexec,vexec_parquet,vexec_matview` | `CREATE EXTENSION vexec;` and `CREATE EXTENSION vexec_parquet;` |

Run `CREATE EXTENSION vexec_matview;` once per database as a superuser.
For an existing installation, run `ALTER EXTENSION vexec_matview UPDATE;`
after installing the new files. Substitution is **off by default**. Enable it in reporting sessions with
`SET vexec_matview.enabled = on;`. With vexec installed, use
`SET vexec.mode = auto;` to let vectorized and row execution compete.
A session that only writes the base table needs no settings.

## Try a regional sales report

Run the following as a superuser in a scratch database. For the Parquet
configuration, add `USING vexec_parquet` to the end of `CREATE TABLE`.

```sql
CREATE TABLE sales (sold date, region text, amount integer);
INSERT INTO sales
SELECT date '2026-01-01' + i % 30, 'region-' || i % 7, i % 500
FROM generate_series(1, 100000) AS g(i);

CREATE MATERIALIZED VIEW sales_daily AS
SELECT sold, region, sum(amount) AS revenue,
       count(amount) AS priced, count(*) AS orders
FROM sales GROUP BY sold, region
WITH NO DATA;

SELECT vexec_matview.register('sales_daily');
ANALYZE sales;
ANALYZE sales_daily;
TABLE vexec_matview.status;

SET vexec_matview.enabled = on;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF)
SELECT region, sum(amount), count(*), avg(amount)
FROM sales WHERE sold >= date '2026-01-15'
GROUP BY region ORDER BY region;
```

Look for a scan of `sales_daily` in the plan. The view contains at most 210
rows. PostgreSQL can filter daily totals before grouping them by region.
The average uses total revenue divided by the number of non-null prices.
To compare with the original plan, set `vexec_matview.enabled = off`
and repeat the same report.

## Freshness and administration

```sql
INSERT INTO sales VALUES ('2026-01-25', 'region-0', 200);
TABLE vexec_matview.status;
-- A fresh plan now reads sales, as does a previously prepared report.
REFRESH MATERIALIZED VIEW sales_daily;
ANALYZE sales_daily;
TABLE vexec_matview.status;
-- Stop substituting the view while keeping the view and its data.
SELECT vexec_matview.unregister('sales_daily');
```

* **Registration** requires a superuser at READ COMMITTED isolation. It locks
  all sources against writers and refreshes the view once, even if it was
  already populated. Use `WITH NO DATA` on creation to avoid two builds.
  Keep this transaction short since locks last until commit.
* **Writes** fire an internal, always-enabled statement trigger per distinct
  source of each registered view. The status view lists one row per source.
  INSERT, UPDATE, DELETE, COPY FROM and TRUNCATE on any source mark the
  view stale transactionally. Even a statement that changes no rows can
  mark it stale. Incremental registrations also track the affected keys.
  Rollback removes the change along with the write.
* **Refresh** uses native PostgreSQL commands. The extension installs event
  triggers to track refresh and drop. A refresh clears only changes visible
  to its snapshot. Concurrent commits can leave the view stale. Standard
  `REFRESH MATERIALIZED VIEW CONCURRENTLY` works when the view has a qualifying
  unique index. `WITH NO DATA` makes the view ineligible.
* **Prepared queries** keep the original plan alongside the chosen materialized view.
  At executor startup the extension checks the execution snapshot, source and
  view storage identities, tracking trigger and permissions. It falls back to
  the original plan if needed. A query first planned while stale can keep its
  base plan until PostgreSQL replans it.
* **Permissions** on the original source columns still apply. A reader also
  needs table-level SELECT on the materialized view for it to be considered.
  Grant that access only if reading the entire view directly is appropriate.
  Tables with row-level security are excluded even for a superuser.
* **Removal** of a registered view removes its tracking trigger. Dropping
  the extension leaves user tables and materialized views intact. Register
  the views again after a logical dump and restore because tracking uses local
  object identifiers. [Export registration commands](Maintenance.md#recreating-registrations-after-a-logical-restore)
  before taking the dump.

## When to refresh a materialized view

Registration performs the first refresh. By default, writes invalidate
the view until the next refresh. With keyed tracking, reports can still
use [unchanged keys](Maintenance.md#reports-on-unchanged-keys).
`vexec_matview` has no built-in scheduler.

| Refresh method | Support |
| --- | --- |
| In the writing transaction | ✅ [Immediate maintenance](Maintenance.md#immediate-maintenance) for eligible heap views |
| Manually (ON DEMAND) | ✅ Run the refresh command in a SQL session. |
| On a schedule with `pg_cron` | ✅ Schedule the SQL command with the separate `pg_cron` extension. |
| On a schedule with system `cron` | ✅ Run the SQL command through `psql` from a cron job. |
| From an ETL pipeline after loading data | ✅ Run the refresh step after the load commits. |

For a full refresh, run `REFRESH MATERIALIZED VIEW sales_daily;`.
If you registered the view for [incremental maintenance](#incremental-maintenance),
you can run `SELECT vexec_matview.refresh_incremental('sales_daily');`
as a superuser at READ COMMITTED isolation.

## Materialization storage

The view may use heap, managed Parquet or managed DuckDB independent of
its input. Preload and install the selected storage module. This example stores regional totals in Parquet.

```sql
CREATE MATERIALIZED VIEW totals USING vexec_parquet AS
SELECT region, sum(amount) FROM sales GROUP BY region WITH NO DATA;
SELECT vexec_matview.register('totals');
```

For DuckDB use `USING vexec_duckdb`. Managed targets support native full
refresh and keyed maintenance, including indexes. A read-only external
binding is not a storage destination. The optional `sql/managed_target.sql`
test accepts `psql -v target=vexec_duckdb` or `-v target=vexec_parquet`.

## Incremental maintenance

A superuser can opt in when registering a managed materialized view that
projects or groups rows from one table or an
[eligible inner join](Maintenance.md#fact-tables-and-dimensions).
Choose a stored source column
of type smallint, integer, bigint or date. The view must expose that column
directly, possibly under an alias. For grouped views it must be a grouping
key. The following example continues after unregistering `sales_daily`
above.

```sql
SELECT vexec_matview.register_incremental('sales_daily', 'sold');
INSERT INTO sales VALUES ('2026-01-25', 'region-0', 125);
SELECT vexec_matview.refresh_incremental('sales_daily');
TABLE vexec_matview.status;
```

Registration performs a full refresh. New heap registrations capture
distinct changed keys per statement, including both old and new keys on
UPDATE and NULL keys. Older registrations and other storage methods retain
row triggers. See the [upgrade instructions](Maintenance.md#upgrades).

`refresh_incremental` waits for writers at READ COMMITTED, then locks out
new writers until commit. Ordinary readers can still see the previous rows.
The extension replaces affected rows and preserves other physical IDs.
[Indexes on the view and source](Maintenance.md#choosing-indexes) can
reduce both scans. [Eligible integer aggregates](Maintenance.md#exact-integer-changes)
can merge signed changes directly. Publication and log cleanup roll back
together.

To let the planner combine saved rows with freshly computed keys, enable
[`vexec_matview.hybrid`](Maintenance.md#combining-a-summary-with-its-source).
For direct reads that must reflect each completed write, consider
[`register_immediate`](Maintenance.md#immediate-maintenance). Both options
are off by default.

The return value counts replacement rows inserted. It can be zero when
groups disappear. A return value of `-1` means a native full refresh ran,
for example after TRUNCATE, a storage or trigger change, an unpopulated
view, or more than 10,000 distinct changed keys. A full refresh can block
readers. Re-register after modifying a capture trigger to restore incremental
tracking. Normal `REFRESH MATERIALIZED VIEW` and `unregister` remain available.

## Matching limits

* Definitions can read one table or explicit inner joins with ON clauses.
  Join order, source identities and analyzed ON expressions must match.
  Local sources must be permanent, non-inherited heap or PostgreSQL-managed
  Parquet or DuckDB tables. Managed DuckDB uses the statement and optional
  row triggers, with no DuckDB linkage in vexec_matview. This covers
  `USING vexec_duckdb` tables. Arbitrary database files are excluded. External `location`, Iceberg and foreign tables are excluded.
  Use sources whose writes fire statement triggers. Logical replication
  subscribers and changes made outside PostgreSQL are unsupported.
* Raw projections can supply columns and matching expressions. Every filter
  conjunct in the view must occur in the query. Additional filters must be
  expressible from the stored columns. Matching uses analyzed expressions
  and object identifiers. It does not infer range implications.
* Grouped views use plain source columns as keys. Queries can reuse identical
  groups or group by a subset. Rollups support COUNT, integer and numeric SUM,
  integer and numeric AVG from matching SUM and COUNT(expression), and
  integer, numeric and date MIN/MAX. Empty totals retain PostgreSQL's NULL
  and zero semantics. Some matching queries also support HAVING, ORDER BY
  and LIMIT.
* Integer and numeric VAR_POP, VAR_SAMP, VARIANCE, STDDEV_POP, STDDEV_SAMP
  and STDDEV rollups need COUNT(x), SUM(x) and SUM(x::numeric*x::numeric).
  SUM(x*x) also works when the product fits its type. Use the numeric casts
  to avoid integer overflow. The planner combines the three moments before
  dividing and handles empty and single-value samples.
* PostgreSQL evaluates window functions over the substituted rows, after any
  filtering, grouping and HAVING. This includes ranking, offsets and window
  aggregates with frames. Specify a unique window order for deterministic
  row offsets. Stored window results are excluded from registration.
* DISTINCT, DISTINCT ON and aggregate DISTINCT can execute over raw inputs.
  Exact groups can reuse identical distinct measures. Rollups can compute
  distinct values from projected keys. Partial distinct counts are never
  added together. Aggregate FILTER predicates must match the stored measure
  or be evaluable from the available rows or finer grouping keys. Definitions
  with a top-level DISTINCT are excluded.
* Independent SELECT blocks inside FROM subqueries, scalar subqueries and
  nonrecursive CTEs can use registered views. Both materialized and inlined
  CTEs retain their normal PostgreSQL semantics. The planner compares whole
  plans with one substitution at a time. Correlated and lateral inputs,
  recursive or modifying CTEs and security barriers are excluded.
* GROUPING SETS, ROLLUP and CUBE queries can use raw projections or a
  single level of finer groups. PostgreSQL computes subtotals and GROUPING()
  markers. Each requested key must be available. Definitions containing
  multiple grouping sets are excluded to avoid counting subtotals twice.
* Outer joins, volatile or user-defined functions and unsupported expressions
  keep the original plan. Each eligible candidate adds planning work.
  Registration is explicit. Scheduling remains external.

## Verification

With the extension installed, run `make installcheck PG_CONFIG=...` against
a disposable PostgreSQL 19 test instance as a superuser. PGXS creates its
regression databases. The SQL suite checks both query results and scanned
relation names, extension upgrades and incremental refresh. Isolation tests
interleave writers, a prepared reader and a refresh, including repeatable-read
transactions across a heap swap and incremental changes.

From the repository root, `test/vexec/run.sh matview` runs both suites in
three fresh clusters using the repository's PostgreSQL 19 Parquet test image.
Each cluster compares 225 generated queries with substitution off and on
and runs 75 batches of writes against three summaries, checking their
results against a fresh aggregation after every batch.
The standalone cluster uses no preload libraries. The other clusters force
batch execution and check that the selected view uses a VecScan. The third
also uses managed Parquet sources for the reporting and concurrency tests.

## External freshness providers

Version 1.4 adds a separate registry for single-source external views.
Install the PGXS header `vexec_matview_source.h` to implement a provider
in an optional storage module. Publish its static descriptor from `_PG_init`
with `vexec_matview_publish`. The callback must return the identity of the
data and access policy visible to the actual scan, or NULL to decline.
Keep credentials out of the identity. Neither module links to the other.

A superuser calls `register_external('report', freshness => 'provider')`
in the `vexec_matview` schema. Registration and `refresh_external('report')`
check the version before and after rebuilding. Only the materialized view
owner can substitute it. Other readers keep their original plan.
Native REFRESH invalidates external reuse until a verified refresh.
`external_status` reports the recorded state, without remote I/O.
`mark_stale('report')` disables reuse and `unregister('report')` removes it.
Every execution checks the current provider identity, including cached plans.
A missing provider or changed version selects the original query.

### Foreign tables with explicit staleness

For a foreign table, choose `'manual'` or `'ttl'` only if reports may see
old rows. Both policies use the materialized view owner's data visibility.
Remote writes, including writes through an FDW, do not automatically expire
these bindings. TTL limits the time since refresh started, measured on the
database server. Use one of the following registrations per view.

```sql
SELECT vexec_matview.register_external('hourly', 'ttl', interval '5 minutes');
SELECT vexec_matview.register_external('archive', 'manual');
SELECT vexec_matview.mark_stale('archive');
SELECT vexec_matview.refresh_external('archive');
```

Run `sql/external_fdw.sql` in a disposable test cluster with the extension
loaded and file_fdw available. It checks invalidation and TTL at execution
of a prepared report. A plan compiled while stale may need DISCARD PLANS
to reconsider a subsequently registered view.

### Transactional remote versions

For postgres_fdw, expose a second foreign table with exactly one non-null
bigint in one row on the same server. The remote publisher must increment
it in the same transaction as every relevant change, including policy or
schema changes. Never reuse versions. Require equivalent data visibility
for the report owner and its remote mapping. Restrict writes to the counter.

```sql
SELECT vexec_matview.register_external('hourly', 'remote_version',
    version_relation => 'hourly_generation');
```

The version read shares postgres_fdw's transaction and user mapping with
the data. Missing or duplicate rows disable substitution. Remote errors
propagate. See `sql/remote_version.sql` for a loopback test with a prepared
query, out-of-band writes and a verified refresh.

### Local and S3 Parquet files

For read-only `USING vexec_parquet WITH (location=...)` tables, preload
vexec_parquet built with the provider header. Register with `'manifest'`
for a digest of the bound schema, ordered listing and every file's bytes.
Validation includes a full input read, so use this for expensive reports.
Choose `'immutable_manifest'` to skip content reads only when the publisher
guarantees immutable file names. Publish new files at new paths. Both modes
require files to remain stable throughout an individual statement, including
refresh. Changes between statements cause fallback. The Parquet test leg
exercises a local glob and a loopback S3 service.

### Iceberg snapshots

Use `SELECT vexec_matview.register_external('daily','snapshot');` with a
read-only Iceberg table. The provider resolves the same transaction pin as
a scan, including on first access from a prepared statement. The token
covers the table UUID, metadata location, resolved snapshot, schema, field
mapping, ref and catalog read restrictions. A new version requires a
verified refresh. Writable or staged Iceberg sources are excluded.

### lakeFS exports

For a read-only Parquet export with a lakeFS ref use
`SELECT vexec_matview.register_external('daily','commit');`. The provider
resolves a branch or tag to the same committed path as the table scan.
The current transaction keeps its pin. A later transaction observes a
branch move and uses the source until the next verified refresh.
Writable bindings and exports with staged files are excluded.

### Incremental external refresh

Version 1.6 supports incremental output maintenance without a projected key.
Run `ALTER EXTENSION vexec_matview UPDATE` to install the two-argument
registration function. Existing external registrations can also call
`refresh_external_incremental`, including those created with freshness
options through `register_external`.

```sql
CREATE MATERIALIZED VIEW daily AS
SELECT event_date, sum(amount) FROM events GROUP BY event_date WITH NO DATA;
SELECT vexec_matview.register_external_incremental('daily', 'snapshot', 'event_date');
SELECT vexec_matview.refresh_external_incremental('daily');

CREATE MATERIALIZED VIEW by_account AS
SELECT account_uuid, lower(region) AS region, sum(amount)
FROM events GROUP BY account_uuid, lower(region);
SELECT vexec_matview.register_external_incremental('by_account', 'snapshot');
SELECT vexec_matview.refresh_external_incremental('by_account');
```

Registration populates the view. For a direct, projected integer or date
column that partitions the output, specifying its source name enables
range pruning when the provider supplies statistics. A grouped view
needs that column in its grouping keys for pruning. The executor merges
the old and new ranges of changed files, includes NULL keys and reads
the current source for matching rows. Range width has no limit.

Other columns, composite groups, immutable expressions and missing range
metadata use an exact comparison of the old and new output multisets.
The same path handles invalidated baselines and highly fragmented ranges.
It reads the complete query result, sorts under `work_mem` with temporary
file spill and applies only unmatched deletions and insertions. Equal rows
keep their physical identities, including duplicates. The refresh runs
the definition as the view owner and rechecks the provider version before
publishing changes. Manual freshness still requires the caller to
coordinate external writes.

The return value counts inserted rows. Zero covers a no-op or deletion
without replacement. An unpopulated view requires a rebuild and returns
-1. An unverifiable or changing source raises an error.

Providers may implement the optional `ranges` callback. Emit one stable
identity without newlines per file, with inclusive PostgreSQL key bounds
(date values use PostgreSQL days). Include schema and mapping changes in
the identity. Return false if any affected row could escape these bounds.
The callback runs as the view owner during maintenance only.

### Execution of foreign inputs

External registration works with standalone PostgreSQL. With `vexec`
loaded, eligible aggregates that read a foreign table directly can also
use [foreign scan batches](../vexec/README.md#foreign-scan-batches).
This includes execution of a stored view definition during refresh.
The standalone and vector test clusters exercise file_fdw and a loopback
postgres_fdw server. The vector cluster additionally exercises a wrapper
that returns columns directly.
