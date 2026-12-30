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
