# Binary lengths, ID lookups and grouping on Parquet traces

On [the same capture](README.md#repeating-the-comparison) of 1,000,014 spans in
21 Parquet files, the sum of two ID lengths took 0.056 ms on a warm scan.
The executor answered the query from all 21 row groups without reading
a data batch. The previous build took 11.839 ms.

## Query times

We compared `33a0b0f` with `587282e` on PostgreSQL 19.0 (`REL_19_STABLE`
at `29552d60514`), Arrow C++ 26.0.0 and an AMD Ryzen 9 9955HX3D.
The [driver](measure.py) used `vexec.mode = auto`, Arrow batches, 64 MB
of work memory, no parallel workers and JIT off. Each server used the
same files and a copy of the same database. Each query's results matched
the row executor before timing.

These are median execution times in milliseconds across 51 alternating
pairs after warm-up on CPU 13. They exclude planning, client transfer
and initial footer reads. The last column shows the speedup in 51 more
pairs on CPU 12 with the server order reversed.
[Both runs](batch-queries.csv) include controls without binary IDs or
small grouping keys.

| Query | Before | After | Speedup | Reversed |
|---|---:|---:|---:|---:|
| Sum two ID lengths | 11.839 | 0.056 | 211.41× | 214.28× |
| Count by span type | 6.151 | 2.643 | 2.33× | 2.33× |
| Group plan nodes in a time range | 17.693 | 13.163 | 1.34× | 1.35× |
| Count matches for one span ID | 4.546 | 3.714 | 1.22× | 1.23× |
| Count in a time window | 1.830 | 1.813 | 1.01× | 1.01× |
| Count by database OID | 2.050 | 2.041 | 1.00× | 1.00× |
| Sum node row counts | 3.321 | 3.322 | 1.00× | 1.00× |

To repeat, use the [two-server setup](README.md#repeating-the-comparison).
Pin both servers to the same CPU for each run before starting the driver.

```sh
python3 measure.py /tmp/before /tmp/after --pairs 51 > first.csv
python3 measure.py /tmp/after /tmp/before --pairs 51 > reversed.csv
```

## What to look for in a plan

Run `EXPLAIN (ANALYZE, VERBOSE, TIMING OFF)` on the queries in
[measure.py](measure.py). The path depends on the SQL expression,
physical schema and distribution of values.

* For `sum(octet_length(span_id)), sum(length(parent_span_id))`, the
  Parquet source multiplies each fixed width by its non-null count.
  Check `Rows From Statistics` and `Batches`. A group with unknown
  null counts or variable-width binary data still goes through the reader.
  The shortcut needs both modules rebuilt with the updated source contract.
* For `span_id = decode('0102030405060708','hex')`, use an eight-byte
  constant. On flat columns with offsets, the equality kernel checks
  the length before comparing the bytes and collects up to 64 results
  per bitmap word. It also handles inequality and reversed operands.
* For `SELECT span_type, count(*) FROM trace_spans GROUP BY 1`, the
  five groups fitted in a small array. `Count Histogram Rows` was 995,918.
  A dense batch can update existing counters once per key. A new key
  sends the batch back to ordinary grouping before any count changes.
* The plan node report grouped 320,462 selected rows by two interleaved
  names. The executor resolved each name once per batch and reused its
  group, preserving row order for the floating-point sum.
  `Batches Keyed by Columns` was 207 of 208. This path handles up to
  four existing groups on one flat text or binary key with offsets.

## Correctness and regression checks

All 64 executor tests, 12 metamorphic cases, client checks, 23 Parquet
tests and five isolation tests passed. The added cases cover mixed
binary widths, missing statistics, all-null groups, NOT NULL errors,
sparse selections, partial bitmap words, new groups and filtered counts.
A separate comparison of 105 queries in both batch formats at 1,024,
2,048 and 4,096 rows per batch matched row execution in all 630 cases.
Thirteen queries on the capture matched in both formats with three
parallel workers each.

### PostgreSQL and PostGIS

We used the [same schedule drivers](README.md#regression-checks) and
compared the outputs of both builds. The 243 PostgreSQL and 139 PostGIS
3.7.0 tests matched their respective baselines. Both builds passed the
upstream suites in `off`. Both had the same pre-existing differences
from upstream expectations in `auto` and `force`, respectively 31 and
86 for PostgreSQL and 3 and 10 for PostGIS.

The table gives the median percentage change across
[four pairs per mode](batch-schedules.csv). Positive values mean longer
execution. PostgreSQL uses schedule wall time and PostGIS uses database
active time. PostGIS also ran simultaneously on CPUs 10 and 11, swapping
servers between pairs to check the effect of changing load.

| Suite | off | auto | force |
|---|---:|---:|---:|
| PostgreSQL | +1.17% | −1.49% | −2.57% |
| PostGIS | −2.23% | +4.31% | −0.78% |
| PostGIS simultaneous | — | −0.17% | +0.11% |

### ClickBench 10M

We ran all 43 queries on the [same Parquet file](README.md#clickbench)
in both modes with 16 parallel workers available. Each run used seven
alternating pairs after warm-up. The second full run reversed the server
order. [Per-query results](batch-clickbench.csv) include execution medians
in milliseconds and paired changes. The totals below sum those medians.
The final column compares [paired round totals](batch-rounds.csv).

| Run | Mode | Baseline ms | Candidate ms | Change | Median paired change |
|---|---|---:|---:|---:|---:|
| main | auto | 2236.483 | 2227.374 | −0.41% | −0.54% |
| main | force | 2272.639 | 2300.023 | +1.20% | +0.47% |
| confirm | auto | 2339.074 | 2366.358 | +1.17% | +1.27% |
| confirm | force | 2344.703 | 2350.445 | +0.24% | −0.23% |

Both full runs matched on answers and plan shapes in both modes.
Pooling the 14 full-run pairs per mode before taking per-query medians
gave totals of 2273.070 and 2265.189 ms in `auto` (−0.35%), and 2291.949
and 2302.608 ms in `force` (+0.47%). The median changes in paired round
totals were +0.64% and +0.23% respectively.

For queries with baseline medians above 1 ms, an increase above 5% in
either the execution median or the median paired change triggered extra
measurements. Twenty cases from the first pass ran for 19 more pairs
(`retest-main`). Combining the two full runs with those repeats flagged
five cases. These ran for 31 additional pairs with server order reversed
(`followup`). Their median paired changes ranged from −1.79% to +2.66%.
No case above 1 ms exceeded the threshold after pooling all its samples.
The extra samples are excluded from the full-run totals.

The shared host showed timing variation across runs. These measurements
show no sustained large slowdown in the tested workload and cannot rule
out smaller changes.
