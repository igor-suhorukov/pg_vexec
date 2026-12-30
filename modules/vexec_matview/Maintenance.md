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
