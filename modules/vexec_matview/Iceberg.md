<!-- SPDX-License-Identifier: Apache-2.0 -->
# Iceberg materialized views

Starting with vexec_matview 1.7, PostgreSQL can store a registered
materialized view as an Iceberg table in a dedicated local directory or
S3 prefix. Parquet holds the rows, Avro manifests describe the files and
PostgreSQL owns the current metadata pointer. The change log, registration,
publication tokens and file inventory stay in PostgreSQL. A loose collection
of Parquet objects has no publication pointer and cannot serve as the
writable destination.

## Create and refresh

Build both modules from the same checkout. For PostgreSQL 19, preload
`vexec,vexec_parquet,vexec_matview` in that order and restart. Install the
three extensions, or run `ALTER EXTENSION vexec_matview UPDATE` after
upgrading an installation. The [base module](README.md) still builds with
PGXS alone. The [Parquet module](../vexec_parquet/README.md) documents S3
settings, supported field types, partition transforms and REST credentials.
Use a consistent endpoint and region in all sessions, including background
workers. Give the writer access to its private prefix. The view owner needs
the server file privileges required by the Iceberg writer.

Use an unused prefix for each view. Keep PostgreSQL as its sole writer.
Choose destination types the writer supports. For example, summing an
integer column produces a bigint.

```sql
CREATE TABLE events (day date, amount integer);
INSERT INTO events SELECT DATE '2026-01-01' + i % 30, i
FROM generate_series(1, 100000) i;

CREATE MATERIALIZED VIEW daily_totals USING vexec_parquet
  WITH (iceberg_create = 's3://warehouse/reports/daily_totals',
        iceberg_partition_by = 'day') AS
  SELECT day, sum(amount) AS total, count(*) AS n
  FROM events GROUP BY day WITH NO DATA;

SELECT vexec_matview.register_incremental('daily_totals', 'day');
ANALYZE events;
ANALYZE daily_totals;
SET vexec_matview.enabled = on;
EXPLAIN SELECT sum(amount) FROM events;

INSERT INTO events VALUES (DATE '2026-01-02', 12);
SELECT vexec_matview.refresh_incremental('daily_totals');
SELECT mv::regclass, provider, version, files_pruned, refreshed_at
FROM vexec_matview.destination_versions WHERE mv = 'daily_totals'::regclass;
```

Use an absolute server path in `iceberg_create` for local storage. Omit
`iceberg_partition_by` for an unpartitioned view. Partitioning by a key
with many distinct values can produce many small files.

Registration performs the first complete overwrite. Use
`vexec_matview.register('daily_totals')` instead for full refresh only.
For keyed updates the writer uses position deletes and replacement rows in
a single snapshot. It can skip files using inclusive key bounds and checks
the matching rows again. The return value is the inserted row count, or
-1 for a full rebuild. A deleted group can produce zero new rows.

For verified external sources use the existing `register_external`,
`refresh_external` or `register_external_incremental` and
`refresh_external_incremental` functions. The [external example](sql/iceberg_external.sql)
covers snapshot changes, keyed refresh and result differencing without a key.

## Publication and freshness

Registration, publication and maintenance require a superuser. Use writable
READ COMMITTED transactions for local refresh and maintenance. For a
tracked local source, choose one of the following full refresh methods.

```sql
REFRESH MATERIALIZED VIEW daily_totals;
REFRESH MATERIALIZED VIEW CONCURRENTLY daily_totals;
SELECT vexec_matview.refresh_destination('daily_totals');

-- Save the observed version in psql and require it at publication.
SELECT version AS expected FROM vexec_matview.destination_versions
WHERE mv = 'daily_totals'::regclass \gset
SELECT vexec_matview.refresh_destination('daily_totals', true, :'expected');
```

Load the module in every session issuing REFRESH. The utility hook routes
these commands through the extension's snapshot writer and handles the
change log directly. It bypasses the normal heap swap and its DDL event
triggers. `WITH NO DATA` is supported at creation only. Concurrent refresh
allows readers during the write and needs no unique index. It still locks
the source against writes. Competing concurrent writers and failed version
checks return SQLSTATE 40001. Recheck the generation before retrying.

Each successful write advances the metadata pointer and the registered
generation in the same PostgreSQL transaction. Rollback restores the previous
generation. Both planning and execution check freshness. A prepared plan
uses the original query if the destination version no longer matches.
Inspect `vexec_matview.status` for tracked local sources. The function
`vexec_matview.destination_matches('daily_totals')` checks destination
storage independently of source changes.

## Publish a copy to a REST catalog

Create a writable binding to an existing catalog table with matching column
names, types and order. Publish in a separate transaction after committing
the local refresh. For example, in psql with autocommit enabled and the
catalog settings already configured, run

```sql
CREATE TABLE published_daily(day date, total bigint, n bigint)
  USING vexec_parquet WITH (iceberg_table = 'reports.daily', iceberg_writable = true);
SELECT vexec_matview.publish_iceberg('daily_totals', 'published_daily');
```

This replaces the destination contents. The catalog commits the copy using
its own optimistic concurrency checks. The registered view remains the
source for query substitution. The two publications are independent.
Mixing a REST write with a PostgreSQL transaction ID is rejected. On a
catalog conflict (40001), reload and retry. On an unknown outcome (40003),
check the catalog before retrying. Local maintenance never deletes REST files.

## Compaction and cleanup

```sql
SELECT vexec_matview.compact_iceberg('daily_totals');
-- Opt in to retaining only the new snapshot.
SELECT vexec_matview.compact_iceberg('daily_totals', true);
-- After all external readers have released old snapshots
SELECT vexec_matview.cleanup_iceberg('daily_totals');
```

These commands take an exclusive maintenance lock that blocks readers.
Compaction repacks the current rows, including the effect of position
deletes, without consuming pending source changes. It can spill to temporary
storage above `work_mem`. The default retains history. Expiration requires a
private v2 table without additional refs or statistics files. It retires the
tracked files from prior generations.

Cleanup returns the number of retired objects scheduled for deletion at
commit. Aborting preserves the inventory and cancels scheduled deletions.
Deletion is best effort. Check server warnings for failures. The inventory
only includes files created by registered writes. Initialization files,
unknown objects and debris from a process crash require separate review.
Never share the prefix with another catalog. Account for external readers,
backups and replica lag before cleanup. Unregistering or dropping the view
removes tracking and leaves the files in storage.

## Costs and tests

EXPLAIN reports the chosen storage, planned snapshot ID, data file count,
compressed data bytes and remote file open cost. Counts describe the full
snapshot before any pruning. The table access method estimates pages and
rows. The planner adds `vexec_matview.iceberg_file_cost` per S3 data file
(default 1.0 in planner cost units). Set it to zero to disable this
surcharge. Local files incur no surcharge. Measure planning and execution
time together when tuning for a particular object store.

Run `test/vexec/run.sh matview` for the three configurations, local and
emulated S3 destinations, rollback, competing writers, and REST conflict
tests. The REST fixture deliberately rejects a commit and checks SQLSTATE
40001. To benchmark a fresh database and empty prefix, run

```sh
psql -v target_root=s3://warehouse/bench/run01 -v rows=1000000 \
     -f test/vexec/iceberg_bench.sql
```

The [benchmark](../../test/vexec/iceberg_bench.sql) shows both plans,
refresh timings and skipped files. It compares the incremental result with
the original grouping using EXCEPT ALL in both directions. Use a new prefix
for each run. The benchmark retains its tables for inspection.

One run with PostgreSQL 19.0, Arrow 26.0.0 and a loopback Moto S3 server
produced 1,000 groups in ten files from one million input rows.

| Query | Planning time | Execution time | psql elapsed time |
| --- | ---: | ---: | ---: |
| Source table | 0.04 ms | 14.69 ms | 15.29 ms |
| Iceberg view | 7.80 ms | 12.99 ms | 20.98 ms |

The keyed refresh replaced one group, skipped nine files and took 144 ms.
Full refresh rebuilt 1,000 groups in 280 ms. Planning overhead made the
view slower overall for this query. These single-run timings illustrate
the measurements to collect. Real S3 latency and cache state can change
the result.
