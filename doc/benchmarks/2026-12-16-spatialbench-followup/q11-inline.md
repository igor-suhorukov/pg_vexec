# Inline the two SpatialBench Q11 memberships

The [inline Q11 query](q11-inline.sql) returns the published SF1 count
of 176,391 using the same containment and zone-inequality predicates
as the [materialized query](../2026-12-15-spatialbench-local-tuning/q11-indexed.sql).
Each membership has one consumer. Allowing the planner to inline both
memberships lets it use one parallel join and partial counts.

| Input | Materialized median | Inline median | Median paired change | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| GeoParquet | 5.559 s | 4.716 s | −14.99% | 6/6 |
| Heap | 4.742 s | 4.357 s | −7.90% | 6/6 |

The materialized query uses two four-worker Gathers and a leader-side
`VecHashJoin`. The inline query uses one eight-worker Gather above a
parallel hash join. The indexed point-in-polygon rechecks still run on
both membership inputs. In one timed GeoParquet pair the materialized
plan wrote 19,405 temp blocks through the CTE scans, and the inline
plan wrote 27,672 at the parallel hash join. Increasing `work_mem`
to 256 MB cut the inline plan's hash batches from 32 to 16 and ran in
4.877 s. The faster configuration used the fixture's 128 MB setting.

## Method

Run the queries on the loaded SpatialBench v0.1.0 SF1 fixture with
`vexec.mode=auto`, `work_mem=128MB`, eight parallel workers in total and
eight per Gather. Use `search_path=lake,public` for GeoParquet or
`rowstore,public` for heap. Both use `idx.trip` for their pickup and
dropoff GiST probes. The comparison used pg_vexec `fa48897`,
PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`,
and PostGIS 3.7.0. Input files and server settings are described in the
[fixture archive](../2026-12-15-spatialbench-off-auto/measurements-current.zip).

Each configuration had one excluded warmup round and six timed rounds
with rotated order. The driver checked the query answer in each warmup. Timings are from `EXPLAIN (ANALYZE, TIMING OFF,
BUFFERS)`. The [measurement archive](q11-measurements.tar.gz) includes
the paired samples, plans, and driver. Both queries use the binaries
from the [Q7 regression controls](q7-point-pair.md#performance-controls).
