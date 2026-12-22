# Long route minima on one PostgreSQL 19 server

**For repeated comparisons of long XY tracks, use a direct grouped
`min(ST_Distance(trajectory(a.trip), trajectory(b.trip)))` in AUTO.**
On BerlinMOD Q5 the largest gain came from proving that another pair
could only tie the current minimum. On AIS, finding crossings and
rejecting long diagonal edges accounted for most of the gain.

```sql
SET vexec.mode = auto;
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF)
SELECT a.vehicle_id, b.vehicle_id,
       min(ST_Distance(trajectory(a.trip), trajectory(b.trip))) AS distance
FROM berlin_unindexed a JOIN berlin_unindexed b ON a.vehicle_id < b.vehicle_id
GROUP BY a.vehicle_id, b.vehicle_id;
```

This example compares every vehicle pair. The measured [BerlinMOD/R Q5](https://mobilitydb.github.io/MobilityDB-BerlinMOD/html/ch03s03.html)
also filters by licence sets. The query measures spatial distance in the
coordinate system of the tracks. A zero can describe two vehicles visiting
the same place on different dates. Use temporal predicates for simultaneous
proximity. No permanent route index or new SQL function is required.

## Baseline and final build

Median executor time in milliseconds, comparing `461315d` with `c7a7fed`.
The baseline already includes [the original P1 filter](../2026-12-22-mobilitydb/README.md).
All timed route queries used a single PostgreSQL backend.

| MobilityDB | Fixture | Pairs | Before | After | Speedup |
| --- | --- | ---: | ---: | ---: | ---: |
| 1.4 | BerlinMOD Q5, 154 trips | 5 | 5,804.946 | 204.205 | 28.43× |
| 1.4 | Q5, first 30 trips | 5 | 3,476.635 | 97.810 | 35.54× |
| 1.4 | AIS, 10 long tracks | 5 | 5,042.842 | 1,824.230 | 2.76× |
| 1.4 | AIS, first five minutes | 101 | 0.128 | 0.129 | 0.99× |
| 1.3.3 | BerlinMOD Q5 | 3 | 5,591.022 | 208.176 | 26.86× |
| 1.3.3 | Q5, first 30 trips | 3 | 3,410.626 | 95.610 | 35.67× |

In the Q5 plan, look under `TrajectoryCache`. Of 2,888 pairs, the baseline
pruned 2,682 and left 206 whole-line calls. The final build pruned 2,882
(including 180 confirmed ties), certified one zero and made five whole-line
calls. It built 124 trees and reused them 5,652 times. On the long AIS
query, all nine groups had a certified crossing. Five earlier candidates
still needed whole-line distances.

The initial five short AIS pairs measured 0.174 → 0.216 ms. The longer
101-pair run above showed a one-microsecond difference. The dense parallel
control initially measured 4.913 → 4.993 ms and then 4.954 → 4.926 ms over
21 pairs. Neither is a compelling reason to enable this optimization alone.

## Experiments by commit

Each row compares a commit with its immediate predecessor over three
alternating pairs. Absolute timings varied across runs, so use comparisons
within a row. The directory names refer to the [measurement archive](measurements.zip).

| Change | Directory | Workload | Before → after, ms |
| --- | --- | --- | ---: |
| P1.1 `37d8985` | tree | 23,716 pairs with an early zero | 152.001 → 10.424 |
| P1.2 `108cd21` | search | 48 offset diagonal tracks | 591.272 → 14.763 |
| P1.3 `9f6c4be` | checked | Q5 | 4,765.987 → 248.307 |
| P1.3 | checked | Q5, first 30 trips | 3,025.665 → 118.162 |
| P1.4 `c243152` | stage4 | 48 groups with a proper crossing | 313.713 → 1.815 |
| P1.4 | stage4 | Long AIS | 4,159.449 → 2,558.420 |
| P1.2 refinement `c7a7fed` | normal | Long AIS | 2,908.935 → 1,750.535 |
| P1.2 refinement | normal | Q5, first 30 trips | 119.926 → 90.079 |

1. **Cache a tree with the projection.** A query-owned binary tree stores
   XY boxes over contiguous runs of up to 16 edges. Adjacent leaves share
   a vertex. Storage counts toward the existing trajectory cache budget.
   The 120-group inline control measured 85.853 → 85.863 ms.
2. **Walk both trees against the live group minimum.** Visit closer branches
   first. At a leaf, check individual edge boxes. The diagonal test went
   from 48 full calls to one. Q5 still needed 186 and took 4,846 ms.
3. **Verify ties with PostGIS.** A fragment yielding a smaller positive
   answer always sends both original lines back to PostGIS. This matters
   because edge reversal can change the last bits of a float8 distance.
   Overlapping parent boxes retain their original argument order and
   bounding boxes to preserve [PostGIS's distance algorithm](https://github.com/postgis/postgis/blob/3.7.0/liblwgeom/measures.c#L359-L392).
   For disjoint boxes the executor checks possible vertex seeds and both
   directions of the opposite chain. The first implementation (`ties`)
   slowed dense parallel tracks from 4.703 to 6.530 ms. Deferring these
   checks and abandoning dense candidates brought that to 4.876 → 4.743 ms.
4. **Find proper interior crossings.** Strict orientation signs select a
   pair of original edges. PostGIS must report zero on those edges before
   the aggregate can use zero. This also works for the first row in a
   group. Raising the work budget in the `deeper` trial found the ninth
   AIS crossing and cut 3,497.410 to 2,924.463 ms.
5. **Check the normal of a long oblique edge.** For disjoint tracks,
   projecting endpoints on the other edge's normal rejects candidates
   whose axis-aligned boxes give loose bounds. For AIS tracks 5 and 8,
   just six edges on one side produced 19,028 candidate edge pairs.
   The group restricted to track 5 and partners 6 through 8 took
   1,029.382 → 2.137 ms. The dense parallel control took 4.967 → 4.952 ms.

## Correctness and limits

The new tree path targets cached planar GSERIALIZED v2 LineStrings with
64 to 65,536 segments. It checks SRIDs and finite coordinates. The native
fragment probes require PostGIS 3.7.0 and stored boxes on both lines.
Other releases retain box pruning. Uncached projections use the existing
bounded scratch path. Unsupported data, exhausted budgets and uncertain
improvements fall back to the original function. The scale margin on
floating-point bounds is a conservative engineering choice. These tests
do not establish an error bound over every possible input.

* Full-precision psql output matched on all timed comparisons, 936
  individual BerlinMOD pairs and 45 individual AIS pairs. Testing only the
  grouped AIS result would hide errors in positive distances.
* An inline and an externally stored fixture each covered 120 groups with
  NULLs, direction reversals, contacts and small gaps at different scales.
  At 64 kB work_mem only 11 trees fit on the external fixture, versus 684
  at 128 MB. The results still matched. The archive also includes separate
  OFF versus FORCE comparisons.
* [MobilityDB regression SQL](../../../test/vexec/mobilitydb.sql) passed
  on 1.3.3 and 1.4. It exercises both grouping strategies, independent
  aggregates, FILTER, one-step float8 changes, crossings and mixed SRIDs.
  All 61 pg_vexec tests and all 16 pg_vexec PostGIS pack tests passed.

## Other workloads

The PostgreSQL and PostGIS comparisons used servers without MobilityDB.
The first series ran one warmup and three measured pairs per mode.
The suites used separate CPU sets while other validation ran. PostgreSQL
times include launching and stopping the temporary instance. PostGIS times
measure database activity.

| Suite | OFF before → after | AUTO before → after | FORCE before → after |
| --- | ---: | ---: | ---: |
| PostgreSQL 19, wall seconds | 5.214 → 5.199 | 5.164 → 5.189 | 5.648 → 5.506 |
| PostGIS 3.7.0 core, active ms | 7,141 → 7,142 | 6,943 → 7,400 | 7,198 → 7,142 |

All 243 PostgreSQL output files and 137 PostGIS output files matched the
baseline byte for byte in each pair. PostGIS also ran two uninstall checks.
OFF passed stock expectations. Both builds had the same differences from
stock in AUTO (31 PostgreSQL and 3 PostGIS tests) and FORCE (86 and 9).

The initial PostGIS AUTO median was 6.6% higher. Reversing the cluster
order and running AUTO alone over six pairs gave 6,724 → 6,761 ms (+0.55%).
Each build was faster in three pairs. PostgreSQL AUTO measured
5.062 → 5.125 seconds (+1.26%) when swapping only `vexec.so` in a single
private installation across eight pairs.
With other benchmarks stopped, reversing the initial order for another
12 pairs in a single installation gave 4.881 → 4.852 seconds (−0.59%).
Each library was faster six times. The median of the paired percentage
changes was +0.05%.

### ClickBench 10M

Both [Parquet databases](../2026-12-14-clickbench-parquet/README.md)
contained 10,000,000 rows. Sessions used Arrow batches, 64 MB work_mem and
up to 16 local workers. All 43 queries returned matching results in AUTO
and FORCE both before and after swapping cluster directories between the
builds. Answer checks used deterministic tie-breaking for limited results.
The original timed queries retained the same plan signatures.

| Median sum of execution times per 43-query pass, ms | AUTO before → after | FORCE before → after |
| --- | ---: | ---: |
| Original directories, 7 pairs | 2,057 → 2,054 | 2,099 → 2,020 |
| Swapped directories, 5 pairs | 2,018 → 2,108 | 2,046 → 2,172 |
| Original directories, 16 more pairs | 2,151 → 2,127 | 2,087 → 2,090 |

The first two series disagreed on the direction of the change. When
alternating builds per query instead and summing query medians, AUTO
changed by −0.24% and −0.37%, FORCE by −0.17% and +0.96%. The follow-up
returned to the original directories. The archive also includes 20 more
pairs per query for every case that was slower in both initial series
by at least 1 ms on average. The selection used the individual query
medians in each mode.

The follow-up whole-pass medians changed by −1.10% in AUTO and +0.15%
in FORCE. The median of each candidate time divided by its paired baseline
time changed by −1.19% and −0.82%, respectively.

Of six AUTO and ten FORCE queries in the 20-pair recheck, three had
candidate medians more than 1 ms higher. FORCE Q36 showed the largest
relative increase, 19.256 → 21.889 ms. We ran another 40 pairs for each
of these queries after each of four server restarts. Both clusters used
the original directories in the first and last runs and swapped
directories for the middle two.

| FORCE query | Median over 160 pairs, ms | Median paired change |
| --- | ---: | ---: |
| Q06 | 44.199 → 43.361 | −1.23% |
| Q28 | 69.842 → 69.566 | −0.51% |
| Q36 | 20.053 → 19.758 | −1.52% |

The increases did not persist across restarts. The aggregate results
and these repeat checks show no consistent slowdown on the tested data.
Small changes below the observed timing variation remain possible.

## Reproduction

Run `python3 check.py` here. It uses the Python standard library to verify
the paired answers, timings, plan records and output manifests inside
[measurements.zip](measurements.zip). The archive includes the actual
SQL, measurement drivers and first timed route plans. The shell scripts
record the paths of the private Docker installations. No server binary
or database is bundled.

PostgreSQL was built from `REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e` with PostGIS 3.7.0.
The 1.4 measurements used MobilityDB
[`1fa34b3`](https://github.com/MobilityDB/MobilityDB/commit/1fa34b3f24a0d6d52810a436426196e7b9b49dfb)
reporting SQL extension version 1.4.0. This is a development snapshot.
The 1.3.3 comparison used a separate database. The pg_vexec builds used
`COPT=-Werror` and the same server dependencies on an AMD Ryzen 9 9955HX3D.
Both route servers were pinned to logical CPU 18. Each query ran on one
server at a time. Pair order alternated. The final comparison overlapped
some upstream tests on separate cores. Timings exclude planning.

For a new run, extract the archive and create fresh databases with PostGIS,
MobilityDB, vexec and vexec_postgis. Preload
`postgis-3,vexec_postgis,vexec`. Run the following commands from the extracted
directory against each installation, using server-readable CSV paths from
[the MobilityDB example data](https://github.com/MobilityDB/MobilityDB/tree/1fa34b3f24a0d6d52810a436426196e7b9b49dfb/meos/examples/data).
[Fixture digests](../2026-12-22-mobilitydb/README.md#reproduction)
identify the two inputs.

```sh
psql -X -v ON_ERROR_STOP=1 -d m14 \
  -v berlin_csv=/data/berlinmod_trips.csv -v ais_csv=/data/ais_trips_longest.csv \
  -f load-berlin.sql -f setup.sql -f load-ais.sql -f fixture.sql -f external.sql \
  -c 'ALTER DATABASE m14 SET search_path=mobility_bench,public'
```

Point `bench.py` at the two PostgreSQL socket directories. The recorded
paths are `/tmp/m3` for the baseline and `/tmp/m1` for the candidate.
Use a new result directory for each run.

```sh
python3 bench.py rerun 5 q5 sub5 ais_long ais_short zeros external diagonal parallel cross stress
python3 bench.py pairs 0 positive_all ais_each positive_many
```

The driver compares unrounded output before taking measurements with
`EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)`, AUTO, JIT off,
128 MB work_mem and parallel gather disabled. Zero repetitions performs
the answer comparison alone. The `low` series used 64 kB work_mem.
The separate extension tests use [the project SQL](../../../test/vexec/mobilitydb.sql).
The [PostgreSQL](../2026-12-13-duckdb-in/postgres.py) and
[PostGIS](../2026-12-13-duckdb-comparisons/active.py) runners are in the
repository.
