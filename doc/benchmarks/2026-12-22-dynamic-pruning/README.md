# Dynamic GeoParquet pruning on one PostgreSQL server

For queries with a time range and a geometry from a subquery, **keep both
conditions in WHERE**. This was the most effective executor change in the
selective trip scan. On the final build the warm median with eight workers
fell from 217.94 to 10.36 ms. Without workers, the first implementation
cut 1,457.04 to 19.66 ms. Both found 81 trips.

```sql
SELECT count(*)
FROM lake.trip AS t
WHERE t.t_pickuptime >= timestamp '1996-01-01'
  AND t.t_pickuptime <  timestamp '1997-01-01'
  AND ST_Intersects(t.t_pickuploc,
        (SELECT z_boundary FROM regions WHERE z_name = 'Coconino County' LIMIT 1));
```

Use `EXPLAIN (ANALYZE, TIMING OFF)` to check the chosen plan and the
spatial counters. The first scan can still need all the WKB. If most
groups overlap, try spatial ordering on a separate copy and include
date-only queries in the comparison.

## What changed

The control is `ec521cb`. Each row compares that control to the build at
the listed step. The order of the two arms alternated. Times are median
execution milliseconds after warm-up, excluding planning. A worker count
of zero means serial execution.

| Change | Query | Mode | Workers | Pairs | Control | Candidate |
|---|---|---|---:|---:|---:|---:|
| P0 `ee4838a` | County and year | AUTO | 8 | 7 | 233.222 | 10.758 |
| | County and year | AUTO | 0 | 5 | 1457.043 | 19.659 |
| | County and year | FORCE | 0 | 5 | 596.133 | 22.165 |
| | County and year | FORCE | 8 | 7 | 84.677 | 9.387 |
| P0 `e8d829e` | 33-region left join | AUTO | 0 | 5 | 874.251 | 405.365 |
| | 64-region left join | AUTO | 0 | 5 | 878.016 | 525.255 |
| P1 `155bfe6` | Distance from a point, 210 hits | AUTO | 8 | 5 | 305.751 | 21.021 |
| | Same radius and year, 22 hits | AUTO | 8 | 5 | 234.319 | 12.437 |
| | Distance from a point | FORCE | 0 | 5 | 1365.532 | 78.328 |
| P1 `0bf7695` | Covering, narrow window | FORCE | 0 | 7 | 113.333 | 36.877 |
| | Covering, entire extent | FORCE | 0 | 7 | 275.593 | 273.528 |
| P1 `df555b8` | 8-region left join with a trip date filter | AUTO | 0 | 5 | 653.539 | 126.673 |
| | Same filter with 33 regions | AUTO | 0 | 5 | 670.294 | 257.212 |
| P1 `612b27e` | Final build with counters, county and year | AUTO | 8 | 5 | 217.942 | 10.363 |
| | Final build, distance | AUTO | 8 | 5 | 301.628 | 17.035 |
| | Final build, 33-region left join | AUTO | 0 | 5 | 915.071 | 382.024 |

The trip files contain six million SpatialBench SF1 points in 92 groups,
ordered by pickup longitude within each file. The reference layer contains
156,095 zones. Only required top-level predicates qualify. The additional
comparisons require same-type constants and built-in B-tree operators on
integers, dates or timestamps. An OR arm, cast, user function or volatile
sibling cannot supply this proof. The exact predicate stays in the query.
The distance path uses a constant finite nonnegative radius, an XY point
column and a point or axis-aligned rectangle with the same positive SRID.

In AUTO the combined query switched from Seq Scan to VecScan. In FORCE
both used VecScan. Before warming the validation cache the first AUTO runs
were 250.88 and 242.40 ms, both Seq Scans. This measures validation state,
not a cold OS page cache. Serial FORCE telemetry showed 92 versus 3 groups
read. The final scan counters accounted for one group before InitPlan
resolution, 89 skipped and two overlapping. With eight workers the counts
were 0, 90 and 2. Ten changing regions, NULL and an empty polygon matched
the reference counts. The counters measure visibility into the work and
are not credited with a speedup.

The packed-tree check retained separate bounds at 32 rows and reduced
the 33-region scan from 84 to 35 groups. At 64 regions it reduced 84 to
47 groups and preserved all 252 matches. With eight regions and a date
filter it skipped 75 groups. Each join result was compared with the
control, including regions without hits. A separate integration test
compares the two directions of EXCEPT ALL and exercises a gap inside the
tree root.

The covering test uses 16 groups of 65,536 points with repeating extents.
Each group overlaps the narrow query. After the first group the runtime
box ruled out 982,935 physical rows across the other 15 groups. Missing
bounds keep their rows. A window containing a group's full extent avoids
decoding the covering columns.

## P2 file layout

Commit `3fcff3f` adds an [offline writer](../../../modules/vexec_parquet/tools/cluster_geoparquet.py).
It processes one in-memory GeoParquet 1.x file with planar WKB and the
default CRS. No table storage defaults change. Its score counts candidate
groups for 128 reproducible windows unless the user supplies windows.
The score does not include time predicates or estimate latency.

We sampled 524,288 trips from the first SF1 file and wrote 64 groups of
8,192 rows per file. Each output was sorted back by trip ID and compared
to the input. Every group had GeoStatistics. The randomly ordered input
scored 8,188 group-window intersections. Morton scored 545 and Hilbert
402. Automatic selection chose Hilbert and took 0.46 s to write the file,
versus 0.23 s to write in input order in this single run. For longitude
order the scores were 375, 507 and 386, so the tool kept that order.

Five paired serial FORCE runs per window used the same candidate engine
and different files. The windows were independent of those used for
scoring. Counts and sums of trip IDs matched for every layout.

| Window | Random | Morton | Hilbert | Auto from random | Time order | Auto from time |
|---|---:|---:|---:|---:|---:|---:|
| Arizona | 75.922 | 4.586 | 3.491 | 3.507 | 75.620 | 3.561 |
| New York | 75.795 | 5.560 | 4.666 | 4.603 | 76.743 | 4.769 |
| London | 74.747 | 5.710 | 3.683 | 3.616 | 76.176 | 3.667 |
| World | 162.693 | 156.146 | 158.191 | 156.139 | 164.654 | 156.805 |

**Keep time order for date-dominated workloads.** January 1996 alone
returned the same 6,235 trips in 0.474 ms on time order and 10.259 ms
on Hilbert order in 11 pairs. An automatic spatial score cannot protect
that workload. The existing longitude order was already effective for
these queries, with medians of 2.46 to 3.78 ms.

### Controls for the combined predicate

With the same Arizona window and the 1996 filter, all four layouts
returned four rows and the same sum of trip IDs as native PostgreSQL.
Five paired serial FORCE runs compared the starting and final engines
on each file. The time-sorted file took 13.429 and 13.661 ms, and the
random file 64.639 and 61.307 ms. Neither allowed a spatial group skip.
The clustered file dropped from 54.628 to 3.177 ms locally. On loopback
Moto S3 the first scans took 410.528 and 408.244 ms, with 63 groups
awaiting validation after one group before parameter resolution.
Warmed times dropped from 401.742 to 20.495 ms with 61 groups skipped.
These emulator measurements do not predict cloud latency.

The first FORCE test of a world window plus the year took 102.071 and
105.076 ms in seven pairs. A 17-pair repeat took 112.692 and 110.611 ms.
For the unchanged 32-region case the first five pairs took 356.669 and
367.243 ms, the next 13 took 368.180 and 369.943 ms. Both builds skipped
57 groups in this case. These controls provide no evidence of a gain.

## Regression comparisons

PostgreSQL 19.0 REL_19_STABLE `29552d60514c85a069245110f3754f21ea8be32e`,
PostGIS 3.7.0, GEOS 3.13.1 and Arrow 26. Both builds used the same
PostgreSQL source and PostGIS configuration. PostgreSQL used the 243-test
schedule. PostGIS used the core geometry build without raster, topology or
SFCGAL, 137 result files plus two uninstall checks. Each mode ran one
warm-up pair and three measured pairs. PostgreSQL times are wall clock.
PostGIS times are the sum of active tests.

| Suite | Mode | Control ms | Final ms | Median of paired changes |
|---|---|---:|---:|---:|
| PostgreSQL | OFF | 4979.990 | 4904.888 | −0.83% |
| PostgreSQL | AUTO | 5037.890 | 4859.232 | −3.60% |
| PostgreSQL | FORCE | 5261.597 | 5142.317 | +0.19% |
| PostGIS | OFF | 7049.762 | 7009.273 | −0.40% |
| PostGIS | AUTO | 7148.467 | 7061.209 | −1.03% |
| PostGIS | FORCE | 6444.007 | 6383.954 | +0.80% |

All paired outputs matched. Compared with stock expectations, both builds
had 0/31/86 PostgreSQL differences and 0/3/9 PostGIS differences in
OFF/AUTO/FORCE. The comparison checks for changes relative to the starting
revision. The separate extension suites passed 61 core, 23 Parquet, 16
PostGIS pack and 12 metamorphic tests. The offline tool passed four tests.

### ClickBench 10M

Both databases contained the same 10,000,000 Parquet rows. Each server
used CPUs 0–15, 2 GB shared buffers, JIT off and up to 16 workers. All
43 query answer hashes matched in AUTO and FORCE. Answer checks sort
the result rows and break LIMIT ties deterministically, including Q18.
Timed runs use the original SQL. The per-query comparisons matched on
plan signatures and launched workers, 41 queries with 16 workers and
two serial queries.

Each pass sums executor time for all 43 queries. We alternated the
order within pairs, ran an initial series, swapped builds between data
directories and restored the original placement for a longer series.
Every series excludes one warm-up pair. The pooled paired statistic
compares each run with its contemporary control.

| Series | Mode | Pairs | Control ms | Final ms | Median of paired changes |
|---|---|---:|---:|---:|---:|
| Initial | AUTO | 7 | 1910.584 | 1911.196 | +1.41% |
| Swapped | AUTO | 9 | 2012.256 | 1983.984 | −0.69% |
| Restored | AUTO | 11 | 2159.320 | 2167.785 | +0.67% |
| Initial | FORCE | 7 | 1908.917 | 1919.996 | +3.18% |
| Swapped | FORCE | 9 | 2065.927 | 2081.719 | +2.07% |
| Restored | FORCE | 21 | 2083.653 | 2095.217 | −0.18% |

**A small slowdown remains possible.** The median paired change was
+0.43% over 27 AUTO pairs and +0.31% over 37 FORCE pairs. Approximate
95% order-statistic intervals for the paired medians span −1.04% to
+1.64% and −1.01% to +1.95%. These intervals assume independent
pairs on a machine shared across runs. The ratio of the two pooled
medians was +1.33% and +0.82% respectively. These timings cannot
establish strict equivalence.

The archive also includes follow-ups on variable individual queries,
with 31 or 101 pairs per query. For example, AUTO Q25 went from
20.306 to 22.133 ms in the 31-pair series and from 21.864 to 20.966 ms
in the 101-pair series. AUTO Q30 went from 5.825 to 6.194 ms in one
101-pair run and from 6.235 to 5.279 ms after swapping placements.
FORCE Q30 went from 6.073 to 6.077 ms and then from 5.319 to
6.305 ms. The last FORCE Q01 comparison went from 6 to 7 microseconds.
To reduce the effect of timer resolution, we also ran blocks of 2,000
cached count queries in PL/pgSQL without EXPLAIN. In 31 pairs the
median cost per query went from 4.410 to 4.427 microseconds in AUTO
and from 4.427 to 4.409 in FORCE. The checker prints follow-ups
separately from complete passes.

### Rechecking the measurements

Run `python3 check.py` beside [measurements.zip](measurements.zip).
The standard-library checker validates paired answers, worker counts,
plan signatures, test manifests, pruning counters and timing samples.
The archive contains SQL, plans for the spatial cases, per-trial times,
result hashes, test summaries, input hashes and the drivers. It excludes
datasets, server binaries, credentials for live services and server logs.

For a fresh run, use a disposable Linux environment. The drivers assume
the test image `pg_accel/vexec-dev:postgis370-verify` with Arrow, the source
checkout mounted read-only at `/src`, extracted scripts in `/study`, 6 GB
of shared memory and logical CPUs 0 through 19 available. The inputs
listed in `inputs.sha256` are local prerequisites. Check the server commit
with `git get-tar-commit-id < results/chbenchmark-20261218/pg.tar`.

1. Extract `git archive ec521cb modules include Makefile` into the study
   directory. Put `click-setup.sql` beside the input hits file. Run
   `bash build.sh` and then `bash rebuild.sh clean` with the desired
   revision in the source mount. They create separate installations
   and cloned databases. Source `/study/env` before running the drivers.
2. For the date and join runs use `p0.sh` and
   `python3 benchmark.py joins 5 0 auto n32 n33 n64`. The extra FORCE
   run and telemetry are in `extra.sh` after a successful `p0test.exit`.
   The other case names are keys in `benchmark.py`. For example,
   `python3 benchmark.py radius 5 8 auto near near_date all_near`
   runs the distance tests. Create `cover.parquet` with `cover.py`
   and run `cover.sh` before `final.sh`.
3. The local Python layout experiment uses NumPy, PyArrow 26 and
   Shapely 2. Run `layout.py` from the extracted folder at
   `results/dynamic-local-1222`, redirect stdout to `layout.jsonl` and
   expose this folder as `/study`. Run `sql_layout.py` on the candidate.
   The time-only control uses `temporal.py`. The separate
   `controls.sh` runs the broad and small-build controls, then
   `combined.py` against both builds with a loopback Moto server.
4. Run `bash suites.sh guard 3`, `bash matched.sh` and `bash verify.sh`
   in order. The wrapper `guard.sh` records exit files after
   `final.exit` appears. Then run `crossover.sh`, `focus.sh`,
   `long.sh` and `controls.sh` sequentially. Save each exit status
   under the names `cross.exit`, `focus.exit`, `long.exit` and
   `controls.exit` for the next driver. Finish with `short.sh` and
   `python3 counts.py`. Use the PostgreSQL and PostGIS drivers in the adjacent December 13 benchmark directories.
   The only external storage API exercised here is a local S3 emulator.
