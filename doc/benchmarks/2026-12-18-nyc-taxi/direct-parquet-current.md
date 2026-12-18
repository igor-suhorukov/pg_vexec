# NYC Taxi direct Parquet, current pg_vexec build

All four taxi queries ran on the twelve original 2024 yellow-taxi
Parquet files, containing 41,169,720 rows (660.9 MiB). On pg_vexec
`c432177`, the total fell from **21.125 s** in off mode to
**0.213 s** in auto mode, a **99.07×** speedup. ClickHouse Local
completed the workload in **0.384 s** (1.80× pg_vexec's auto time).

Times are in milliseconds, with one warmup and five measured
executions of each query per engine and mode. The total sums the
unrounded per-query medians.

| Query | PG off (ms) | PG auto (ms) | Off / auto | ClickHouse Local (ms) |
| --- | ---: | ---: | ---: | ---: |
| Q1 Cab type, count | 746.660 | 10.766 | 69.35× | 49.982 |
| Q2 Passenger count, average total amount | 856.116 | 52.755 | 16.23× | 85.125 |
| Q3 Passenger count, pickup year, count | 9,385.351 | 66.184 | 141.81× | 112.892 |
| Q4 Passenger count, pickup year, rounded distance, count and sort | 10,136.420 | 83.533 | 121.35× | 136.184 |
| **Total** | **21,124.547** | **213.238** | **99.07×** | **384.183** |

All 72 query results, including warmups, agreed on groups and counts.
Q2's averages agreed within a relative and absolute tolerance of
`1e-10`. Q3 returned 23 groups and Q4 returned 2,048 groups.

The benchmark used PostgreSQL 19.0 with assertions enabled, pg_vexec
commit `c432177fd72a5bf5403b015e12fd4c630a7c4f63`, and ClickHouse
Local 26.9.13.15. Both containers were restricted to the same 16
physical cores (0–15) on the AMD Ryzen 9 9955HX3D and 32 GiB memory.
PostgreSQL used the read-only `vexec_parquet` access method,
`work_mem=128MB`, `shared_buffers=4GB` and 15 parallel workers per
Gather. ClickHouse Local used `file(..., Parquet)` and 16 threads.
The off and auto plans both launched 15 workers for Q1 and Q2.
Q3 and Q4 were serial in off mode and launched 15 workers in auto.

The [measurement archive](direct-parquet-current-measurements.zip)
contains SQL, all timings and result rows, eight PostgreSQL execution
plans, input checksums, and validation scripts. The
[original benchmark](README.md) contains the earlier heap, DuckDB
and ClickHouse comparisons. The [optimization report](further-implementation.md)
contains the paired release and regression measurements for the
latest two commits.
