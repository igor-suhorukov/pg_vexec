# SpatialBench SF1 on pg_vexec and SedonaDB

Both engines ran SpatialBench v0.1.0 SF1 on the same restored GeoParquet
files. PostgreSQL used the corresponding indexed heap copies for spatial
joins. PostgreSQL `REL_19_STABLE` ran PostGIS 3.7.0 and pg_vexec
`6befd90` with `vexec.mode=auto`, 128 MB `work_mem`, and eight
parallel workers total and per Gather. SedonaDB 0.5.0 ran
through the SpatialBench Python adapter. Both engines used CPUs 0–15.

The runs alternated engines, with one warmup and 5 timed runs per
query. PostgreSQL used client elapsed time from persistent `psql`.
SedonaDB timed the adapter call through result materialization. Totals
sum the median client times for all 12 queries. All 144
query results matched the SF1 answers.

| Query | pg_vexec auto (ms) | SedonaDB (ms) |
| --- | ---: | ---: |
| Q1 | 22.563 | 7.133 |
| Q2 | 253.582 | 260.762 |
| Q3 | 23.712 | 12.008 |
| Q4 | 200.614 | 376.306 |
| Q5 | 1,111.536 | 1,033.395 |
| Q6 | 346.845 | 409.218 |
| Q7 | 193.448 | 124.389 |
| Q8 | 66.186 | 74.891 |
| Q9 | 45.248 | 22.366 |
| Q10 | 1,815.194 | 1,237.652 |
| Q11 | 3,765.332 | 2,460.012 |
| Q12 | 237.759 | 3,333.977 |
| **Total** | 8,082.019 | 9,352.108 |

## Q10 and Q11 plans

- Q10 uses a zone-driven left nested loop in pg_vexec. Each zone probes
  the trip pickup GiST index, and the prepared polygon rechecks run
  under `IndexRuntimeKeyReuse`. Partial aggregates run below `Gather
  Merge` and a final top-N sort. SedonaDB uses a left `SpatialJoinExec`
  over the two Parquet scans, then partial and final aggregates and a
  parallel top-K sort.
- Q11 inlines the pickup and dropoff memberships in pg_vexec. Both
  streams use indexed containment probes. A parallel hash join on
  trip key applies the zone-inequality filter before partial counts.
  The saved plan used 32 hash batches and wrote 27,340 temporary blocks.
  SedonaDB uses two `SpatialJoinExec` operators, passing each matching
  trip's dropoff point and pickup zone to the second spatial join.

The archive contains all 12 plans per engine under `comparison/plans`,
the alternating samples, the answer checks, the separate four-way
PostgreSQL run, and the SQL for both engines. The containment study
isolates the effect of the pg_vexec polygon kernel change.
[SF1 measurement archive](sf1-measurements.tar.gz),
[PostgreSQL off/auto totals](../../../README.md#benchmark-totals),
[paired containment study](edge-tree.md)
