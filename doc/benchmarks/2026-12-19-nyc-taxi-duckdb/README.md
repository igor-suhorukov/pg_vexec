# NYC Taxi on PostgreSQL with DuckDB 2.0.1 storage

All four queries ran on **41,169,720 trips** from the twelve 2024 yellow
taxi files. PostgreSQL executed the SQL in every run. The DuckDB columns
below refer to tables stored with [vexec_duckdb](../../../modules/vexec_duckdb/README.md).

Using the [original taxi settings](../2026-12-18-nyc-taxi/direct-parquet-current.md),
the four-query total on DuckDB fell from **14.552 s** with vexec off to
**335.130 ms** with vexec auto, a **43.42×** speedup. Direct Parquet
finished in **228.343 ms** in the same run. The ranking changed with
15 persistent vexec workers. DuckDB then took **139.946 ms**, 27.3% less
time than Parquet's **192.391 ms**.

## Original settings

Times are median client milliseconds. Each query and configuration had one
warmup and five measured executions, each in a fresh local psql session.
Totals sum the four medians. PostgreSQL started parallel workers on demand
with `vexec.pool_workers = 0`.

| Query | DuckDB off | DuckDB auto | Off / auto | Parquet auto |
| --- | ---: | ---: | ---: | ---: |
| Q1 Count by cab type | 464.799 | 71.864 | 6.47× | 12.540 |
| Q2 Average total amount by passenger count | 461.478 | 83.846 | 5.50× | 58.293 |
| Q3 Count by passenger count and pickup year | 6,538.021 | 84.206 | 77.64× | 71.715 |
| Q4 Add rounded distance to Q3 and sort | 7,087.813 | 95.214 | 74.44× | 85.795 |
| **Total** | **14,552.111** | **335.130** | **43.42×** | **228.343** |

The auto plans used VecScan and VecAgg with 15 workers on both tables for
all four queries. In off mode Q1 and Q2 launched 15 workers, while Q3
and Q4 ran serially. Those plan choices contribute to the speedups.

Q1 accounts for 56% of the gap between the auto totals. As in the
[original native-storage workload](../2026-12-18-nyc-taxi/README.md),
DuckDB stores `cab_type` as a physical text column. The Parquet view supplies
the constant `'yellow'`, so the Q1 Parquet scan projects zero columns.

## Reusing workers

For this separate comparison the server restarted with
`vexec.pool_workers = 15`. All 15 workers were present before warmup.
The client still opened a fresh connection per query. Each worker can
retain its last read-only DuckDB handle across queries. The four-query
total decreased by 58.2% on DuckDB with worker reuse.

| Query | DuckDB auto (ms) | Parquet auto (ms) |
| --- | ---: | ---: |
| Q1 | 26.006 | 6.102 |
| Q2 | 35.052 | 45.211 |
| Q3 | 37.804 | 60.715 |
| Q4 | 41.084 | 80.363 |
| **Total** | **139.946** | **192.391** |

## Input and validation

The input SHA-256 hashes match the archived Parquet run. The serial
vectorized INSERT loaded all 19 source columns and `cab_type` in 20.279 s.
The single DuckDB file occupied 1,049,112,576 bytes, 51.4% more than the
693,001,713 bytes of input Parquet. Both tables were analyzed. The data
retained 4,091,232 NULL passenger counts and pickup timestamps from
2002-12-31 16:46:07 through 2026-06-26 23:53:12.

All 120 results including warmups matched the archived PostgreSQL Parquet
off answers. The checks covered exact keys, counts and Q4 ordering by year
and descending count. Q1 through Q4 returned 1, 11, 23 and 2,048 groups.
Q2 used absolute and relative tolerances of `1e-10`. The maximum absolute
difference was `8.866e-12`. After timing, serial binary COPY exports with
vexec off produced identical SHA-256 hashes for all 20 columns and all
41,169,720 rows. The hashes are in `exports.sha256` in the archive.

## Environment and reproduction

The first setup attempt exposed a failed PostgreSQL assertion while
`ANALYZE` sorted its sample by tuple ID. The measured build uses pg_accel
`83d143b` plus the included `analyze.patch`, which preserves the tuple ID
and table OID when copying virtual slots to heap tuples. A fresh cluster
passed the DuckDB regression and isolation tests, including the new
correlation check, before timing started.

PostgreSQL 19.0 with assertions enabled, Arrow 26.0.0 and DuckDB 2.0.1
ran in a network-isolated container on an AMD Ryzen 9 9955HX3D pinned to
CPUs 0–15, with 32 GiB RAM and 6 GiB shared memory. Both runs used
`shared_buffers=4GB`, `work_mem=128MB`, 15 workers per Gather,
16 parallel workers overall, `vexec.batch_format=postgres`, JIT off and UTC.
The sessions ran sequentially, varying configuration order between
repetitions. The psql timer excludes connection startup, setup, loading
and separate EXPLAIN ANALYZE executions.

The [individual timings](timings.csv) identify warmups as repeat 0.
The [measurement archive](measurements.zip) includes SQL, result rows,
20 plans, settings, checksums, validation scripts and the source patch.
To repeat the run, extract the archive, build DuckDB following the
[module instructions](../../../modules/vexec_duckdb/README.md#build-and-install)
and use the same local PostgreSQL image specified in `reproduce.sh`.

```sh
bash reproduce.sh /path/to/pg_accel /path/to/duckdb-2.0.1
```
