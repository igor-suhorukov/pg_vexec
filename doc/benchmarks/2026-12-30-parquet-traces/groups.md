# Grouping repeated integer and text keys in Parquet

This comparison uses [the same capture](README.md#repeating-the-comparison)
of 1,000,014 spans across 21 files. Each row group has one database ID.
A few names recur across many rows, and most rows have no plan node type.
The size of the improvement depends on how often those patterns occur.

## Query results

We compared `cf5e5f1` with `3323708` on PostgreSQL 19.0
(`REL_19_STABLE` at `29552d60514`), Arrow C++ 26.0.0 and an AMD Ryzen 9
9955HX3D. Both servers used a copy of the same database and read the
same files. The [driver](measure.py) checked each answer against row
execution, warmed both servers and alternated which server ran first.
It used `vexec.mode = auto`, Arrow batches, 64 MB of work memory, JIT off
and no parallel workers.

The table shows median execution time in milliseconds for 51 pairs on
CPU 13. The final column gives the speedup for 51 more pairs on CPU 15
with the server arguments reversed. Planning and client transfer are
excluded. We also ran the same comparisons during regression tests.
[All timings](group-queries.csv) distinguish those runs from the separate
measurements below.

| Query | Before | After | Speedup | Reversed |
|---|---:|---:|---:|---:|
| Count by name | 29.577 | 4.440 | 6.66× | 6.82× |
| Count by database ID | 2.195 | 0.311 | 7.06× | 7.20× |
| Count by node type | 18.581 | 8.077 | 2.30× | 2.32× |
| Node report in a time window | 13.962 | 11.176 | 1.25× | 1.27× |
| Node report without a time filter | 16.132 | 12.523 | 1.29× | 1.31× |
| Count by span type | 3.803 | 3.945 | 0.96× | 0.99× |
| Sum node row counts | 3.470 | 3.490 | 0.99× | 1.01× |
| Count matches for one span ID | 4.316 | 4.000 | 1.08× | 1.04× |
| Count in a time window | 1.762 | 1.764 | 1.00× | 1.04× |
| Sum two ID lengths | 0.019 | 0.019 | 1.00× | 1.00× |

Counts by span type took slightly longer in both 51-pair runs. In a
separate 151-pair check per CPU, median paired changes were −0.52% on
CPU 13 and +0.50% on CPU 15. With `vexec_parquet.enable_pruning = off`
the changes were −0.11% and +0.70%. With `vexec.enable_one_key_batches = off`
they were −1.11% and +0.26%. The smaller samples' slowdown did not
persist in this check.

To repeat the measurements, follow the [two-server setup](README.md#repeating-the-comparison).
Pin both servers to the same CPU for each run.

```sh
python3 measure.py /tmp/before /tmp/after --pairs 51 --groups > first.csv
python3 measure.py /tmp/after /tmp/before --pairs 51 --groups > reversed.csv
```

## When the optimizations apply

* For `SELECT database_oid, count(*) FROM trace_spans GROUP BY 1`, the
  source can return one integer per batch if both bounds are exact and
  equal, the null count is zero and the SQL type covers the file type.
  A direct hash grouping key can reuse the same group for the batch.
  This capture used `Batches of One Key` for 258 of 259 batches.
  Mixed values, missing statistics and nullable groups keep the reader.
  Sums and arithmetic expressions also keep the ordinary column layout.
* For `SELECT name, count(*) FROM trace_spans GROUP BY 1`, the scan
  accepts a dictionary of strings backed by Arrow offsets when the
  executor can keep the source layout. This applies to view requests
  on files whose row groups average at most 65,536 rows. The reader
  checks dictionary sizes and page encodings. A new code or dictionary
  falls back to regular grouping before any aggregate state changes.
  NULL has its own slot.
* In the time-filtered node report, the scan loads names and row counts
  after applying both filters. It can read the whole payload when at least
  a quarter of a batch survives, the group has at most 65,536 rows and
  the compressed payload averages at most one byte per row. Selected
  pages and partial groups keep their range reads. The plan showed 208
  batches with dictionaries, 34 dictionary group probes and 320,428 cache
  hits. The sum still processes rows in their original order.

Use `EXPLAIN (ANALYZE, VERBOSE, TIMING OFF)` to inspect those counters.
Rebuild both `vexec` and `vexec_parquet` to use the new source flags.

## Regression checks

The executor suite passed all 64 tests, 12 metamorphic cases and the
client checks. Each of the three code commits passed 23 Parquet and five
isolation tests separately. Tests include changing codes, missing
statistics, nullable groups, unsigned values, partial batches and disabled
optimizations. A further 720 grouping comparisons checked mixed files,
six integer mappings, dictionary and plain pages, several filter
densities and both batch formats against row execution. Another 630
comparisons and 13 queries per format with three parallel workers
also matched.

### PostgreSQL and PostGIS

The [schedule drivers](README.md#regression-checks) compared all 243
PostgreSQL and 139 PostGIS 3.7.0 tests. Outputs matched the baseline
in every mode. Both builds passed upstream expectations in `off`.
The same upstream differences remained in both builds in `auto` and
`force`, respectively 31 and 86 for PostgreSQL and 3 and 10 for PostGIS.

Each cell shows the median percentage change over [four measured
pairs](group-schedules.csv). Positive values mean longer times. PostgreSQL
uses schedule wall time and PostGIS uses database active time.

| Suite | off | auto | force |
|---|---:|---:|---:|
| PostgreSQL | +0.49% | −0.28% | −4.06% |
| PostGIS | −18.71% | −1.86% | +6.25% |
| PostGIS simultaneous | — | −1.00% | +0.67% |
| PostGIS separate repeat | — | — | −6.64% |

The first PostGIS `force` run partly overlapped with ClickBench. We also compared
the two servers simultaneously on CPUs 10 and 14, swapping cores between
pairs, and repeated the `force` schedule on one core after the other
benchmarks finished. Even the first `off` comparison varied substantially
with load. Neither upstream suite loads the Parquet module.

### ClickBench 10M

We ran all [43 queries on 10 million rows](README.md#clickbench) twice
per mode. Each run included seven alternating pairs after warm-up.
The second run reversed server order. Answers and plan shapes matched
for all queries. The table sums [per-query medians](group-clickbench.csv)
in milliseconds and shows the median change in [paired totals](group-rounds.csv).

| Run | Mode | Before | After | Change | Paired change |
|---|---|---:|---:|---:|---:|
| main | auto | 2536.397 | 2563.835 | +1.08% | +0.25% |
| confirm | auto | 2673.562 | 2636.404 | −1.39% | −1.60% |
| main | force | 2596.353 | 2589.681 | −0.26% | −0.59% |
| confirm | force | 2672.081 | 2676.110 | +0.15% | −0.44% |

Pooling the 14 pairs before taking per-query medians gave totals of
2602.298 and 2606.870 ms in `auto` (+0.18%) and
2635.652 and 2624.937 ms in `force` (−0.41%).

An early implementation also returned constant vectors to plain
aggregates. That slowed Q30, which sums 90 expressions over one column.
The executor now requests a constant only for direct grouped counts.
In 51 additional pairs per mode, Q30 took
6.141 and 6.155 ms in `auto` and
6.445 and 6.267 ms in `force` (baseline and candidate).

We repeated queries taking over 1 ms when either the median time or
the median paired change increased more than 5%. Nineteen query and
mode combinations received 19 extra pairs after the first run. Five
received another 51 reversed pairs. After the second run, six cases
received 31 more pairs. Two still crossed the threshold when we pooled
the results. A final 51 pairs gave paired changes of +0.35% for Q25
in `auto` and −3.99% for Q20 in `force`. No case above 1 ms exceeded
5% on either measure when pooling all the samples. Only the two full
runs contribute to the totals above.

These measurements are from a shared machine. They can detect large,
repeated slowdowns more reliably than small changes.
