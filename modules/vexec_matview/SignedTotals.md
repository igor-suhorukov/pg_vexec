# Exact integer deltas in vexec_matview 1.9

Use `signed_totals(value, direction)` to fold old and new rows in one pass.
The value has type `bigint` and can be NULL. Pass the integer `-1` for
a removed contribution or `1` for an added contribution. Each group
produces an `int_totals` record with its change in non-NULL count (`n`)
and its exact change in sum (`total`, a PostgreSQL numeric).

```sql
WITH changes(x, direction) AS (VALUES (8,-1), (13,1), (NULL,1)),
delta AS (
    SELECT vexec_matview.signed_totals(x,direction) AS d FROM changes
),
updated AS (
    SELECT vexec_matview.merge_totals(
        ROW(2,20)::vexec_matview.int_totals, d) AS s
    FROM delta
)
SELECT (s).n AS count_x,
       CASE WHEN (s).n > 0 THEN (s).total END AS sum_x,
       (s).total / nullif((s).n,0) AS avg_x
FROM updated;
```

The example returns a count of 2, sum of 25 and mean of 12.5. An UPDATE
can change the sum even if its net count is zero. The empty delta is
`(0,0)`. A maintenance adapter must retain a separate count of group
rows when NULL values are possible. Deleting the last row removes a
group, whereas a scalar aggregate over empty input still produces one row.

The transition uses PostgreSQL's 128-bit integer helpers and supports
partial aggregation in parallel workers. It widens before subtracting
the smallest signed bigint. The merge step operates on exact SQL values.
Apply each batch only once, in the transaction that changes the input.
For DISTINCT, maintain multiplicities or recompute the affected groups.
Subtraction alone cannot tell whether a duplicate was the last copy.
