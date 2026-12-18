# NYC taxi benchmark on PostgreSQL, DuckDB and ClickHouse

The four-query NYC taxi workload ran on all **41,169,720** records in the
twelve local yellow-taxi Parquet files for 2024. With pg_vexec enabled, the
sum of median query times fell from 11.637 s to 2.114 s on PostgreSQL heaps
(**5.51×**) and from 21.387 s to 0.569 s on the original Parquet files
(**37.56×**).

DuckDB completed the same-answer Parquet workload in 0.278 s and
ClickHouse Local in 0.432 s. PostgreSQL with pg_vexec and `vexec_parquet`
was faster than ClickHouse Local on the first two queries.

## Native storage

Times in milliseconds. Each query has one warmup and five measured
executions. The total sums the individual query medians.

| Query | PG off (heap) | PG auto (heap) | Off / auto | DuckDB | ClickHouse MergeTree |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q1 Cab type, count | 535.2 | 537.8 | 1.00× | 11.5 | 53.5 |
| Q2 Passenger count, average total amount | 480.8 | 478.5 | 1.00× | 31.0 | 122.9 |
| Q3 Passenger count, pickup year, count | 5,071.4 | 522.3 | 9.71× | 50.2 | 142.4 |
| Q4 Passenger count, pickup year, rounded distance, count and sort | 5,549.9 | 575.0 | 9.65× | 132.6 | 187.8 |
| **Total** | **11,637.2** | **2,113.6** | **5.51×** | **225.3** | **506.5** |
| Sum of best times | 11,565.6 | 2,033.8 | 5.69× | 201.7 | 457.3 |

All engines ingested the 19 original columns plus a physical `cab_type`
column. PostgreSQL used an unlogged heap with no indexes, DuckDB its
persistent table format, and ClickHouse used a MergeTree ordered by pickup
timestamp, optimized to merge its parts before queries.

## Direct Parquet

All engines read the same 693,001,713 bytes (660.9 MiB) of input data.
PostgreSQL uses the read-only `vexec_parquet` table access method,
DuckDB uses `read_parquet`, and ClickHouse Local uses `file(..., Parquet)`.
A view supplies the cab type.

| Query | PG off | PG auto | Off / auto | DuckDB | ClickHouse Local |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q1 Cab type, count | 773.7 | 12.3 | 63.04× | 7.5 | 54.4 |
| Q2 Passenger count, average total amount | 844.9 | 55.3 | 15.27× | 37.0 | 92.8 |
| Q3 Passenger count, pickup year, count | 9,618.2 | 158.8 | 60.57× | 85.7 | 125.5 |
| Q4 Passenger count, pickup year, rounded distance, count and sort | 10,150.2 | 343.0 | 29.59× | 111.9 | 159.6 |
| **Total** | **21,387.0** | **569.4** | **37.56×** | **242.1** | **432.2** |
| Sum of best times | 21,299.4 | 554.9 | 38.38× | 202.9 | 390.7 |

## Result checks and rounding

The workload comes from Mark Litwintschik's
[DuckDB benchmark](https://tech.marksblogg.com/duckdb-1b-taxi-rides.html)
and [ClickHouse benchmark](https://tech.marksblogg.com/billion-nyc-taxi-clickhouse.html).
The local data consists exclusively of yellow taxis, so Q1 has one group.
The files contain 4,091,232 rows with NULL passenger count. All NULLs and
out-of-year timestamps are preserved. The minimum and maximum pickup
timestamps are 2002-12-31 16:46:07 and 2026-06-26 23:53:12.

Q1 and Q3 produced identical counts across all engines, formats, and
modes. Q2 returned 11 groups, with a maximum absolute average difference
of 1.75e-11. PostgreSQL and ClickHouse produced exactly the same 2,048
Q4 groups and counts. Q4's ordering by year and descending count was
also checked.

For the original Q4, DuckDB's floating-point `round` rounds ties away
from zero, whereas PostgreSQL and ClickHouse round them to even.
This changes 414 group counts and redistributes 661,521 trips, with
2,049 groups in DuckDB. We ran a further six repetitions on each
DuckDB storage format using `round_even(trip_distance, 0)`. Both returned
the same 2,048 groups and counts as PostgreSQL and ClickHouse on every run.

| DuckDB with matching Q4 rounding | Native | Direct Parquet |
| --- | ---: | ---: |
| Q4 median | 163.7 ms | 147.7 ms |
| Q4 best | 106.2 ms | 127.4 ms |
| Four-query total (sum of medians) | 256.4 ms | 277.9 ms |
| Four-query total (sum of best times) | 183.8 ms | 227.8 ms |

With this aligned rounding, PostgreSQL auto on Parquet took 1.32×
the ClickHouse time and 2.05× the DuckDB time for the four-query total.
All 192 executions with equivalent semantics agreed within the stated
floating-point tolerance, including warmups.

## PostgreSQL execution plans

Each query ran once more with `EXPLAIN (ANALYZE, TIMING OFF, BUFFERS, FORMAT JSON)`
after the timed repetitions. The plans confirm that both modes launched
15 parallel workers for Q1 and Q2. For Q3 and Q4, `off` chose serial
hash aggregation over a sequential scan in both storage formats.
`auto` used 15 workers with `VecAgg` and `VecRepartition`, plus a
`Gather` or `Gather Merge`.

The heap plans for Q3 and Q4 used a PostgreSQL sequential scan feeding
the vectorized aggregates. The direct Parquet plans used `VecScan`
for all four queries, and Q4 used `VecSort`. Q1's Parquet `VecScan`
projected zero data columns because the cab type is a constant for
these files.

Speedup includes the different parallel plans selected by each mode
within the same worker limit.

## Test environment

- AMD Ryzen 9 9955HX3D, 16 physical cores, 32 hardware threads and
  59 GiB host RAM. All engines ran in network-isolated local containers
  pinned to CPUs 0–15 (one hardware thread per core), with 32 GiB memory
  and 6 GiB shared-memory limits. Queries ran sequentially across engines.
- PostgreSQL 19.0 at `5c839a2a08b9b87a349be97371fac6c5a2873b10`,
  pg_vexec rebuilt from `9c1bdf812d22704fb8e29ae30468bee29468689d`,
  extensions vexec 1.5 and vexec_parquet 1.2, Arrow 26.0.0.
  Settings included 4 GiB shared buffers, 128 MiB work_mem,
  15 workers per Gather, 16 parallel workers overall, JIT off and UTC.
  Both the heap and external table were analyzed. The heap was vacuumed
  and frozen before measurement.
- DuckDB 1.5.5 with 16 threads, a 24 GB memory limit and UTC, and
  ClickHouse Local 26.9.13.15 with max_threads=16, a 24 GiB query
  memory limit and the query result cache disabled.
- The PostgreSQL client timer (`psql \timing`), DuckDB's Python
  execute-and-fetch timer and ClickHouse's JSON query statistics were
  used. Each measured statement used a new local client invocation
  and a warm filesystem cache. Client/process startup, bulk loading,
  and plan capture were excluded. Query order across configurations
  was rotated and reversed between repetitions. The host was shared.
- Native stored sizes were 7,361,503,232 bytes for the PostgreSQL heap
  and auxiliary forks, 1,152,921,600 bytes for the DuckDB database file
  and 784,888,311 bytes for the active ClickHouse MergeTree parts.

The source articles used a historical 1.1-billion-ride dataset.
These results use the supplied twelve monthly files and local engines.

## Reproduction and raw data

The [measurement archive](measurements.zip) includes every timed SQL
statement and result row, the 16 PostgreSQL plans, all individual
timings, median/min/max CSV, input SHA-256 hashes and the loader and
benchmark scripts. Run `bash reproduce.sh /path/to/pg_accel` from an
extracted copy with the same local Docker images and `tripdata`
directory. The script creates disposable containers and saves results
in a fresh output directory.
