# Spatial joins and GeoParquet pruning on one PostgreSQL server

**Use runtime group pruning for selective map windows and small sets of
regions. Keep an existing GiST on the points for repeated full-layer
reports.** On these six million trips, looking up one county went from
253 ms to 11 ms. The new direct file join handles all 156,095 zones at
128 MB, but an indexed copy still wins by a wide margin.

## What changed

| Commit | Experiment | Before | After |
| --- | --- | ---: | ---: |
| `b1e6319` | Unindexed heap, 800 districts left joined to 24,000 events | 1,803 ms | 9.6 ms |
| `5fb8ce5` | All-file Q10 with 128 MB of work memory | timed out beyond 100 s | 39.4 s |
| `5cb4164` | Three regions left joined to six million file points, same join with source pruning off and on | 892 ms | 41 ms |
| `8689d11` | SF1 Q2 with a scalar subquery and up to eight workers | 252.9 ms | 11.4 ms |
| `b8f7394` | Two explicit spatial joins on 24,000 routes and 811 district rows | 1,500 ms | 23.7 ms |

Times are medians of alternating warm executions, except the Q10
capacity experiment. The baseline is `c717ea0` for the first join
and Q2. The capacity experiment starts with the new left join. The
source pruning experiment toggles `vexec.enable_source_join_keys` on
the same build. The chain compares the fourth and fifth builds.
There are no distributed workers. Parallel cases use PostgreSQL workers
on the same machine.

### Preserve unmatched regions

The first build replaces a nested loop with a block-local spatial index.
The test counts matching event IDs per physical district. Both builds
returned the same 800 groups. At 64 kB, the median was 2,039 versus
17.2 ms. An inner join with a generic same-SRID geometry column went
from 1,552 to 8.8 ms. Each case has three measured pairs in
`first.csv`. The [PostGIS regression test](../../../modules/vexec_postgis/test/sql/spatial_join.sql)
checks both directions of `EXCEPT ALL`, including duplicate rows, holes,
boundaries, empty shapes, NULLs and spill.

### Keep wide polygons resident

The original row limit could fill a block with more polygon data than
would fit in memory. Fetching spilled rows repeatedly made the all-file
query time out. With 4 GB it completed in 22.5 s. At 128 MB, limiting
projected tuple bytes to roughly one third, one half and two fifths of
the budget took 47.2, 43.7 and 39.4 seconds respectively. The last
setting built 26 blocks with no spilled rows. One run per setting is
enough to identify a feasible setting but cannot establish an optimum.

The final build took 44.5 s in a separate run that stored the top 100
rows in a temporary table. It formed 3,186,042 joined rows from
7,297,710 box candidates. All 100 results matched the SF1 reference
including order, counts and intervals, allowing a relative tolerance
of 1e-12 for mean distance. See `direct-final.plan` and
`direct-final.csv`. The timeout is from the first implementation.
There is no completed all-file Q10 baseline on `c717ea0`.

### Avoid decoding points outside the query

For Coconino, Yavapai and Gila counties the exact counts were 541,
292 and 39. Adding the left join alone changed the median from
3,138 to 897 ms. Passing build bounds to the reader skipped 88 of
92 validated groups. The seven-pair comparison above was repeated
with a median of 969 versus 44 ms. An end-to-end comparison against
`c717ea0` took 3,549 versus 47 ms over five pairs. The three regions
are already in a small PostGIS table. This differs from Q6, which
also discovers regions in a large file and uses an indexed trip copy.

For `ST_Intersects` with an executor parameter, the exact predicate
remains in the scan. PostgreSQL supplies the window lazily. The reader
can skip only validated groups and forgets the old window on rescan.
The serial comparison using a three-row lookup table took 1,942 versus
28 ms. In FORCE with up to eight workers it took 115 versus 11.5 ms.
A world window retained all six million points and took 324 versus
237 ms in AUTO and 226 versus 228 ms in FORCE. These are warm
measurements. An initial read can still be needed for WKB validation.
The [GeoParquet tests](../../../modules/vexec_parquet/test/sql/geo.sql)
cover changed, NULL, empty and wrong-SRID parameters, a shadow function
and malformed WKB.

### Feed one inner spatial join into another

The chained plan passes route columns to the next box tree and keeps
all matching pickup and drop-off pairs. Both plans returned 15,975
pairs, 15,852 between different district IDs. The fixture includes
duplicate route IDs and overlapping district rows. With 64 kB the
median dropped from 1,858 to 44.9 ms. The measured query uses
`count(*) FILTER (WHERE a.id <> b.id)` over two explicit joins.
See [the SQL example](../../../modules/vexec_postgis/README.md#spatial-joins).
It does not automatically collapse Q11's two references to the trip
table. That rewrite would change the answer for duplicate trip IDs.

## Indexed controls

Five pairs in `sf.csv` use the SF1 queries from the
[containment study](../2026-12-16-spatialbench-containment/edge-tree.md).
Q2 reads the points from GeoParquet and the search region from
`idx.zone`. Q6, Q10 and Q11 read the zones from GeoParquet and the
points from an indexed heap. These times exclude loading the heap and
building indexes. `hybrid-setup.log` records those costs separately.

| Query | Baseline ms | Fourth build ms | Change |
| --- | ---: | ---: | ---: |
| Q2, one county | 252.9 | 11.4 | −95.5% |
| Q6, three zones | 378.1 | 367.9 | −2.7% |
| Q10, all zones | 1,818.7 | 1,836.5 | +1.0% |
| Q11, cross-zone trips | 3,936.4 | 3,940.6 | +0.1% |

Q10 retained GiST probes. Q11 returned 176,391 pairs in both builds.
These results provide no evidence of a speedup for the two large
indexed joins.

## Regression checks

The final code is `b8f7394`. PostgreSQL 19.0 came from
`REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`.
The two installations used the same server binaries with ICU, LZ4,
Zstd and XML, no assertions and no JIT. The extensions built with
`COPT=-Werror`. PostGIS 3.7.0 was built for its core tests without
raster, topology, SFCGAL, GUI, address standardizer, interrupt tests
or protobuf.

| Whole suite, median ms | OFF before / after | AUTO before / after | FORCE before / after |
| --- | ---: | ---: | ---: |
| PostgreSQL, separate rerun | 4,779 / 4,762 | 4,801 / 4,805 | 5,001 / 4,991 |
| PostGIS, database active time | 7,089 / 6,992 | 7,390 / 7,229 | 7,820 / 7,452 |

* All 243 [PostgreSQL](../2026-12-13-duckdb-in/postgres.py)
  output files matched byte for byte for every paired run. All 137
  [PostGIS core](../2026-12-13-duckdb-comparisons/active.py)
  outputs matched, with both uninstall checks included in the 139-test
  totals. Both builds passed upstream expectations in OFF. Against
  stock expectations the same 31 and 86 PostgreSQL tests, and 3 and
  9 PostGIS tests, differed in AUTO and FORCE respectively.
* The first comparison (`guard`, fourth build, three pairs) showed
  +2.88% in PostGIS FORCE. Reversing order on the final build
  (`repeat`, four pairs) gave −4.71%. PostgreSQL AUTO and FORCE
  were +1.46% and +1.38% in this concurrent series. A separate
  PostgreSQL rerun (`isolated`, three pairs) on the original CPU set
  gave +0.08% and −0.20%. The signs and magnitudes vary between
  runs. The samples cannot rule out small performance changes.
* The final build passed 61 pg_vexec tests, 16 PostGIS pack tests
  and the [cross-extension SQL check](../../../modules/vexec_parquet/test/spatial_join.sql).
  The fourth build also passed all 23 Parquet tests including the
  local S3 fixture and 12 seeded metamorphic cases.

### ClickBench 10M

The [local Parquet fixture](../2026-12-14-clickbench-parquet/README.md)
contained 10,000,000 rows. Each build used 2 GB shared buffers, 64 MB
work memory, Arrow batches and a 16-worker limit. The driver checks
answers separately, adding tie-breakers for unordered or tied limits,
then times the original SQL with EXPLAIN ANALYZE. The query comparison
uses three alternating pairs after one warmup pair. A second comparison
alternates seven complete 43-query passes after warmup.

The fourth build (`last`) and final build (`matched`) are compared
with the original commit. An intervening run (`verified`) launched
eight workers for the baseline and sixteen for the candidate. Its
raw data is retained and excluded from timing comparisons. Both
clusters were restarted before the final matched run.

All 43 answer digests, plan signatures and launched worker counts
matched in both modes for the accepted comparisons. To check
cluster-specific effects, the two binaries then swapped data
directories for five more paired passes (`cross`). The table pools
the 12 complete passes for the final code. The last column is the
median of within-pair percentage changes. Positive means slower.

| Mode | Baseline ms | Final ms | Median change | Paired change |
| --- | ---: | ---: | ---: | ---: |
| AUTO | 2,032.5 | 2,002.3 | −1.49% | +0.02% |
| FORCE | 1,979.4 | 1,979.0 | −0.02% | −0.66% |

The sum of the 43 individual medians in the three-pair run rose from
1,952 to 2,003 ms in AUTO and 1,896 to 1,906 ms in FORCE. Eight
outliers were retested over 11 pairs after the swap. Four were tested
over another 31 pairs, followed by 101 pairs each for Q18 and Q31
after restoring the original placements. In the 101-pair run the
paired changes for Q18 and Q31 were −1.65% and −0.05% in AUTO,
+3.74% and +2.17% in FORCE. In the 31-pair run Q18 moved in the
opposite direction in both modes. Whole-suite timings show no
consistent slowdown. The individual FORCE differences remain a
source of uncertainty.

## Recheck the evidence

Run `python3 doc/benchmarks/2026-12-22-spatial-local/check.py` from the
repository root. It reads [measurements.zip](measurements.zip) using
the standard library, verifies paired coverage, comparison manifests,
plan signatures and answer checks, then prints the medians and win
counts. The spatial drivers execute and compare answers before timing
EXPLAIN ANALYZE. The repeated digest in a timing CSV identifies the
checked answer. It is not a new result comparison on every iteration.

The archive includes the SQL, plans, capacity variants, timing CSVs,
test summaries and original experiment drivers. Rebuilding requires
the server sources, PostGIS, Arrow and the datasets. `inputs.sha256`
identifies the files used. The scripts preserve the original temporary
container paths, with a read-only checkout at `/src`, results at
`/study` and disposable clusters under `/tmp`. Use fresh clusters for
reproduction. The scripts start and stop those clusters.

1. Build `c717ea0` and the selected candidate with the flags in
   `build.sh` and `rebuild.sh`. Preload `vexec_postgis,vexec,vexec_parquet`.
   Use `setup.sql` for the synthetic and file tables, and `hybrid.sh` for
   the indexed controls. `prepare-geoparquet.py` describes the original
   SF1 conversion, including sorting each trip file on pickup X and Y.
2. With baseline and candidate on `/tmp/s0` and `/tmp/s1`, run
   `python3 spatial.py final 5 region world left spill inner`,
   `python3 hybrid.py sf 5 q2 q6 q10 q11`, and
   `python3 filter.py paired 7 region` from the extracted directory.
   `chaindef.py` compares the fourth and fifth builds on `/tmp/s3` and
   `/tmp/s2` using `chain.sql`. Run it with `default-serial 3 chain spill`.
3. The regression drivers are `suites.sh`, `repeat.sh` and `isolated.sh`.
   The matched ClickBench comparison uses `matched.sh`, `crossover.sh`,
   `focus.sh` and `long.sh`. Query timing excludes planning and uses
   `TIMING OFF`. Some suites shared the host on separate CPU sets.
   The final matched ClickBench runs were scheduled separately.
