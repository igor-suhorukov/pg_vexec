# MobilityDB on one PostgreSQL 19 server

**Start with the grouped route minimum for long planar tracks.** On the
154-trip BerlinMOD fixture it saved 34.2 seconds per query. For a time
window, add a GiST on the trip column and leave the exact
`atTime(trip, period) IS NOT NULL` predicate in SQL. This saved 165 ms
per execution. For simultaneous proximity, use the native temporal
predicates. Paths can cross on different days and give a zero route
distance without a meeting.

## What changed and how it was measured

Each row compares the preceding executor build with the indicated
change on identical input. Times are median server execution times in
milliseconds. The Docker commit only changes packaging and tests.

| Step | Query | MobilityDB 1.3.3 before → after | MobilityDB 1.4 development before → after |
| --- | --- | ---: | ---: |
| P0 `8e961f5` | Position at a timestamp, Q3 | 187.90 → 7.29 | 7.40 → 7.66 |
| P0 | Points visited, Q17 | 507.64 → 51.96 | 46.97 → 45.62 |
| P1 `12bdf2e` | Grouped route minimum, full Q5 | — | 39,184.86 → 4,985.33 |
| P2 `07fd3b8` | Indexed time windows | 169.62 → 6.22 | 168.71 → 3.91 |
| P2 | Period and region join, Q16 | 872.36 → 24.78 | 328.56 → 179.35 |
| P3 `303978c` | Truck proximity, Q6 | 29.54 → 5.85 | 24.85 → 1.10 |
| P3 | Unindexed eDwithin | 403.25 → 46.72 | 369.18 → 7.06 |
| P3 | Unindexed eIntersects | 402.76 → 45.90 | 380.43 → 21.71 |
| P3 | Unindexed tDwithin with a non-NULL result | 401.36 → 62.19 | 382.30 → 18.54 |
| P4 `cd842b0` | Length statistics, AUTO | 10.92 → 2.83 | 10.20 → 2.64 |
| P4 | tCount, tMax and tMin of speed, AUTO | 62.86 → 23.09 | 54.52 → 22.47 |
| P4 | Same speed statistics, FORCE with VecAgg | 66.48 → 27.10 | 57.75 → 25.28 |

These runs used PostgreSQL `REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0,
pg_vexec 1.9 starting at `110165c`, and separate databases for 1.3.3
and MobilityDB 1.4 at `1fa34b3f24a0d6d52810a436426196e7b9b49dfb`.
The two PostgreSQL installations shared a CPU affinity of one core.
Queries ran serially with JIT and parallel gather disabled, UTC and
128 MB work_mem. Each pair first compared the psql output byte for byte.
Five alternating pairs followed using EXPLAIN ANALYZE with buffers and
timing off, except two pairs for full Q5 and three for the 30-trip
and AIS checks. AUTO selected native aggregation on the small fixture.
FORCE exercised VecAgg. Results only cover local execution.

### Applicability and counterexamples

* P0 checks the owning extension, library, SQL properties and C symbols.
  It restores the optimization on 1.3.3. The small changes on 1.4 do
  not show a gain from the compatibility fix.
* The [BerlinMOD/R query](https://mobilitydb.github.io/MobilityDB-BerlinMOD/html/ch03s03.html)
  uses `MIN(ST_Distance(trajectory(a), trajectory(b)))`.
  [Research on splitting trajectories](https://arxiv.org/abs/2406.05327)
  motivated testing multiple bounds per route. P1 tests up to 64
  overlapping fragment boxes per long 2D line, normally 64 segments
  per box. It reads the current group minimum at the aggregate input,
  rejects 2,682 of 2,888 comparisons and leaves possible improvements
  to PostGIS. Other consumers, mismatched SRIDs, short or multipart
  geometries and unsupported layouts keep the exact distance call.
  No persistent index is required. Earlier per-axis bounds on 30
  trips saved little (`p1.csv`). With the final bound the nonzero
  one-pair subset on 1.3.3 took 3,064 → 3,034 ms. The full 1.4
  result has two zeros and one distance of 9,356.599511440618.
* The AIS comparison uses the original and final builds and takes the
  nearest higher-numbered ship for each of nine ships. Ten full tracks
  took 16,836 → 4,624 ms. All nine minima were zero. The first five
  minutes, including points, took 0.136 → 0.141 ms. The small case
  provides no evidence of a gain.
* P2 adds a necessary overlap condition for a simple indexed inner
  join and retains the exact restriction for endpoints and gaps.
  The window join found 141 matches. Repeated clips are keyed by
  the entire span and the external TOAST identity. Q16 reused 8,000
  clips on 1.4. Q6, Q10 and Q16 have empty results here. The
  [SQL checks](../../../test/vexec/mobilitydb.sql) exercise nonempty
  joins, NULLs, open endpoints, sorted and hashed grouping and FILTER.
* P3 retains native predicate execution, including the nullable final
  argument to tDwithin on 1.3. The cache saves repeated external reads
  and decompression of both inputs. Inline values bypass it. The
  trajectory cache uses a budget of half work_mem, capped at 32 MB.
* P4 reuses a matching length or speed within the evaluation context.
  The native and vector executors still own the individual transitions.
  Time-weighted speed statistics in AUTO took 49.34 → 17.42 ms on 1.4.
  A single tCount with no repeated input does not benefit.

## Docker verification

Commit `5ef9665` pins [v1.4.0-beta1](https://github.com/MobilityDB/MobilityDB/releases/tag/v1.4.0-beta1)
at `5093da48f5dc205b16fc5423679e48c3b1508e06`. It includes three
PG19 pointer conversions and orders the two SQL result types before
their first use. The extension reports 1.4.0. The PostgreSQL extension
postgis is 3.7.0 and the MobilityDB version string lists its embedded
PostGIS code as 3.6.0.

The local amd64 test build used the pinned MobilityDB layer, a cached
cluster stage and the pg_vexec, Flight, PostGIS, pgvector, Parquet
and CLI binaries built from `cd842b0`. The repository image test
passed. A second run in a fresh container compared OFF and AUTO answers
for 13 queries and timed two pairs on this exact beta. Grouped Q5 took
60.23 → 8.57 seconds. This test uses a different server build and CPU
from the step-by-step series.

**The array form has a different workload.** The historical Q5 calls
`minDistance(tgeompoint[], tgeompoint[])` once per pair of licence
groups. All six rows matched. Its median was 1,392 → 1,400 ms in the
original/final comparison on the development version and 2,063 → 2,057 ms
in the Docker OFF/AUTO test. Keep this API for existing array queries.
The grouped minimum speedup does not apply to it.

## Regression and performance controls

The same two builds, `110165c` and `cd842b0`, ran on an AMD Ryzen 9
9955HX3D with PostgreSQL 19.0 built with ICU, LZ4, Zstd and XML.
The extension compiled with `COPT=-Werror`. These databases did
not load MobilityDB. Both suites used a warmup and three measured
pairs, alternating order on separate CPU sets. Times are medians.

| Whole suite | OFF before → after | AUTO before → after | FORCE before → after |
| --- | ---: | ---: | ---: |
| PostgreSQL, wall seconds | 4.829 → 4.848 | 4.844 → 4.900 | 5.094 → 5.073 |
| PostGIS 3.7.0 core, active ms | 7,374 → 7,934 | 6,671 → 6,593 | 6,872 → 6,740 |

* The 243 PostgreSQL result files and 137 PostGIS files matched the
  baseline byte for byte in each comparison. The PostGIS totals include
  two uninstall checks. OFF passed stock expectations. The same 31
  PostgreSQL and 3 PostGIS cases differed from stock in AUTO, and 86
  and 9 in FORCE. This is a comparison with the project's baseline.
* PostgreSQL AUTO measured +1.14% in the first series and +2.38%
  over six additional pairs. To isolate the library, `same-path.py`
  swapped just vexec.so in one private installation for eight pairs
  after warmup with the other benchmarks finished. The result was
  4.797 → 4.799 seconds (+0.04%).
* The initial PostGIS OFF run had one unusually slow candidate
  pass (11,026 ms). Reversing cluster order for four pairs gave
  10,794 → 10,899 ms (+0.97%) while the image checks ran elsewhere
  on the same machine. Five more OFF pairs with no competing
  benchmark gave 7,189 → 7,238 ms (+0.69%).
* All 61 pg_vexec tests and 16 PostGIS pack tests passed. The first
  pack run lacked the two empty update scripts required for the
  version-switch test. `extension.sh` includes the fixture setup.

### ClickBench 10M

The [Parquet fixture](../2026-12-14-clickbench-parquet/README.md)
contained 10,000,000 rows. Both servers used Arrow batches, 64 MB
work_mem and up to 16 local workers. All 43 answer comparisons passed
in both modes before and after swapping the two data directories
between builds. The answer checks add tie breakers where needed.
The original timed SQL retained identical plan signatures.

| Median time for all 43 queries, ms | AUTO before → after | FORCE before → after |
| --- | ---: | ---: |
| Seven whole passes | 2,088 → 2,059 | 2,112 → 2,061 |
| Five whole passes after swapping | 2,071 → 2,061 | 2,008 → 1,973 |

A second measurement alternated each query independently and summed
its medians. AUTO changed by −1.61% and −1.25%. FORCE changed by
+3.24% and +1.82% over three and five pairs. A further 20 pairs of
Q10, Q13, Q23, Q29, Q33 and Q39 found lower candidate medians on
five of the six. Q29 took 166.2 → 168.4 ms. The full passes show
no consistent slowdown. Individual timings vary enough that these
results cannot exclude small regressions.

## Reproduction

Run `python3 check.py` here to verify the [measurement archive](measurements.zip)
using only the Python standard library. It contains SQL, paired
measurements, first measured JSON plans, answer digests, server
comparisons and the shell drivers. Large temporal results are stored
as digests. The paired driver compared the full output before timing.
The first-stage experiment uses `p1.csv` and the final bounds use
`p1full.csv` and `p1sub.csv`. Arms 0 and 1 mean before and after.
The data sources are the [MobilityDB example CSV files](https://github.com/MobilityDB/MobilityDB/tree/1fa34b3f24a0d6d52810a436426196e7b9b49dfb/meos/examples/data).

| Fixture | SHA-256 |
| --- | --- |
| berlinmod_trips.csv | `5266c8bd1abcfc7d117c4d9d69754ca4d772d5c215ed6d5dcee1bb4200cce176` |
| ais_trips_longest.csv | `aea145d5ab784e32298f6b60153f913dbb9ddf6e56c872b550a0e53f5ad45c39` |

To rerun the OFF/AUTO image experiment, extract the archive and set
`BERLIN_CSV` to the absolute path of the BerlinMOD CSV. Use the
[local image](../../../README.md#build-and-run-the-mobilitydb-image)
with the matching executor. The container creates its own temporary
cluster.

```sh
unzip measurements.zip -d measurements
docker run --rm --user postgres --network none --shm-size=2g \
  --entrypoint bash -v "$PWD/measurements:/bench:ro" \
  -v "$BERLIN_CSV:/berlin.csv:ro" pg_vexec:19-mobilitydb /bench/image-bench.sh
```

For a commit comparison, prepare two separate installations with
identical data using `load-berlin.sql` and `setup.sql` or `load-ais.sql`.
The included drivers use sockets /tmp/m0 and /tmp/m1, databases m13
and m14, and the mobility_bench,public search path. For example, from
the extracted directory run `python3 pair.py rerun 0 5 windows q16`
or `python3 force.py rerun-vector 0 5 motion speed twavg`.
The PostgreSQL and PostGIS suite drivers refer to
[postgres.py](../2026-12-13-duckdb-in/postgres.py) and
[active.py](../2026-12-13-duckdb-comparisons/active.py) in the source
checkout mounted at /src. The scripts using /study record the original
isolated container layout.
