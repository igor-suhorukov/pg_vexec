# Recurring count groups and calendar-year bounds

Two local commits implement the optimizations from the previous taxi
prototype study.

| Commit | Implementation |
| --- | --- |
| `7298abf` | Cache recurring tuples of two or three native 64-bit grouping keys for an unfiltered count(*). |
| `c432177` | Cache the January-to-January timestamp interval in date_part('year', timestamp) when a batch is concentrated in one year. |

The baseline is `a8e1527117b2dcfc5d9d9438f4ee07b5e0ada51a`, containing the
three earlier taxi optimizations. Both installations were built from
PostgreSQL origin/REL_19_STABLE at
`29552d60514c85a069245110f3754f21ea8be32e`, without assertions, with GCC
14.2. Candidate pg_vexec compilation used `COPT=-Werror`. PostGIS 3.7.0
was built from the local release source with GEOS 3.13.1, PROJ 9.6.0
and ICU 76. The isolated benchmark container was restricted to physical
cores 0–15 on the AMD Ryzen 9 9955HX3D host.

The group cache is eligible only for a hashed single count(*) transition
with native fixed-width keys including a float8, especially groups whose
cardinality is small compared with the number of rows. Eligibility is
determined at node initialization. The existing SQL grouping path handles
cache misses and collisions. Allocation is charged to the hash context.
The cache is released when its hit rate falls below one half or the
table begins spilling or freezes. The existing vector-keys setting
controls it. The date_part kernel uses the normal calendar path for
dispersed or small batches and computes out-of-interval values with the
same calendar routine.

## NYC taxi direct Parquet

The twelve local yellow-taxi Parquet files have 41,169,720 rows. All
result groups and counts match the original queries. The following
times are medians of seven measured baseline/candidate pairs after a
warmup, alternating execution order. The final measurements swap the
binary assignments of two clones of the same database.

| Build | Q3 baseline (ms) | Q3 candidate (ms) | Q4 baseline (ms) | Q4 candidate (ms) |
| --- | ---: | ---: | ---: | ---: |
| Group cache only | 211.590 | 117.012 | 255.571 | 140.317 |
| Both commits | 234.825 | 110.209 | 287.798 | 137.141 |
| Both commits, reverse | 239.893 | 107.994 | 291.745 | 137.760 |

The final build reduces Q3 time by 53–55% and Q4 time by 52–53% in
the paired tests. The plan shows group-cache hits in the partial
aggregation, packed state exchange, and the vector year kernel.

A separate head-to-head run alternated the final release build
in auto mode and ClickHouse Local 26.9.13.15, with the same 16
physical cores and container memory limits. PostgreSQL used 15
workers plus its leader with 128 MiB work_mem and ClickHouse used
16 threads. The original local Parquet files and equivalent SQL
result semantics were used. Each median is from nine measured pairs
after two warmup pairs.

| Query | PostgreSQL auto (ms) | ClickHouse Local (ms) | CH / PG |
| --- | ---: | ---: | ---: |
| Q3 | 112.220 | 170.917 | 1.52× |
| Q4 | 135.845 | 223.181 | 1.64× |

PostgreSQL won all 18 measured engine pairs. Every result matched the
original PostgreSQL off result (23 groups for Q3, 2,048 for Q4).

## Extension regression tests

All 55 standalone pg_vexec regression tests, 12 metamorphic cases
and 16 PostGIS pack tests passed against the release installation.
The new tests cover cached tuples with NULLs, signed zeros, NaNs
and infinities, varying cardinality under small and large work_mem,
serial and parallel aggregation, both batch layouts, a filtered
count and disabling vector keys. The year-kernel tests cover BC/AD,
timestamp range limits, infinity, dispersed values, and a UTC
timestamptz with filtered rows.

## ClickBench 10M

The same analyzed database (10 million rows, 82 row groups, input
SHA-256 `166352e123c67b7909f82441a64a078aec314803a7d64ebac32b1c2e9aa72388`)
was cloned once. Parquet and native unlogged heap tables were
benchmarked, with five and two measured pairs per query respectively
in each direction. EXPLAIN (ANALYZE, TIMING OFF) supplied execution
times, and the original query text was timed. Separate deterministic
result comparisons checked tie cases. All 43 results matched for
each combination of storage and enabled mode (172 query comparisons).
Times are the sum of individual query medians, in milliseconds.

| Storage/mode | Forward baseline | Forward candidate | Reverse baseline | Reverse candidate | Crossover change |
| --- | ---: | ---: | ---: | ---: | ---: |
| Parquet auto | 3,338.820 | 3,323.514 | 3,778.527 | 3,768.964 | −0.36% |
| Parquet force | 3,291.411 | 3,313.906 | 3,573.692 | 3,589.895 | +0.57% |
| Heap auto | 27,440.378 | 26,917.686 | 28,215.821 | 28,260.892 | −0.88% |
| Heap force | 10,444.445 | 10,562.036 | 23,866.191 | 22,913.627 | −1.47% |

Crossover change is the geometric mean of the two direction-specific
candidate/baseline ratios, minus one. Paired bootstrap intervals for
the four rows are respectively [−1.69%, +1.47%], [−0.69%, +2.06%],
[−1.27%, −0.50%], and [−4.44%, +1.93%]. Absolute elapsed times
varied across runs because of worker scheduling and host conditions,
so the direction-specific ratios are retained. These measurements
show no sustained regression of the complete workload.

The intermediate cache-only Parquet auto screen used three pairs in
each direction. Its crossover change was +1.47%, with a paired
bootstrap interval of [−0.33%, +2.02%]. None of the ClickBench plans
exercised the new count-group cache.
The individual Parquet queries with the largest apparent increases
were retimed using 15 pairs in each direction. Crossover changes for
Q8, Q12, Q20, Q25 and Q27 in auto were −4.54%, −4.58%, +0.08%,
−3.04% and −7.26%. Q22, Q36 and Q42 in force changed by +0.81%,
+2.10% and +4.55%. Each positive estimate had a paired bootstrap
interval spanning zero. Q42 varied from +20.64% in one direction
to −9.39% in the other. The plans show the same execution operators,
and none exercises the new cache. The prolonged controls did not
establish a repeatable per-query slowdown.

## PostgreSQL REL_19_STABLE and PostGIS 3.7.0

The existing paired drivers ran all 243 tests in PostgreSQL's parallel
schedule and all 137 PostGIS core tests (plus two uninstall checks).
The drivers alternated execution order with one warmup pair per mode,
then four measured pairs, except PostGIS off with two measured pairs.
The PostgreSQL and PostGIS jobs were pinned to disjoint physical CPUs.
After a period of host contention, the baseline and candidate libraries
were exchanged between the installations, and another three measured
PostgreSQL pairs per mode, five PostGIS auto pairs and three PostGIS
force pairs were collected. The following table pools complete paired
runs in both directions, including the long timing observations.

| Suite/mode | Measured pairs | Baseline median wall (s) | Candidate median wall (s) | Median paired wall change |
| --- | ---: | ---: | ---: | ---: |
| PostgreSQL off | 7 | 5.537 | 5.505 | +0.34% |
| PostgreSQL auto | 7 | 5.589 | 5.474 | −0.26% |
| PostgreSQL force | 7 | 5.733 | 5.791 | +0.59% |
| PostGIS off | 2 | 9.027 | 9.196 | +1.86% |
| PostGIS auto | 9 | 9.467 | 9.382 | −0.80% |
| PostGIS force | 7 | 9.209 | 9.830 | +1.45% |

PostGIS median paired database active-time changes were +1.54%,
−0.79% and +2.73% in off, auto and force respectively.

The original timing session had substantial host contention. For
example, off-mode PostgreSQL took 75.7 s on one candidate run and
65.9 s on one baseline run, versus about 5.5 s normally. After
the libraries were exchanged, a baseline PostGIS auto run took
90.2 s and a later baseline force warmup took 110.7 s. The
corresponding candidate runs normally took about 9 s. The
per-test logs show delays across unrelated tests. The isolated
force-mode timing run on cores 12 and 13 was interrupted by the
containers stopping after four measured pairs during continued
host contention. Its completed results and logs are included
in the archive.

A final fresh-cluster PostGIS force control was run on physical cores
0 and 1 when the host load had returned to normal. No other benchmark
suite ran concurrently. The baseline and candidate library assignment
remained reversed. The same 139-test schedule was run for five measured
pairs after one warmup pair. Container CPU consumption, which includes
the client and server CPU time during each complete test run, was
sampled from cgroup CPU accounting in addition to elapsed time.

| Metric | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Suite wall time | 6.991 s | 7.079 s | +0.59% |
| Database active time | 6.063 s | 6.139 s | +0.67% |
| Total CPU consumption | 7.147 s | 7.220 s | +0.57% |
| User CPU consumption | 5.649 s | 5.675 s | +0.36% |

The isolated CPU control reduces the uncertainty from the noisy
wall-clock measurements. The remaining sub-percent estimates in
PostgreSQL and PostGIS are within the timing variation observed
in the paired runs.

Every PostgreSQL test output matched its baseline byte for byte
in the complete initial and crossover runs (6,561 paired file
comparisons). Every PostGIS core output matched its baseline in
all complete runs, including the final CPU control (3,973 paired file
comparisons). The additional interrupted timing run also had matching
output digests for its completed pairs. The upstream expected-output
differences in auto and force modes were present on both builds
(PostgreSQL 31 and 86, PostGIS 3 and 9). Off-mode results matched
upstream in both suites. PostGIS enabled-mode output also matched
off after the existing scan-name normalization.

## Artifacts

The accompanying archive includes the raw timings, paired result
hashes, EXPLAIN JSON plans, test logs, benchmark scripts and the
before/after library checksums used to verify the crossover.
