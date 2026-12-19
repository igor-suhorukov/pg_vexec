# SpatialBench SF1 experiments on vexec_duckdb

The baseline is pg_accel `fe82502` on PostgreSQL origin/REL_19_STABLE
`29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0, DuckDB 2.0.1 and
Arrow 26.0.0. All tests used the [same SQL and input](../2026-12-19-spatialbench-duckdb/README.md)
with the same indexed heap tables, eight parallel workers and eight vexec
pool workers on a Ryzen 9 9955HX3D. PostgreSQL planned and ran the queries.
Times below are median client milliseconds after an EXPLAIN ANALYZE warmup.
Every timed result was checked against the published answers, including
ordering. Screening runs used separate server restarts for each build.

## Parallel scheduling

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

## Point decoding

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

## Native spatial bounds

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

## Borrow native vectors

The next experiment removed a full copy of every geometry through a
second EWKB buffer. The reader now exposes a pointer, length and SRID
from the pinned DuckDB chunk. The PostGIS receiver still gets writable
storage, and the returned PostgreSQL values are independently owned.

With the same scheduling, point headers and pruning, five-run medians
across Q1, Q2, Q3, Q6, Q7, Q8, Q9 and Q12 summed to 1,028 ms before and
939 ms after. Q6 fell from 361 to 299 ms. Q8 and Q9 increased by 0.9 and
3.7 ms in this screen and warrant a repeat. Three additional runs on
Q10 and Q11 took 1,724 and 3,575 ms. The [measurements](vectors.csv)
record each trial. All three serial binary exports still matched heap.
