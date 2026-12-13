# OSM spatial queries on PostgreSQL 19

Baseline `d245fd3`, PostgreSQL `origin/REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0,
GEOS 3.13.1, GCC 14.2, AMD Ryzen 9 9955HX3D. All times are median
server execution milliseconds. Lower is better.

## Results with all five changes

The H3 assignment SELECT includes the spatial join, UNION to remove
duplicates and ordered arrays. All results matched native PostGIS.
Berlin is the metro extract. Moscow uses the full city file. Thailand
is partition 32767, the set of long ways that actually goes through
the special assignment stage. The other two regions exercise the same
SQL on every line in their respective extracts.

| Analyzed input | Ways | H3 join, ms | Assignment, ms | Assignment time saved |
|---|---:|---:|---:|---:|
| Berlin metro | 5,292 | 36.293 → 2.767 | 39.169 → 4.112 | 89.5% |
| Moscow city | 1,234,938 | 562.655 → 531.556 | 982.063 → 925.934 | 5.7% |
| Thailand 32767 | 12,710 | 27.160 → 24.271 | 32.629 → 29.442 | 9.8% |

The [41-pair repeat](quietd.csv) ran alone on CPU 4, with the new
build first. The [full Moscow comparison](fulld.csv) used nine pairs
on CPU 5. The original [27-pair regional run](regionald.csv) on
CPU 5 also saved 90.0% in Berlin and 7.4% in Thailand. Other tests ran
concurrently on different CPUs in that run and during the Moscow run.
The original [typed Thailand table](quiet_thaid.csv), with its array
column, took 34.206 → 31.204 ms. The [earlier comparison](thaid.csv)
gave 35.235 → 32.304 ms.

For the actual fresh import, the [final COPY FREEZE trial](stagingd.csv)
took 183.538 → 183.718 ms with the default parallel nested loop. The
extension changes alone gave no measurable improvement there.
With just the line column analyzed, CTAS plus ANALYZE took 177.982 ms.
On the final build, locally discouraging nested loops for this
assignment gave a box join and 78.828 ms. These are median wall times
over 13 rounds, excluding COPY and rollback. See [import advice](#advice-for-the-import)
for the settings and an independent run. The application and server
defaults were left unchanged.

Moscow's routing query took 203.846 → 195.700 ms and its literal
filter took 244.834 → 227.765 ms. For the smaller graph queries the
differences depended on the server and trial. See the
[final checks](#final-checks) before interpreting individual timings.

## Indexed build for a local batch of lines

One GiST search can make the 41,380-row global polygon table the
smaller input to the join. pg_vexec was already costing a
spatial join using the larger input's cardinality, but it skipped the
extent estimate if the lines alone fell below 10,000 rows.

With unmodified pg_vexec, lowering `vexec.min_rows` to 1 brought the
[Berlin assignment](potential.csv) from 39.459 to 4.453 ms. The
[scale experiment](scale.csv) showed a drawback. With one Moscow way
a nested loop took 0.013 ms and the extent plan took 0.018 ms, plus
extra planning time. The new rule keeps the global setting. Below the
threshold it considers indexed extent pruning only for at least one
batch of lines (4,096 by default), with a qualifying larger build that
would fit in memory and fewer estimated remaining polygons than lines.
The existing index and complete plan cost checks still apply.

[23 Berlin pairs](extent.csv) with both sessions on defaults for the
planner and 128 MB work_mem gave the following results.

| Query | Before | After | Time saved |
|---|---:|---:|---:|
| H3 join | 37.466 | 3.551 | 90.5% |
| Ordered H3 arrays | 38.264 | 4.948 | 87.1% |

One GiST search returned two cells. The executor checked 10,033 box
candidates and returned 5,320 pairs. With [Arrow in reverse order](extent_arrow.csv)
assignment took 39.505 → 4.542 ms. The Berlin graph query kept its
native bitmap scan (0.361 → 0.372 ms).

[Physical prefixes](scale_clean.csv) of 4,096 lines took 37.088 → 2.849 ms
in Berlin, 34.835 → 1.816 ms in Moscow and 34.272 → 10.524 ms in
Thailand. At that size planning took an extra 0.09–0.11 ms. In the
[reverse run](scale_reverse.csv) all three execution gains persisted.
The 1–1,024 row samples retained their plans. At one row the second
server was 0.012–0.018 ms slower in both orders. Use the plan and
repeat measurements for such short statements.

For similar imports, analyze the staging relation before the join and
look for one `Extent Index Searches` in EXPLAIN ANALYZE. The loader
normally creates the staging table immediately before assignment.
A fresh unanalyzed table has no histogram for this optimization.
Keep a compatible full GiST or SP-GiST index on the cells. The runtime
scan uses all visible lines, including outliers added after ANALYZE.

The core passed 50 installcheck tests, 12 metamorphic cases (seed 1949)
and PostgreSQL's 243-test parallel schedule separately with vexec
installed, off and in explain mode. The pack passed 14 tests including
the new threshold checks. The 382 nonspatial queries kept their plans and
answers. Median candidate/baseline ratios were 1.0023 on [CPU 4](general1.csv)
and 0.9977 [reversed on CPU 6](general1rev.csv). Only `length` was
over 2% slower in both. Repeating it for 151 pairs gave
[+0.7%](length1.csv) and [+0.4%](length1rev.csv).

## Reproduction

Use the [regional setup and data hashes](../2026-12-12-three-regions/README.md#reproduction).
All four input checksums matched. The two query sources and loader
schema in `openstreetmap_h3` at `6c8e5223c238` were unchanged from the
earlier fixture. Data © OpenStreetMap contributors. Berlin covers metro
infrastructure (5,292 ways), Moscow the city extract (1,234,938 lines)
and Thailand the loader's special partition 32767 (12,710 ways).
The graph query uses the routing predicate, partial index and fixed
test windows described in the regional setup. Assignment measures
the SELECT, including UNION and ordered arrays. Only Thailand's
special partition normally goes through this stage.

Build the default extensions with PGXS, COPT=-Werror, without the
experimental grid. Clone one stopped, analyzed database for each
build. Set PGUSER and PGDATABASE to postgres. Use the same PID namespace
as the server for CPU affinity. Run from this directory, using private
socket directories below. Both regional drivers compare sorted rows
including duplicates to native PostGIS. They alternate execution order
after two warmup pairs and time EXPLAIN ANALYZE with node timing off.
The scale driver disables synchronized sequential scans to sample the
same heap prefix in each clone. CSV columns follow argument order,
including in reversed trials.

```sh
a=/work/s0  # baseline
b=/work/s1  # indexed extent change only
c=/work/s1a # fresh clone of the same build
r=../2026-12-12-three-regions/bench.py
g=../2026-12-12-aggregate-kernels/bench.py
python3 "$r" "$a" "$a" --cpu 5 --pairs 13 --cities berlin --after-min-rows 1 --queries pairs assignment
python3 scale.py "$a" "$a" --lower-threshold
python3 scale.py "$a" "$c" --pairs 21
python3 scale.py "$c" "$a" --cpu 6 --pairs 21
python3 "$r" "$a" "$b" --cpu 5 --pairs 23 --cities berlin --queries pairs assignment graph filter
python3 "$r" "$b" "$a" --cpu 6 --pairs 17 --layout arrow --cities berlin --queries assignment pairs
python3 "$g" "$a" "$b" --cpu 4 --pairs 19 --modes auto
python3 "$g" "$b" "$a" --cpu 6 --pairs 19 --modes auto
python3 "$g" "$a" "$b" --cpu 5 --pairs 151 --modes auto --queries length
python3 "$g" "$b" "$a" --cpu 4 --pairs 151 --modes auto --queries length
```

## Bounding whole edge chains

I tested whether pg_vexec could count the crossings of an entire
chain of edges at once. The prepared index already checks Y bounds.
When every edge is left of the probe envelope, the horizontal ray
cannot hit it. When every edge is right of the envelope, the signed
count for edge AB is
`(B.y > y) - (A.y > y)`. Summing cancels the interior vertices. Strict
separation is required. The ordinary checks still handle overlapping
boxes. A sampled line vertex can use the same test with a zero-area
envelope. This shortcut applies only to the existing certified XY shells.

The [full Moscow run](moscow4.csv) compared the indexed extent change
alone (`a7de745`) with the compact range implementation. Both used the
same vexec.so. Each row has nine measured pairs, with native results
checked first.

| Query | Before | After | Time saved |
|---|---:|---:|---:|
| Routing graph | 201.274 | 189.437 | 5.9% |
| Literal filter | 263.636 | 222.161 | 15.7% |
| H3 join | 547.488 | 486.749 | 11.1% |
| Ordered H3 arrays | 975.942 | 909.185 | 6.8% |

Three experiments on the [38,960-way Moscow sample and other extracts](trial4.csv)
used the same windows and SQL. Only the last implementation ships.

| Trial | Bytes per node on x86-64 | Moscow sample join | Thailand filter |
|---|---:|---:|---:|
| [2](trial2.csv), double X bounds also used for point queries | 48 | 12.752 → 10.932 | 7.443 → 7.159 |
| [3](trial3.csv), indices of extreme vertices, lines only | 32 | 12.772 → 11.064 | 7.491 → 7.139 |
| [4](trial4.csv), outward-rounded float X bounds, lines only | 32 | 12.578 → 10.513 | 7.498 → 7.138 |

The float version keeps the same allocation by using 16-bit vertex
indices. The serialized size cap of 1 MiB includes the header and each
vertex needs at least 16 bytes. Out-of-float-range extrema disable the
respective prune. The point predicate keeps its determinant checks.
The pack passed all 14 tests, including reversed ring orientation and
vertices closer than a float interval. The [differential check](../2026-12-12-osm-refinement/verify.sql)
matched 48,648 results on 49,152 lines in each layout.

The [first](guard2.csv) and [second](guard3.csv) prototypes showed
slower fresh and 4 MB Thailand loads. Neither slowdown persisted with
the servers [reversed for 2](guard2rev.csv) or [reversed for 3](guard3rev.csv).
For trial 4 the analyzed loader moved by under 0.5% in
[both](guard4.csv) [orders](guard4rev.csv). The 4 MB loader took
3.3% and 1.1% longer, so I repeated it for 61 pairs. The repeat took
[65.053 → 65.233 ms](guard4repeat.csv) and [55.590 → 55.811 ms](guard4repeat_rev.csv).
The analyzed join alone was 0.7% and 1.8% slower in those repeats.
There is no clear Thailand assignment win from the edge index alone.

Run these commands with the socket variables defined above.

```sh
d=/work/s4
t=../2026-12-12-osm-spatial/bench.py
python3 "$r" "$c" "$d" --cpu 5 --pairs 15 --queries filter graph pairs assignment
python3 "$r" "$c" "$d" --cpu 4 --pairs 9 --cities moscow
python3 "$t" "$c" "$d" --cpu 5 --pairs 17 --queries pt mids centres scratch pairs loader fresh_loader loader:4 bbox coord
python3 "$t" "$d" "$c" --cpu 6 --pairs 33 --queries fresh_loader pairs loader loader:4 centres pt mids
python3 "$t" "$c" "$d" --cpu 7 --pairs 61 --queries loader:4 pairs
python3 "$t" "$d" "$c" --cpu 4 --pairs 61 --queries loader:4 pairs
psql -X -h "$d" -f ../2026-12-12-osm-refinement/verify.sql
```

## Reusing toasted lines

PostgreSQL resets its per-tuple memory after each pair. A single
spatial probe could therefore fetch and expand the same compressed
or externally stored way for every candidate polygon.
[Counting repeated bytes](reuse.sql)
on Thailand gives 1,597 LZ4-compressed ways with 3,265 matches and
14,153,280 bytes of repeated uncompressed geometry in those matches
alone. This is a measure of opportunity, excluding nonmatching candidates.

For inner joins with type-selected build preparation, retain at most
one expanded probe key when at least two boxes match. Charge its
allocation against the remaining block budget before detoasting and
cap the input at 1 MiB uncompressed. Only the predicate slot sees
the copy. A suspended batch keeps its key and the next probe releases
it. A block reset also drops the key. The regression test exercises
100 external probes, inline probes, NULLs, multiple candidate batches,
projection and PostGIS rechecks.

On the original analyzed loader table, [before](probe_before.txt) and
[after](probe_after.txt) had the same 29,459 candidates, 28,110 prepared
decisions, 1,349 exact checks and 25,713 returned pairs. The latter
cached 1,652 probes. Shared buffer accesses fell from 19,171 to 14,356.
Comparing just this change against `f78c941`, the [29-pair run](reuse.csv)
reduced join time from 27.971 to 25.199 ms and the assignment SELECT
from 33.933 to 30.682 ms. The [31-pair reverse run](guard7rev.csv)
saved 11.4% and 9.3% respectively. The fresh and 4 MB plans indexed
the ways, so the new cache was inactive. They were 5.3% and 2.6%
slower in the first comparison and 1.3% slower and 0.5% faster
in the second. See the library swaps below.

### Three spatial changes together

The [regional run](regional.csv) used 27 pairs, the [Moscow run](full.csv)
nine. These compare `d245fd3` with all three spatial changes.
[Arrow](arrow7.csv) and the [Arrow repeat](arrow_repeat.csv) use the
same result checks. All outputs matched native PostGIS.

| Query | Before | After | Time saved |
|---|---:|---:|---:|
| Berlin H3 assignment | 38.251 | 4.743 | 87.6% |
| Moscow H3 assignment | 907.903 | 874.366 | 3.7% |
| Moscow H3 join | 510.549 | 470.234 | 7.9% |
| Moscow literal filter | 229.148 | 205.746 | 10.2% |
| Moscow graph | 187.655 | 183.455 | 2.2% |
| Thailand H3 assignment | 32.744 | 29.492 | 9.9% |
| Thailand H3 join | 27.243 | 24.146 | 11.4% |

The [Thailand controls](thai.csv) and [reverse](thai_reverse.csv) kept
the original array column. The fresh SELECT was 0.4% slower and 0.1%
faster. At 4 MB assignment was 0.9% and 1.0% faster. A separate graph
measurement gave 6.088 → 6.592 ms for Thailand and 0.364 → 0.379 ms for
Berlin. After [swapping both extension libraries](swaps.csv) between
two installations, the median of four candidate/baseline ratios was
0.958 for the Thailand graph, 1.001 for Berlin, 1.007 for fresh
Thailand assignment, 1.003 at 4 MB and 0.918 for analyzed assignment.
Timing variation in the short graph and fresh queries exceeded those
differences and the slower times did not consistently follow the library.

### Advice for the import

The real staging table is fresh. At 128 MB work_mem, random_page_cost
1.1 and up to six parallel workers, the [COPY FREEZE trial](staging.csv)
kept a parallel nested loop on both builds. The median wall time for
the initial assignment CTAS, excluding COPY and rollback, was 170.845 →
171.879 ms. Analyzing only the line column cost 21.942 ms and still
left a nested loop, with 169.462 ms total. Test a transaction-local
`enable_nestloop=off` around just this assignment statement and restore
the previous value immediately afterwards. That gave a SpatialBoxJoin
and 73.994 ms on the same build. Most of that gain was plan selection.
[Holding the box plan fixed](load.txt) gave server times of 73.507 →
70.580 ms and 76.876 → 74.574 ms with duplicate existing assignments.
The tests compared the ordered arrays against native answers. The
experiment changed no application SQL or server defaults.

### Regression checks and reproduction

All 50 core, 12 metamorphic and 14 pack tests passed. PostgreSQL's
243 tests passed in each of installed, off and explain modes. In the
[PostGIS 3.7.0 suite](release.csv) the builds gave identical outputs
within every mode. Of 139 checks including two uninstall checks,
auto had three expected-plan differences, force nine and off zero on
each build. Replacing only the two vector scan node names gave exact
agreement with off on all 137 captured outputs. Wall times varied with
run order. For auto, medians in seconds were 7.598 → 7.777 and 7.600 →
7.543 reversed. For force they were 7.413 → 7.651 and 8.438 → 7.907.
These short runs check correctness and are insufficient for small
suite-wide timing claims.

The [382-query control](general7.csv) and [reverse](general7rev.csv)
kept the same answers and plan names. Their median time ratios were
1.0043 and 1.0000. I repeated sensitive cases after swapping the
libraries. The [swap measurements](swaps.csv) put `lazy` and
`scan_count` within 0.4% of baseline at the median. The short
`series_mod4_n1` case still took 1–2 microseconds longer across all
four 401-pair repeats, prompting a separate series experiment.

The following commands use the variables above and the same private
socket layout. For the [PostGIS runner](../2026-12-12-osm-refinement/postgis.py)
use the earlier release setup with the servers on CPU 10 and the runner
on CPU 11. Run two measured pairs in each enabled mode and one off,
then three in each enabled mode with hosts reversed.

```sh
e=/work/s7
psql -X -h "$d" -f reuse.sql
psql -X -h "$e" -f reuse.sql
python3 "$t" "$d" "$e" --cpu 5 --pairs 29 --queries pairs loader delta_loader fresh_loader loader:4
python3 "$t" "$e" "$d" --cpu 4 --pairs 31 --queries pairs loader delta_loader fresh_loader loader:4
python3 "$r" "$a" "$e" --cpu 5 --pairs 9 --cities moscow
python3 "$r" "$a" "$e" --cpu 5 --pairs 27 --queries pairs assignment graph filter rect bbox
python3 "$r" "$e" "$a" --cpu 6 --layout arrow --pairs 27 --queries pairs assignment graph filter
python3 "$r" "$a" "$e" --cpu 4 --layout arrow --pairs 51 --cities thailand --queries graph filter
python3 "$t" "$a" "$e" --cpu 5 --pairs 29 --queries pairs loader fresh_loader loader:4 delta_loader pt mids centres scratch bbox coord
python3 "$t" "$e" "$a" --cpu 6 --pairs 29 --queries fresh_loader loader:4 pairs loader delta_loader
python3 staging.py "$a" "$e"
python3 ../2026-12-12-osm-spatial/load.py "$a" "$e" --pairs 13 --no-nestloop
python3 "$g" "$a" "$e" --cpu 4 --pairs 23 --modes auto
python3 "$g" "$e" "$a" --cpu 6 --pairs 23 --modes auto
```

For each swap trial start with two stopped servers x and y. Copy
`vexec.so` and `vexec_postgis.so` together from build 0 (baseline)
or 7 (three spatial changes) per the x and y columns. Restart both
servers, run the indicated queries with x first and y second, then
stop both before changing libraries. Trial 5 uses two baselines.
Use the regional driver for graph, the Thailand driver for fresh and
the general driver in auto mode for check and short. The general
controls use fresh databases with vexec installed and 384 MB shared
buffers. Discard runs where two timing drivers share a pinned CPU.

## Integer series

The series control prompted a closer look at how pg_vexec fills
a contiguous batch using unsigned arithmetic. Splitting the loop
into groups of eight and a scalar tail [saved at most 2.1%](seriesa.csv).
I discarded that trial.

PostgreSQL exposes `CFLAGS_VECTORIZE` for selected objects including
numeric.o. Giving series.o the same optional flags as aggtrans.o added
`-ftree-vectorize` to the default GCC 14.2 build. With this flag
`objdump -d exec/series.o` showed packed `paddd` and `paddq` in the
fills. The loop source, endpoint tests and overflow handling are
unchanged. Clean the object before measuring a Makefile change.

The [forward](seriesb.csv) and [reverse](seriesbrev.csv) runs each used
71 pairs of 150,000 rows against the three spatial changes (`e6581b3`).
Times below are ordered by build in both columns.

| Query | CPU 4 forward, ms | CPU 4 reverse, ms |
|---|---:|---:|
| int4 remainder by -1 | 0.098 → 0.078 | 0.093 → 0.073 |
| Affine expression | 0.084 → 0.063 | 0.079 → 0.062 |
| int4 minimum and maximum | 0.197 → 0.178 | 0.185 → 0.167 |
| int8 sum and average | 0.089 → 0.085 | 0.084 → 0.080 |

All 50 core, 12 metamorphic and 14 pack checks passed, as did all
three modes of the PostgreSQL 243-test suite. Two initial runs against
`d245fd3` had median time ratios of 1.017 and 1.007 across 382 controls.
I repeated the full set with [four library swaps](swapb_summary.csv).
For each query take the median of the four build/baseline time ratios.
Their median was 1.0012 and geometric mean 0.9861. The int4 remainder by
-1 took 20.2% less time. One query, `i4_sparse`, took over 2% longer on
every swap. [Longer trials](sparseb_summary.csv) confirmed a 2.0% median
slowdown for that query, which has no series in its timed plan. The
same-build control gave 0.744 ms on both servers. This prompted a
separate comparison kernel experiment.

Use these commands with the socket and driver variables above.

```sh
s=/work/sb
q='series_mod4_n1 series_mod4_1 series_mod8_n1 series_mod8_128 series_affine series_min series_i8 series_down lazy scan_count length'
python3 "$g" "$e" "$s" --cpu 4 --pairs 71 --modes auto --queries $q
python3 "$g" "$s" "$e" --cpu 4 --pairs 71 --modes auto --queries $q
```

For the summary CSVs use the swap procedure above. Use baseline/build
on x/y, then build/baseline twice, then baseline/build. Set CPU to
3, 2, 3, 2 respectively, with 17 pairs of the entire general suite in
auto mode or 401 pairs for the five named sparse controls. The fifth
sparse trial uses two baseline libraries on CPU 3. Each pair of time
columns is reordered to show the baseline first. Ratios exclude trial 5.

## Packing signed integer comparisons

The slow control was `min(a) FILTER (WHERE k<7), max(a) FILTER (WHERE
k>30)` on 150,000 rows. Both filters compare a signed four-byte
column with a constant. The GCC 14.2 assembly showed a sequence of
unpacks to narrow the comparison lanes, stores to a 64-byte array
and a second loop reading it back into a bit mask. A [16-byte
array experiment](cmpc.csv) saved just 0.8% for `i4_sparse`.

The SSE2 implementation takes advantage of comparisons already
returning all zeros or all ones. Both signed saturation steps preserve
these values. A movemask gives 16 bits, and one XOR per 64-bit word
handles the complemented operators. This applies to signed four-byte
values with a right constant, including dates in a common epoch.
The scalar tail, mixed widths, two columns, two constants and other
platforms use their previous paths.

Compared with `4dda77f` in [81 pairs](cmpd.csv), filtered int4 min/max
took 0.738 → 0.695 ms and two aggregates filtered by the sign of
a hash took 0.569 → 0.524 ms. [Reversing the builds](cmpdb.csv)
on CPU 6 gave 0.793 → 0.758 ms and 0.630 → 0.596 ms respectively.
The [reverse baseline trial](cmpdrev.csv) used `d245fd3` as control.

### Final checks

All 50 core tests and 12 metamorphic cases passed with SSE2 and again
with just k_compare.o rebuilt using `COPT="-Werror -U__SSE2__"` to
exercise the portable implementation. The new scan checks compare
all six operators with native PostgreSQL in both layouts, including
NULLs, signed endpoints, dates and a partial final word. The pack
passed 14 tests, and the 49,152-line differential check matched in
both layouts. The three PostgreSQL runs each passed all 243 tests.
The final [PostGIS suite](released.csv) repeated one measured pair
per mode plus warmup. All captured output hashes match both the
baseline and the previous run, including the existing 3 auto and
9 force plan-name differences. Off had zero differences.

For each of the [382 general queries](swapd_summary.csv) I took the
median of the four library swap ratios described above. The median
across queries was 1.0005 and the geometric mean was 0.9830. Fifty
queries took at least 2% less time in all four trials. None took
over 2% more time in all four. In [401-pair repeats](sparsed_summary.csv)
`i4_sparse` saved 2.5% and `series_mod4_n1` saved 19.1%. I reran
[every query with a median ratio above 1.02](repeatd_summary.csv)
for 131 pairs per swap. All were within 0.8% of baseline at the
median except the native index lookup, which took 2–3 microseconds
including on identical builds.

The first fresh and 4 MB Thailand SELECTs were 3.3% and 6.9% slower.
The 41-pair repeat put them within 0.7%. Over [four swaps](freshd_summary.csv)
they moved by −0.2% and +0.8%, respectively. In the [regional
swaps](graphd_summary.csv) Berlin graph moved by +0.02% and Thailand
graph by +1.0%, with individual changes in both directions. The
[Arrow comparison](arrowd.csv) showed a 16% slower Thailand graph
run. [Repeating with swaps](arrowguard_summary.csv) gave −0.8% for
that query and less than 1% movement for the other three controls.

The isolated regional repeat also had a slower Thailand graph
(6.072 → 6.399 ms). I reran the Thailand graph, literal and box
filters for [151 pairs per swap](quietguard_summary.csv) without other
benchmarks running. The median changes were −1.9%, −3.2% and −0.04%.
The graph varied by 2.4% even with the same libraries on both servers.
These timings bound what could be distinguished on this machine.

### Running the final comparison

Use the variables and setup under [reproduction](#reproduction).
Here `s` is the series change, `z` the final build and `a` the
original baseline. The discarded comparison trial used the same
commands with the 16-byte implementation in place of `z`.

```sh
z=/work/sd
q='i4_sparse i2_sparse f4_sparse f8_sparse i4_random i4_filter16 i4_filter48 i4_range lazy scan_count series_mod4_n1'
python3 "$g" "$s" "$z" --cpu 5 --pairs 81 --modes auto --queries $q
python3 "$g" "$z" "$s" --cpu 6 --pairs 81 --modes auto --queries $q
python3 "$g" "$z" "$a" --cpu 6 --pairs 81 --modes auto --queries $q
python3 "$r" "$a" "$z" --cpu 5 --pairs 9 --cities moscow
python3 "$r" "$a" "$z" --cpu 5 --pairs 27 --queries pairs assignment graph filter rect bbox
python3 "$r" "$z" "$a" --cpu 6 --layout arrow --pairs 23 --queries pairs assignment graph filter
python3 "$t" "$a" "$z" --cpu 5 --pairs 27 --queries pairs loader fresh_loader loader:4 delta_loader pt mids centres scratch bbox coord
python3 staging.py "$a" "$z"
python3 "$r" "$z" "$a" --cpu 4 --pairs 41 --cities berlin thailand --queries graph filter pairs assignment
python3 "$t" "$z" "$a" --cpu 4 --pairs 41 --queries fresh_loader loader:4 loader
```

Use the same four library swaps as in the [series experiment](#integer-series).
Read the query names from each summary CSV and pass them after
`--queries`. General trials use CPUs 3, 2, 3, 2. Regional and loader
trials use 4, 6, 4, 6. Where a fifth column pair is present, use
baseline on both servers and the first CPU. Pass the CSV pair count
to the driver, with auto mode and the PostgreSQL layout except for
`arrowguard` which uses Arrow. Use the regional driver's `--cities`
with the named regions in the CSV. The loader driver takes no city.
