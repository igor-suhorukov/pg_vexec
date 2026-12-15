# SpatialBench Q11 with enough local worker slots

Q11 on the SF1 fixture computes pickup and dropoff zone memberships using the
two existing GiST indexes on trips. The indexed membership query already
chooses that join direction. On one PostgreSQL 19 server, both membership
plans requested eight workers. The pickup Gather launched none when only
eight workers were available to the session. With sixteen available, both
Gathers launched eight.

| Scanned zone storage | 8 total workers | 16 total workers | Median paired change |
| --- | ---: | ---: | ---: |
| Heap | 26,870.604 ms | 11,823.726 ms | −56.22% |
| GeoParquet | 42,665.697 ms | 18,498.187 ms | −56.17% |

Three alternating pairs per layout used the same pg_vexec build, SQL, data, GiST indexes,
128 MB `work_mem`, and eight workers per
Gather. The result was 176,391 in every arm, matching the published SF1
answer. The timed statement was `EXPLAIN (ANALYZE, TIMING OFF, BUFFERS, FORMAT JSON)`
after a separate execution that checked and warmed the answer.

Run the [SF1 Q11 query](q11-indexed.sql) with `search_path` set to
`rowstore,public` or `lake,public` and `vexec.mode=auto`. The query inherits
PostgreSQL's worker settings. For the controlled experiment, the harness
varied the session's `max_parallel_workers` between 8 and 16 and kept
`max_parallel_workers_per_gather` at 8. The server had
`max_worker_processes=24` and 16 CPUs available. Check the workers each
Gather actually launched in `EXPLAIN ANALYZE`. The fixture and original
off/auto summary are in the [full SF1 rerun](../2026-12-15-spatialbench-off-auto/measurements.zip).

The [Q11 measurement archive](q11-workers-measurements.zip) contains the
alternating timings, answer files, and representative plans for both worker
limits.
