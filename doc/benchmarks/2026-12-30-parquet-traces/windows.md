# Time windows on Parquet traces

The count query in the [trace benchmark](README.md) selected 603,970 of
1,000,014 rows. Before this change the executor processed 169 batches.
Afterward, exact statistics supplied 553,764 rows from 11 groups. Only 26
batches from the two boundary groups needed evaluation. The grouped plan
node report still read its payload columns but skipped the timestamp
column in 195 of 208 batches.

## Query shape

Use the [same external table](setup.sql) and compare the original timestamp
columns with typed bounds. The examples use the measured capture's UTC
timestamps. Replace the bounds for a different capture.

```sql
SET vexec.mode = auto;
SET vexec.batch_format = arrow;
SET max_parallel_workers_per_gather = 0;

EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, COSTS OFF)
SELECT count(*)
FROM trace_spans
WHERE start_time >= timestamptz '2026-12-30 01:39:56.932356+00'
  AND end_time < timestamptz '2026-12-30 01:40:44.975652+00';

EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, COSTS OFF)
SELECT node_type, count(*), sum(ntuples)
FROM trace_spans
WHERE span_type = 6
  AND start_time >= timestamptz '2026-12-30 01:39:56.932356+00'
GROUP BY node_type ORDER BY node_type;
```

For counts, look for `Units From Statistics` and `Rows From Statistics`.
For the second query, look for `Filter Batches From Statistics`. A group
must have exact bounds and zero NULLs in the column being skipped.
If the query returns the timestamp, its original values are read.
Nontrivial expressions on the timestamp, generic prepared parameters,
or comparisons across timestamp types can prevent the shortcut.

## Measurements

These are incremental results on the same 21 files and the same
[PostgreSQL 19 build](README.md#measurements) as the earlier experiment.
The baselines already include vectorized nanosecond conversion and binary
comparisons. The `main` results compare `aef28c2` with `a222521`. The
`alternate` results compare `5ec454d` with `8b75689`. Both builds ran on
the CPU.

[measure.py](measure.py) ran 25 alternating pairs per query after warm-up
on CPU 13. Times are median execution milliseconds without planning.
A second run used CPU 12, swapped the server order and took 101 more
pairs. The [query results](window-queries.csv) include both runs. Every
result matched the PostgreSQL row executor.

| Build | Query | Pairs | Baseline | Candidate | Speedup |
|---|---|---:|---:|---:|---:|
| main | Time-window count | 25 | 14.301 | 2.181 | 6.56× |
| main | Plan node groups | 25 | 31.855 | 22.432 | 1.42× |
| main | Time-window count | 101 | 15.485 | 2.343 | 6.61× |
| main | Plan node groups | 101 | 29.374 | 21.700 | 1.35× |
| alternate | Time-window count | 25 | 16.348 | 2.583 | 6.33× |
| alternate | Plan node groups | 25 | 33.293 | 23.227 | 1.43× |
| alternate | Time-window count | 101 | 15.258 | 2.356 | 6.48× |
| alternate | Plan node groups | 101 | 32.182 | 23.729 | 1.36× |

The [database OID grouping control](window-control.csv) varied between
runs. For example, it was 5.34% slower by the median paired change on the
alternate build in the second run. To check whether the difference persisted,
we ran 50 more pairs twice on each of CPUs 10–15, reversing order on the
second pass. The median of those 12 paired changes was +1.00% on `main`
and +0.63% on `alternate`. This query has no timestamp filter.

### Changing the window width

[windows.py](windows.py) centers each range between the minimum start and
maximum end. It includes spans starting at or after the lower bound and
ending at or before the upper bound. This differs slightly from the first
query's exclusive upper bound and use of the maximum start time. The
percentages are fractions of elapsed time. The [measurements](window-widths.csv)
use 25 pairs on CPU 13. The final row is a special case in which the
bounds include the entire capture and no data pages are needed.

| Width | Spans | Groups counted in full | main before | main after | Speedup | alternate before | alternate after | Speedup |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1% | 10,055 | 0 | 3.525 | 2.590 | 1.36× | 3.126 | 2.441 | 1.28× |
| 10% | 101,434 | 1 | 3.760 | 2.112 | 1.78× | 4.329 | 2.407 | 1.80× |
| 30% | 302,470 | 5 | 8.970 | 2.551 | 3.52× | 9.230 | 2.495 | 3.70× |
| 60% | 603,970 | 11 | 17.146 | 2.521 | 6.80× | 16.822 | 2.722 | 6.18× |
| 90% | 904,703 | 17 | 21.614 | 2.422 | 8.92× | 22.325 | 2.361 | 9.46× |
| 100% | 1,000,014 | 21 | 21.423 | 0.111 | 193.00× | 31.877 | 0.169 | 188.62× |

A narrow window that intersects only partial groups leaves few opportunities
for metadata counts. Files with tightly clustered times and little overlap
between row groups allow more groups to be discarded or counted in full.

### Repeating the measurements

Use the two databases from the [trace setup](README.md#repeating-the-comparison)
with the same fixed directory visible to both servers. Run these commands
from the directory containing this report. CPU pinning is optional.

```sh
export PGUSER=postgres PGDATABASE=bench
python3 measure.py /tmp/before /tmp/after --pairs 25 > queries.csv
python3 windows.py /tmp/before /tmp/after --pairs 25 > widths.csv
python3 measure.py /tmp/after /tmp/before --pairs 101 > reversed.csv
```

Round −1 warms the servers. Arm 0 is the first server on the command line,
so the candidate is arm 0 in the last command. The published summaries
always use the original baseline as the denominator for percentage changes.
Positive changes mean longer execution.

## Regression checks

All 64 executor tests passed on `main` and all 62 on `alternate`.
Both builds passed the 23 Parquet tests, five isolation tests,
12 metamorphic checks and the client checks. The new tests exercise
negative fractional microseconds, NULLs, partially covered groups,
generic plan parameters, and timestamps also used in the output.

An additional comparison checked 804 queries in both batch formats on
both builds against row execution. It included residual expressions,
subqueries, NULLs and mixed bounds. Ten further queries on the full
capture each launched three parallel workers in each build and format.
All answers matched.

### PostgreSQL and PostGIS

The [PostgreSQL 19 and PostGIS 3.7.0 tests](README.md#regression-checks)
used the same paired drivers as the previous comparison. On each build
all 243 PostgreSQL and 139 PostGIS test outputs matched the baseline.
Both passed the upstream schedules in `off`. In `auto` and `force`
the baseline and candidate had identical pre-existing differences from
upstream expected output, respectively 31 and 86 on PostgreSQL and
3 and 10 on PostGIS.

These are median paired changes in PostgreSQL schedule wall time or
PostGIS database active time across [four pairs per cell](window-suites.csv).
The host was shared. PostGIS times varied even with vector execution
disabled. Four additional simultaneous pairs in each enabled mode swapped
the baseline and candidate between CPUs 10 and 11 after each pair.

| Build | Suite | off | auto | force |
|---|---|---:|---:|---:|
| main | PostgreSQL | −1.99% | −2.83% | −1.71% |
| main | PostGIS | +4.17% | +1.53% | −10.38% |
| main | PostGIS simultaneous | — | +0.35% | +0.74% |
| alternate | PostgreSQL | −0.25% | −1.16% | +0.82% |
| alternate | PostGIS | +2.07% | −3.29% | −1.03% |
| alternate | PostGIS simultaneous | — | +0.32% | −0.19% |

### ClickBench 10M

The [same ClickBench driver and Parquet file](README.md#clickbench)
ran 43 queries in `auto` and `force` on both builds. The [172 comparisons](window-clickbench.csv)
matched on answers and plan shapes. Each total sums the per-query
execution medians in milliseconds over seven alternating pairs after
warm-up. The last column is the median change in [paired round totals](window-rounds.csv).

| Build | Mode | Baseline | Candidate | Change | Median paired change |
|---|---|---:|---:|---:|---:|
| main | auto | 2278.086 | 2308.617 | +1.34% | −0.49% |
| main | force | 2296.534 | 2280.139 | −0.71% | +0.01% |
| alternate | auto | 2413.418 | 2437.262 | +0.99% | −0.11% |
| alternate | force | 2478.909 | 2475.453 | −0.14% | −0.33% |

For each baseline above 1 ms, an increase of more than 5% in either
the execution median or the median paired change triggered 19 more
pairs. Of 37 cases, four still exceeded that threshold on one measure.
These ran for another 51 pairs with the server order reversed. The final
paired changes were −1.52% for Q5 on `main` in `auto`, +1.45% for Q3 on
`main` in `force`, and −2.89% and +0.02% for Q20 and Q27 on
`alternate` in `auto`. The CSV retains all three sets of measurements.

The count and plan node improvements persisted across both trace runs.
Small timing differences on unrelated workloads varied with load, query
order and CPU choice. These runs cannot rule out small regressions.
