# SpatialBench SF1 experiments on vexec_duckdb

DuckDB storage went from **31.255 s to 7.493 s** for the twelve queries
in pg_vexec auto mode, a 76.0% reduction. Heap took **6.998 s** in the
final paired run. DuckDB took 7.1% longer overall. Q10 and Q11 together
accounted for 541 ms of extra time. The remaining ten queries took
45 ms less on DuckDB, with the largest gains on Q1, Q3 and Q7.

Each entry is the median of three executions in milliseconds. Totals sum
the per-query medians. The baseline and final comparisons had independent
heap controls. The [raw timings](sf1.csv) include both.

| Query | Original DuckDB | Final DuckDB | Paired heap | Final DuckDB / heap |
| --- | ---: | ---: | ---: | ---: |
| Q1 | 273.403 | 31.654 | 122.028 | 0.26× |
| Q2 | 234.671 | 154.422 | 89.385 | 1.73× |
| Q3 | 324.389 | 30.774 | 159.612 | 0.19× |
| Q4 | 157.095 | 162.255 | 173.516 | 0.94× |
| Q5 | 984.573 | 984.568 | 990.622 | 0.99× |
| Q6 | 1,133.510 | 291.895 | 145.995 | 2.00× |
| Q7 | 166.466 | 89.690 | 193.016 | 0.46× |
| Q8 | 273.700 | 57.313 | 44.233 | 1.30× |
| Q9 | 145.476 | 58.774 | 30.292 | 1.94× |
| Q10 | 9,099.610 | 1,765.113 | 1,652.741 | 1.07× |
| Q11 | 18,156.320 | 3,637.255 | 3,208.889 | 1.13× |
| Q12 | 305.662 | 229.516 | 187.524 | 1.22× |
| **Total** | 31,254.875 | 7,493.229 | 6,997.853 | 1.07× |

All 594 timed spatial outputs across the experiments matched the published
SF1 answers. The [archive](measurements.tar.gz) includes the 167 warmup
plans, results, validation scripts, release checks and reproduction notes.
Run `python3 -B validate.py` inside the extracted directory to recheck it.

The baseline is pg_accel `fe82502` on PostgreSQL origin/REL_19_STABLE
`29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0, DuckDB 2.0.1 and
Arrow 26.0.0. All spatial experiments used the [same SQL and input](../2026-12-19-spatialbench-duckdb/README.md)
with the same indexed heap tables, eight parallel workers and eight vexec
pool workers on a Ryzen 9 9955HX3D. PostgreSQL planned and ran the queries.
Times below are median client milliseconds after an EXPLAIN ANALYZE warmup.
Every timed result was checked against the published answers, including
ordering. Screening runs used separate server restarts for each build.

## Parallel scheduling (bbb4998)

The baseline took 31.255 s on DuckDB and 6.893 s on heap, summing medians
of three runs in auto mode. The two zone scans in Q11 each had two work
assignments. The building scans had one. All eight workers launched.

We changed the number of 2,048-row vectors per assignment and measured
Q6, Q8, Q9 and Q10 three times each. The sums were 2,995 ms for eight
vectors, 2,606 ms for four, 2,418 ms for two and 2,186 ms for one.
A single vector won on all four queries. The implementation uses that
size on parallel scans below 32 groups and preserves contiguous reads
on larger relations. This threshold leaves two assignments per participant
for a 16-way scan. It is a heuristic. The experiment varied assignment
size, keeping the physical DuckDB file layout fixed.

| Query | Original | Adaptive |
| --- | ---: | ---: |
| Q6 | 1133.510 | 362.962 |
| Q8 | 273.700 | 55.817 |
| Q9 | 145.476 | 57.990 |
| Q10 | 9099.610 | 1727.851 |
| Q11 | 18156.320 | 3645.344 |

All eight workers and the leader scanned zones in the Q10 and Q11
validation plans. See the [individual timings](ranges.csv). The two
different files in the regression test check that a partial final
vector does not change which worker owns the start of the next file.

## Point decoding (c9da9b4)

The [point experiment](points.csv) compared builds by restarting the
server between sets of five runs. With the original scheduling in both
builds, seven trip queries in auto mode took 2,503 ms with binary receive
for every point and 2,042 ms with per-column header reuse. Q7 improved
from 166.8 to 94.6 ms. Q4 stayed at 160 ms. The combined scheduling and
point build (`xy`) took 2,062 ms on these queries.

A valid header comes from the column's own PostGIS receiver. Only finite
2D points with the same EWKB header qualify. Mixed SRIDs, changes of shape
and empty points are covered by regression tests. Serial binary exports
of all three SF1 tables matched heap byte for byte.

## Native spatial bounds (73ea429)

The read-only DuckDB metadata probe found finite pickup bounds for all
49 groups and no fallback values. For Q1 and Q3 the query boxes intersect
only three groups, or 368,640 of six million rows. The new estimates make
PostgreSQL choose a parallel VecScan. The Q1 validation plan eliminated
5,631,360 rows at the storage layer and checked 368,640 candidates for
94 matches. Q2 uses an execution parameter, so its plan retained a full
scan. Both zone groups cross the entire longitude range in Q6.

Five-run medians before and after the change were 191.699 and 30.916 ms
for Q1, and 237.060 and 32.121 ms for Q3. The [measurements](pruning.csv)
include the initial experiment, a paired twelve-query check (`third`),
and a repeat after accounting for pruned groups and vectors in the
parallelism estimate (`prune`). The shared literal checks also passed
the 17-test Parquet schedule including GeoParquet.

## Borrowing native vectors (47b2f67)

The next experiment removed a full copy of every geometry through a
second EWKB buffer. The reader now exposes a pointer, length and SRID
from the pinned DuckDB chunk. The PostGIS receiver still gets writable
storage, and the returned PostgreSQL values are independently owned.

With the same scheduling, point headers and pruning, five-run medians
across Q1, Q2, Q3, Q6, Q7, Q8, Q9 and Q12 summed to 1,028 ms before and
939 ms after. Q6 fell from 361 to 299 ms. Q8 and Q9 increased by 0.9 and
3.7 ms in this screen. In a repeat they took 57.7 and 55.4 ms, respectively,
within 0.8 ms of the previous build. Three additional runs on
Q10 and Q11 took 1,724 and 3,575 ms. The [measurements](vectors.csv)
record each trial. All three serial binary exports still matched heap.


## Smaller scheduling experiments

We tried giving workers only part of a 2,048-row DuckDB vector. The
[measurements](short-ranges.csv) cover Q6, Q8, Q9, Q10 and Q11.
The combined medians were 5.717 s for a full vector, 6.112 s for half
and 7.231 s for a quarter. Q8 improved at 512 rows, but different
workers had to read the same vectors for the other queries. Q6 rose from
280 to 796 ms. We kept full vectors as the smallest assignment.

## Release checks

The baseline and candidate used byte-identical pg_vexec and vexec_postgis
binaries. Both preloaded their respective DuckDB access methods. All
243 PostgreSQL and 137 PostGIS core output files matched between builds
in every mode and round. The PostGIS schedule also ran two uninstall checks.
The [wall times](guards.csv) below are medians in seconds from two pairs
per mode after a warmup pair, reversing execution order in the second pair.

| Suite | Mode | Baseline | Final | Upstream differences in each build |
| --- | --- | ---: | ---: | ---: |
| REL_19_STABLE | off | 4.813 | 4.768 | 0 |
| REL_19_STABLE | auto | 4.813 | 4.773 | 31 |
| REL_19_STABLE | force | 5.019 | 5.018 | 85 |
| PostGIS 3.7.0 | off | 8.390 | 8.368 | 0 |
| PostGIS 3.7.0 | auto | 7.830 | 7.788 | 3 |
| PostGIS 3.7.0 | force | 7.949 | 7.916 | 9 |

Enabled modes have pre-existing differences from upstream expected files.
The archive records counts, failing PostgreSQL test names, matching output
digests and PostGIS database active times. The latter changed by −0.30%,
+0.33% and −0.34% in off, auto and force. These samples can detect a large
slowdown but provide limited precision for small differences.

All 55 pg_vexec standalone regression tests, 12 metamorphic cases and
the remote client checks passed on a separate build with ICU 76. The
initial build without ICU failed three collation tests. The 16 PostGIS
pack tests passed with the required mock version scripts. DuckDB passed
both regression tests and its two-session isolation check with and
without the PostGIS pack preloaded.

## ClickBench 10M

Each sweep covered all 43 queries on ten million rows using 16 persistent
workers. We reused the same files and checked result differences in
separate executions with deterministic ordering. The first comparison
used two pairs of server restarts in opposite order, with seven measured
sweeps per build in each pair. DuckDB's median over all 14 sweeps moved
from 1,480.707 to 1,497.780 ms (+1.15%). Parquet moved from 2,104.919
to 2,087.091 ms (−0.85%). The two baseline DuckDB restarts differed by
98 ms, substantially more than the 17 ms difference between builds.

We then alternated individual sweeps between two servers, swapping
database copies for a second run. Four early pairs overlapped an extension
test and are identified in the [paired timings](clickbench.csv).
The primary comparison uses the 20 uncontended pairs. The table gives
median sweep milliseconds, the median of paired percentage changes,
and a 95% bootstrap interval for the paired change.

| Storage | Baseline | Final | Paired change | 95% interval |
| --- | ---: | ---: | ---: | ---: |
| DuckDB | 1,503.216 | 1,474.486 | −1.23% | −3.30% to +1.10% |
| Parquet | 2,126.961 | 2,116.863 | +0.10% | −1.33% to +1.76% |

The paired change is calculated within each pair, so it can differ from
the ratio of the two median times. Both intervals include zero. We found
no consistent slowdown across runs. Small regressions remain possible.
Using all 24 pairs, including the four with overlapping work, gave −1.53%
for DuckDB and +0.66% for Parquet.
