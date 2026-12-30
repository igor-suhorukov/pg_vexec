# Incremental maintenance on PostgreSQL 19

## Choosing indexes

From version 1.11, run the following after registering an incremental view
to see suggested B-tree indexes. The function returns SQL for review. To
execute the suggestions deliberately in psql, use `\gexec` in place of the
semicolon.

```sql
SELECT * FROM vexec_matview.index_advice('sales_daily');
```

For sparse changes PostgreSQL can use an index on the projected key to
find old heap rows and another on the source key to rebuild them.
A single day may cover many regions, so the suggestions never assume
uniqueness. Existing valid, unconditional B-trees with the key first
suppress the corresponding suggestion. Run ANALYZE after large loads.
Provider pruning and other storage methods keep their existing scan paths.

## Statement capture

From 1.12, new incremental registrations on heap inputs use separate
AFTER statement triggers for INSERT, UPDATE and DELETE. One log entry
per distinct key covers both sides of an update. The statement also
writes a barrier and a completion record. The deduplication step can
spill at `work_mem`. Existing registrations and non-heap inputs retain
row capture. To switch an existing heap registration, unregister and
register it again in one transaction. This rebuilds the view.

## Reports on unchanged keys

For statement-tracked heap inputs, the planner and executor can prove
that a report excludes every changed key. This works for direct integer
and date comparisons with constants, ranges and NULL tests in WHERE.
The global status still reports stale. Direct queries on the materialized
view still see its stored contents.

A prepared query repeats this check under the execution snapshot. An
overlapping key, incomplete capture, changed trigger, TRUNCATE or more
than 10,000 log records prevents this optimization.

## Combining a summary with its source

With substitution enabled, `SET vexec_matview.hybrid = on` also costs
a plan that reads untouched heap rows and computes the other keys from
the current source. The feature is off by default. It requires table
SELECT on both relations, statement tracking and at most 128 relevant
changed keys. A source index makes this especially useful for narrow
corrections. EXPLAIN shows both inputs under an Append when this plan wins.

The two branches partition the stored definition by its maintenance
key, including NULL. The report executes above their UNION ALL. A cached
plan can cover additional writes to those same keys. A newly overlapping
key outside the planned set sends execution back to the original query.
No report writes to the view or clears change records.

## Exact integer changes

From 1.13, new heap registrations with one grouping column and an
unfiltered COUNT(*), COUNT(x) and SUM(x) on the same smallint, integer
or bigint column can merge signed changes into the stored result.
The output may also include AVG(x), MIN(x), MAX(x) and COUNT(DISTINCT x).
The materialized view must be a heap owned by a superuser for this
optimization. Other owners and definitions use ordinary keyed refresh.

The log stores the net row and non-null counts, exact sum, and endpoints
of added and removed values. When a removal may have invalidated an
endpoint, refresh checks the current group's minimum or maximum. For
DISTINCT, capture retains one record per key and value. Refresh checks the
current multiplicity of each affected value to determine whether the first
copy arrived or the last disappeared. An index on (key, x) can help these
lookups. A NULL sum and average are preserved for all-NULL groups.
No maintenance columns are added to the materialized view.

## Fact tables and dimensions

For an inner join, pass the name of a directly projected integer or date
key from the first table to `register_incremental`. That table must occur
only once, the target must be a heap and the normal grouping restrictions
apply. For example, use a sales day to partition a daily regional report.

```sql
CREATE MATERIALIZED VIEW regional AS
SELECT f.sold, d.region, sum(f.amount) AS revenue
FROM sales f JOIN stores d ON f.store_id = d.id
GROUP BY f.sold, d.region WITH NO DATA;
SELECT vexec_matview.register_incremental('regional', 'sold');
```

Changes confined to sales rebuild just the affected days. A change to
stores triggers a full rebuild at the next incremental refresh, returning
-1. The refresh locks all inputs against writers in OID order.

## Immediate maintenance

Version 1.14 adds an explicit alternative for a heap view over one heap
table. It uses the same projected integer or date key rules.

```sql
SELECT vexec_matview.register_immediate('sales_daily','sold');
```

The writer maintains the summary in the same transaction. After each
completed statement the stored rows are available to direct readers in
that transaction. Concurrent writers serialize on the view until commit.
A rollback discards both changes. Writers must use READ COMMITTED.
Maintenance errors abort the statement. Prefer deferred registration for
bulk loads and heavily contended inputs.

TRUNCATE and oversized batches perform a complete result comparison.
REFRESH WITH NO DATA suspends publication until a normal full refresh.
A native refresh whose snapshot predates a committed maintenance operation
fails with SQLSTATE 40001. Retry in a new transaction. Unregister before
changing maintenance modes.

## Recreating registrations after a logical restore

From 1.15, save the output of this command before taking the dump.

```sh
psql -XAt -v ON_ERROR_STOP=1 -d reports -c 'SELECT * FROM vexec_matview.registration_commands()' > register.sql
```

Restore the tables, views, indexes, extensions and provider configuration
first. Review the exported SQL, then run it as a superuser with
`psql -X -v ON_ERROR_STOP=1 -d reports -f register.sql` in the restored
database. Each command creates a fresh registration and populates its
view. Do this before reopening writes. The commands carry no local OIDs,
file identities, change records or credentials. An external registration
without a usable range key uses the ordinary external API, which also
supports incremental output comparison.

## Upgrades

Install the new library and SQL files, restart sessions using the old
library (restart the server if preloaded), then run
`ALTER EXTENSION vexec_matview UPDATE;` in each database. Pending changes
survive this upgrade. Re-register old heap views to enable statement
capture and the new aggregate optimizations.

Choose a stored key. Virtual generated columns are unavailable in change
records. Upgrade marks older registrations on virtual keys stale and
their incremental refresh uses a full rebuild. Hybrid plans skip sources
with virtual columns.
