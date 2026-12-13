# Integer IN lists, NULLIF and heap filters on PostgreSQL 19

Baseline `8ff0816`, PostgreSQL `origin/REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0, GCC 14.2,
Ryzen 9 9955HX3D. The reference for the experiments was the local
DuckDB checkout at `bdceff3c1f15dae2dff269d4fb7fcc41e09ab206`.
All timings below measure pg_vexec against its parent build unless
otherwise indicated.

## Method

Use the same release PostgreSQL build with ICU, libxml, LZ4 and Zstd,
and separate PGXS installations for the revisions under test. Build
with [build.sh](../../../test/vexec/build.sh) using the installation's
`PG_CONFIG`. Create fresh C locale, UTF8 instances, sharing the postgres
executable via a hard link. Preload `vexec_postgis,vexec`, install vexec,
postgis and vexec_postgis, use 256 MB shared buffers, 384 MB temp buffers,
disable autovacuum and fsync on these disposable instances and connect
over private sockets. Verify the loaded libraries in the postmaster's
memory map. Set PGUSER and PGDATABASE to postgres.

[bench.py](bench.py) uses the existing [paired driver](../2026-12-12-expressions-and-aggregates/paired.py).
Each backend runs on the same logical CPU, with JIT and parallel query
disabled. It checks results and plan node names, warms up for three
pairs, alternates order and reads execution milliseconds from EXPLAIN
ANALYZE with node timing off. The CSV files include medians and the
10th and 90th percentiles. Columns follow socket order, so the changed
build comes **first** in reverse runs. Each pair of sessions creates
identical temporary tables. The sorted input cycles through 64 keys in
order. The miss control uses full-width hashes. The sparse case passes
one row in 64 to the list. The [same-build control](base.csv) ran seven
pairs with two connections to s0.

## 1. Consecutive integer keys

DuckDB's `src/optimizer/filter_combiner.cpp` recognizes consecutive
integer lists in `TryPushdownDenseInFilter`. In pg_vexec the existing
set already counts distinct non-NULL values and records both bounds.
Comparing the count with the inclusive span proves contiguity without
sorting. Keep the SQL NULL and NOT IN logic in the existing evaluator.
For a fixed int4 vector with both endpoints in range, compare complete
active words four rows at a time on SSE2. Partial words use only the
set bits. No planner or heap filter thresholds changed.

In the same-build run a filtered count on 32 consecutive keys took
2.013 ms versus 0.870 ms for BETWEEN. The [23-pair comparison](trial1.csv)
and [31-pair reverse run](reverse1.csv) gave the following times.

| 300,000 rows | PostgreSQL auto, ms | Arrow force, ms |
|---|---:|---:|
| 32 keys, random input | 2.019 → 0.854 | 2.103 → 0.889 |
| 32 keys, sorted runs | 1.068 → 0.856 | 1.114 → 0.884 |
| 32 keys, nullable | 2.142 → 1.191 | 2.227 → 1.237 |
| Sparse input | 1.287 → 1.267 | 1.332 → 1.323 |
| 400 keys | 2.336 → 0.946 | 2.437 → 0.973 |
| WHERE with heap prefilter | 3.637 → 3.499 | 3.841 → 3.671 |

The heap reader still checks the list before vector evaluation. The
larger gains apply to aggregate FILTER and other vector expressions.
Both revisions passed the expanded vexec_scan regression.

```sh
python3 bench.py /tmp/s0 /tmp/s0 --cpu 4 --rows 300000 --pairs 7 --modes auto
python3 bench.py /tmp/s0 /tmp/s1 --cpu 4 --rows 300000 --pairs 23 --modes auto
python3 bench.py /tmp/s1 /tmp/s0 --cpu 6 --rows 300000 --pairs 31 --modes force --layout arrow
```

## 2. Gapped integer bitmaps

DuckDB's `PrefixRangeBitmap::LookupKeys` in
`src/planner/filter/table_filter_prefix_range_function.cpp` masks an
out-of-range key's word index and discards the bit. A [scalar trial](scalar2.csv)
saved 54% for a random input with 32 odd keys. It cost 29% on a
mostly nonmatching series because every miss paid for a lookup.
[Checking the range first](range2.csv) on full active words removed
that loss, but cost 3.4% on the nullable consecutive control. The final
version keeps the previous range-only loop for partial words of a
consecutive list. For gapped lists, full SSE2 words check the range first
and only look up possible matches. Partial words use masked indexing
on the active rows. Neither path branches on the membership bit.

Against `dafb9e0`, [31 pairs](trial2.csv) and
[31 reversed pairs](reverse2.csv) gave the following results. Both
revisions passed the extended vexec_scan tests in both layouts.

| 300,000 rows | PostgreSQL auto, ms | Arrow force, ms |
|---|---:|---:|
| 32 odd keys, random input | 2.197 → 1.014 | 2.289 → 1.045 |
| 32 odd keys, nullable | 2.309 → 1.248 | 2.401 → 1.281 |
| 32 odd keys, series | 0.238 → 0.134 | 0.239 → 0.135 |
| 342 keys, random input | 1.982 → 1.113 | 2.054 → 1.140 |
| 342 keys, WHERE with heap prefilter | 3.244 → 3.283 | 3.391 → 3.339 |
| Nullable consecutive control | 1.196 → 1.189 | 1.241 → 1.236 |

Use the following commands for s1 and s2, the first and second changes.
The two earlier prototypes used 21 pairs with the first command.

```sh
python3 bench.py /tmp/s1 /tmp/s2 --cpu 4 --rows 300000 --pairs 31 --modes auto
python3 bench.py /tmp/s2 /tmp/s1 --cpu 6 --rows 300000 --pairs 31 --modes force --layout arrow
```

## 3. One-column heap scans

DuckDB's `CreateAdaptiveInFilter` in `src/optimizer/filter_combiner.cpp`
can keep the residual predicate while making the scan filter optional.
I tested the cost of pg_vexec's prefilter with the second change
(`89aa73f`). A [one-word scalar bitmap prototype](mask3.csv) improved
the eight-key WHERE query from 2.440 to 2.213 ms. [Disabling the prefilter](nofilter.csv)
on the same parent took 0.994 ms. Only the latter strategy is used, and
only for the specific scans below.

Checking a tuple early can avoid deforming expensive output columns.
When the input is just one cached int4 column, the scalar check disables
the page reader's fixed-width loop and the executor still runs the vector
predicate. Leave this check to the vector evaluator for a single compiled
int4 equality ANY on that column, with 2–8 constants or an integer bitmap.
Keep scalar prefilter eligibility for other columns, other quals, TIDs,
uncached offsets, smaller initial batches requested by LIMIT, non-bitmap
long lists and other types. The planner and the prefilter setting are
unchanged. EXPLAIN VERBOSE omits the Prefilter line for eligible scans.

[41 auto pairs](skip3.csv) and [41 reversed force pairs](reverse3.csv)
compared s2 with s5. The vexec_heap and vexec_scan regressions passed,
including plan checks with and without an extra column.

| 300,000 rows | PostgreSQL auto, ms | Arrow force, ms |
|---|---:|---:|
| 32 consecutive keys | 3.495 → 0.845 | 3.637 → 0.890 |
| 32 odd keys | 3.684 → 1.039 | 3.823 → 1.073 |
| 342 keys | 3.198 → 1.126 | 3.337 → 1.176 |
| Eight keys | 2.454 → 0.992 | 2.594 → 1.054 |
| 50% NULL probes | 4.100 → 2.815 | 4.363 → 2.942 |
| 96.875% NULL probes | 2.540 → 2.397 | 2.671 → 2.515 |

The two-column control was 5.7% and 5.9% slower in those runs. The
[55-pair auto repeat](verify3.csv) gave 3.845 → 3.858 ms and the
[71-pair Arrow repeat](verify3arrow.csv) 3.852 → 3.858 ms. The forced
LIMIT 1 repeat gave 0.011 ms on both. Auto used a native scan for LIMIT 1.

```sh
q="dense_heap odds_heap holes_heap two_heap two_wide_heap two_full_heap
   four_heap four_wide_heap four_full_heap eight_heap eight_wide_heap
   eight_full_heap one dense_random count"
PGOPTIONS='-c vexec.enable_prefilter=off' python3 bench.py /tmp/s2 /tmp/s2 --cpu 4 --rows 300000 --pairs 17 --modes auto --queries $q
q="$q heap_first heap_payload heap_limit heap_null heap_rare heap_half heap_empty heap_same heap_late"
python3 bench.py /tmp/s2 /tmp/s5 --cpu 4 --rows 300000 --pairs 41 --modes auto --queries $q
python3 bench.py /tmp/s5 /tmp/s2 --cpu 6 --rows 300000 --pairs 41 --modes force --layout arrow --queries $q
```

## 4. Short constant lists

DuckDB builds a disjunction of equalities for short lists in
`src/optimizer/in_clause_rewriter.cpp` and
`src/planner/table_filter_state.cpp`. pg_vexec already applies this
logic, but allocates a result and makes a full pass for every constant.
For 3–8 element int4 lists, combine the equalities in registers before
packing one result per 16 values. Restrict this to flat int4 input and
the built-in = ANY and <> ALL functions. PostgreSQL's runtime AVX2 test
selects the loop. Other machines use the existing comparisons.

The [initial trial](trial4.csv) slowed an all-first-key series by 11%.
An [early exit](early4.csv) fixed that case but took 5.5% longer for
the two-key series. The final implementation leaves two-key lists alone.
Against `667059b` on s5, [35 auto pairs](final4.csv) and
[35 reversed force pairs](reverse4.csv) on s6 gave these times.

| 300,000 rows | PostgreSQL auto, ms | Arrow force, ms |
|---|---:|---:|
| Three keys | 0.889 → 0.860 | 0.931 → 0.895 |
| Four keys | 0.912 → 0.854 | 0.951 → 0.899 |
| Eight keys | 0.990 → 0.873 | 1.029 → 0.909 |
| Eight keys, series | 0.266 → 0.156 | 0.270 → 0.156 |
| All match first key, series | 0.213 → 0.205 | 0.217 → 0.209 |

The two-key early-match control initially took 8% longer and the
nullable consecutive case 4.2% longer. [101 more pairs](repeat4.csv)
gave 0.3% longer and 0.4% shorter respectively. The extended scan test
passed, as did all 296 ordered [comparisons](check.py) to PostgreSQL,
including int4 endpoints, int8 arrays, duplicates, NULLs, masked rows
and 1,024, 2,048 and 4,096-row batches.

```sh
python3 bench.py /tmp/s5 /tmp/s6 --cpu 4 --rows 300000 --pairs 35 --modes auto
python3 bench.py /tmp/s6 /tmp/s5 --cpu 6 --rows 300000 --pairs 35 --modes force --layout arrow
python3 check.py /tmp/s6
```

## Four-change controls against the starting build

The [auto](combined.csv) and [reversed Arrow force](combinedrev.csv)
runs used 45 pairs of 300,000 rows. The [382-query driver](../2026-12-12-aggregate-kernels/bench.py)
used 150,000 rows in auto mode with 13, 15 and 17 pairs for the first
[three](general1.csv) [intermediate](general2.csv) [builds](general3.csv).
With all four changes, median execution time ratios over 382 queries
were 1.0000 on [CPU 5](general4.csv) and 0.9955
[reversed on CPU 7](general4rev.csv), 23 pairs each. All plans and
answers matched by the driver's checks.

Two queries took over 1.5% longer in both runs. With 151 pairs on
[CPU 4](check4.csv), [CPU 5](check5.csv), [CPU 6](check6.csv) and
[CPU 7](check7.csv), f8_filter64 stayed within 0.6%, but distinct_null
took 2.5–2.9% longer. [81-pair](triage1.csv) [comparisons](triage2.csv)
against the starting build reproduced this on [s5](triage5.csv) and
[s6](triage6.csv). That query uses two NULLIF expressions without an
IN list. This motivated a separate experiment.

[PostgreSQL](pg.csv) and PostGIS [auto](release-auto.csv),
[force](release-force.csv) and [off](release-off.csv) show the suite
runs to this point. The failure lists matched within each PostgreSQL
mode, and the PostGIS outputs were byte-identical within mode. Median
suite wall times were 0.4% and 0.6% longer for PostgreSQL auto and force,
and 0.9% longer for each enabled PostGIS mode. These suites ran
concurrently on separate cores. See the final comparison below.

## 5. Fixed-width NULLIF

DuckDB combines validity masks word by word in
`src/common/types/validity_mask.cpp`. Its NULLIF macro uses CASE. For
pg_vexec, a flat first argument that already has the result's fixed
representation needs just one copy. Only validity changes. An input
NULL stays NULL and a true equality clears another bit. A NULL second
argument leaves the input unchanged. Keep the existing selection and
redo masks and the generic path for other representations.

The [81-pair auto run](null4.csv) and [reversed Arrow run](null6.csv)
compare s6 (`1e5ef1c`) with s7. The expanded scan tests include nested
NULLIF, mixed NULL positions, a sparse CASE and a partial batch.

| 150,000 rows | PostgreSQL auto, ms | Arrow force, ms |
|---|---:|---:|
| Two NULLIFs with IS DISTINCT FROM | 0.901 → 0.742 | 0.983 → 0.811 |
| SUM over NULLIF | 0.850 → 0.768 | 0.912 → 0.823 |
| IS DISTINCT FROM without NULLIF | 0.718 → 0.719 | 0.758 → 0.763 |

Against s0, median execution time ratios were 0.9940 and 0.9894 for
[382 queries](general5.csv) [in both orders](general5rev.csv) and
0.8730 and 0.8077 for [81 list cases](in5.csv) [across layouts](in5rev.csv).
Four queries exceeded 1.5% slower in both 382-query runs. Rechecking
with 151 pairs on CPUs [4](again4.csv), [5](again5.csv), [6](again6.csv)
and [7](again7.csv) showed 3.5–6.3% longer for three modulo filters on
a table with a text payload. The smallint IN filter varied from 0.1%
to 9.6% longer. Two sessions of the same build also varied on that
filter, including 4.5% on [s7](self7.csv), 2.8% on [s6](self6.csv)
and 2.5% on [s0](self0.csv). These queries all have an early heap check.

```sh
g=../2026-12-12-aggregate-kernels/bench.py
q="distinct_null nullif distinct_int case_mixed coalesce is_null"
python3 "$g" /tmp/s6 /tmp/s7 --cpu 4 --pairs 81 --modes auto --queries $q
python3 "$g" /tmp/s7 /tmp/s6 --cpu 6 --pairs 81 --modes force --layout arrow --queries $q
python3 "$g" /tmp/s0 /tmp/s7 --cpu 5 --pairs 23 --modes auto
python3 "$g" /tmp/s7 /tmp/s0 --cpu 7 --pairs 23 --modes auto
```

[PostgreSQL](final-pg.csv) and PostGIS [auto](final-auto.csv),
[force](final-force.csv) and [off](final-off.csv) are the release runs
for s7. Their [outputs](five-outputs.csv) matched the starting build in
every pair. With six measured pairs per enabled mode, median PostgreSQL
auto and force wall times changed by −0.3% and +0.1%, and PostGIS auto
and force by +0.1% and −0.6%.

## 6. Check a cached column in the heap page loop

DuckDB's `RowGroup::FilteredScan::Scan` applies column filters before
fetching remaining columns in `src/storage/table/row_group.cpp`.
pg_vexec already checks the tuple before copying its payload. For a
single check on a cached column it still entered the general tuple
walker on every rejection. The page loop can run that check directly
on tuples without NULLs that physically contain the attribute. Keep
the general walk for NULLs, missing attributes, multiple checks and
join filters. A passing row uses the same deformation code as an
unfiltered scan. No new operators qualify for early evaluation.

[The first version](trial6-4.csv) called the inlined deformation loop
from two sites. It saved 16.7% on wide_mod128 against s7, but wide_div128
was 3.2% slower and the [reverse comparison to s0](trial6-6.csv) also
showed a 2.2% loss on wide_div128. The median ratio for
[382 queries](general6trial.csv) was 0.9955. Sharing the loop reduced
heap.o from 40,312 to 37,448 bytes on this build and recovered wide_div128.

The [first comparison](shared6-4.csv) uses s7 (`5185f75`) as the parent.
The [second](shared6-6.csv) reverses the order and uses the original
s0 as the baseline. Both use 71 pairs and 150,000 rows in auto mode.

| Filter with payload | Parent → s11, ms | Original → s11, ms |
|---|---:|---:|
| id % 128 = 7 | 1.153 → 0.945 | 1.152 → 0.974 |
| id % 97 = 7 | 1.173 → 0.960 | 1.179 → 0.986 |
| id % 31 = 7 | 1.273 → 1.081 | 1.280 → 1.167 |
| smallint IN (6,7,8) | 1.492 → 1.322 | 1.571 → 1.397 |
| smallint = 7 | 1.205 → 1.033 | 1.302 → 1.117 |
| id / 128 = 7 control | 2.218 → 2.113 | 2.309 → 2.235 |

```sh
q="wide_mod128 wide_mod97 sparse_in sparse_mod wide_div128 sparse_eq
   sparse_lt sparse_ne sparse_two distinct_null nullif"
python3 "$g" /tmp/s7 /tmp/s11 --cpu 4 --pairs 71 --modes auto --queries $q
python3 "$g" /tmp/s11 /tmp/s0 --cpu 6 --pairs 71 --modes auto --queries $q
```

## All six changes against 8ff0816

Each ratio below divides the candidate's median execution time by
the original median for the same query, then takes the median over
the queries. The broad controls use PostgreSQL layout in auto mode
in both orders. The IN reverse run uses Arrow in force mode.

| Queries | Rows | Pairs | Original first | Candidate first |
|---|---:|---:|---:|---:|
| IN lists and controls, 81 | 300,000 | 35 | [0.8234](in6.csv) | [0.7945](in6rev.csv) |
| General controls, 382 | 150,000 | 23 | [0.9906](general6.csv) | [0.9942](general6rev.csv) |

All results and plan node names matched the paired driver's checks.
The 32-key consecutive WHERE query went from 3.715 to 0.870 ms
in auto and from 3.909 to 0.911 ms in Arrow force. The same list
as an aggregate FILTER went from 2.173 to 0.903 ms in auto.

Five general controls exceeded 1.5% slower in both orders. In 201 more
pairs on [CPU 4](verify6cpu4.csv) and [CPU 7](verify6cpu7.csv), the two
float filters were within 0.3% or faster. The three series queries
took the same time or less except for constant_i8 on CPU 7, which took
0.063 vs 0.061 ms. At 600,000 rows and 301 pairs it took 0.210 ms on
both builds on [CPU 4](series6cpu4.csv) and 0.215 vs 0.218 ms on
[CPU 7](series6cpu7.csv). The previous slowdowns on distinct_null and
the three modulo queries all reversed in both 201-pair runs.

```sh
python3 bench.py /tmp/s0 /tmp/s11 --cpu 4 --rows 300000 --pairs 35 --modes auto
python3 bench.py /tmp/s11 /tmp/s0 --cpu 6 --rows 300000 --pairs 35 --modes force --layout arrow
python3 "$g" /tmp/s0 /tmp/s11 --cpu 5 --pairs 23 --modes auto
python3 "$g" /tmp/s11 /tmp/s0 --cpu 7 --pairs 23 --modes auto
q="distinct_null nullif wide_mod128 wide_mod97 sparse_in sparse_mod
   constant_sum constant_i8 series_add f4_filter16 f4_filter60"
python3 "$g" /tmp/s0 /tmp/s11 --cpu 4 --pairs 201 --modes auto --queries $q
python3 "$g" /tmp/s11 /tmp/s0 --cpu 7 --pairs 201 --modes auto --queries $q
python3 check.py /tmp/s11
```

## Release suites and PostGIS controls

Each timing includes the entire suite, including setup, psql and file
comparisons. Round 0 is warmup. The table compares median seconds for
each build and separately reports the median percent change within
pairs. Positive means slower. CPU assignments were disjoint but the
runs shared the machine. Other tests were running during parts of the
measurement. The observed spread is larger than most changes below.

| Suite | Mode | Pairs | Original, s | Six changes, s | Within pairs |
|---|---|---:|---:|---:|---:|
| [PostgreSQL](six-pg.csv) | off | 6 | 5.279 | 5.282 | +0.45% |
| PostgreSQL | auto | 6 | 5.230 | 5.240 | +0.19% |
| PostgreSQL | force | 6 | 5.549 | 5.475 | −1.85% |
| PostGIS | [off](six-off.csv) | 1 | 8.581 | 8.577 | −0.04% |
| PostGIS | [auto](six-auto.csv) | 5 | 8.440 | 8.457 | +1.00% |
| PostGIS | [force](six-force.csv) | 5 | 8.333 | 8.348 | −0.68% |

[compare.py](compare.py) verified the [files](six-outputs.csv) byte
for byte against the original in every pair, including warmups.
The digest uses filename order. PostgreSQL in auto and force still
reports 31 and 86 differences from native expected output out of
243 tests. The lists and actual output files are identical between
builds. PostGIS 3.7.0 ran 137 configured core files plus two uninstall
checks. Its native expected files differ in 3 auto and 9 force tests.
Removing only the Vec prefixes from Seq Scan and Bitmap Heap Scan
makes all 137 outputs identical to off. Neither suite had differences
in off mode.

[spatial.py](spatial.py) measures server execution separately on 150,000
points and rectangles. The median ratios across nine queries were
[0.9856 in auto](spatial6.csv) and [0.9823 in Arrow force](spatial6rev.csv).
All nine results and plan node names matched across revisions in each
mode. In auto, SUM(ST_Area) with a modulo filter took 1.790 → 1.618 ms
and SUM(ST_X) with a four-key list took 1.671 → 1.514 ms.

The [pg_vexec suite](../../../test/vexec/suite.sh) passed 50 tests and
12 metamorphic cases. The standard [PostgreSQL checks](../../../test/vexec/pgregress.sh)
passed all 243 tests each in installed, off and explain. The PostGIS
pack passed all 14 tests, including metrics. These used a clean PGXS
build with the same executable code as s11. For vexec_heap use the
suite's standard 128 MB shared buffers. Standalone at 256 MB the page
copy counter is absent on both revisions. The 296 ordered comparisons
also passed in a separate build of the expression changes with the
SSE2 and AVX2 branches disabled in inset.c.

To reproduce, use a built REL_19_STABLE regression directory and two
installation prefixes p0 and p11. Build the same PostGIS source on both
as in the [PostGIS setup](../2026-12-12-osm-refinement/README.md#reproduction).
The local 3.7.0 archive had SHA256
`c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`.
GEOS was 3.13.1 and PROJ was 9.6.0. Start separate disposable PostGIS
clusters r0 and r11 on CPU 10, with the settings above, a one-hour
checkpoint timeout, 4 GB max_wal_size and no parallel query.
The scripts print their output directory names on stderr.

```sh
taskset -c 0-3,8,9,12-15 python3 postgres.py "$PG_REGRESS_SUITE" /tmp/p11 /tmp/p0 --pairs 6
gis=../2026-12-12-osm-refinement/postgis.py
for mode in force auto off; do
    pairs=5
    if [ "$mode" = off ]; then pairs=1; fi
    taskset -c 11 python3 "$gis" "$src" /tmp/r11 /tmp/r0 --mode "$mode" --pairs "$pairs"
done
python3 compare.py "$pgdir" "$offdir" "$autodir" "$forcedir"
python3 spatial.py /tmp/s0 /tmp/s11 --cpu 4 --pairs 51 --modes auto
python3 spatial.py /tmp/s11 /tmp/s0 --cpu 7 --pairs 51 --modes force --layout arrow
```

### Repeat and differential checks

Repeating auto with the original build first gave 5.332 → 5.346 s
for [PostgreSQL](repeat-pg.csv) on CPUs 8, 9 and 12–15 and
8.954 → 8.713 s for [PostGIS](repeat-auto.csv). [All files](repeat-outputs.csv)
again matched. Combining the original and reverse auto runs by paired
percentage change gives the following spread. The middle half uses
inclusive quartiles. Force is shown for the original runs only.

| Mode | Measured pairs | Median wall time change | Middle half |
|---|---:|---:|---:|
| PostgreSQL auto | 12 | +0.50% | −1.01% to +1.54% |
| PostgreSQL force | 6 | −1.85% | −2.89% to −0.69% |
| PostGIS auto | 9 | +0.20% | −4.91% to +1.33% |
| PostGIS force | 5 | −0.68% | −1.68% to −0.01% |

Small slowdowns in auto cannot be ruled out. Both signs occurred in
every test mode. The strongest evidence for the optimizations comes
from the execution-only tests, especially integer list filters.

The [test summaries](tests.txt) include the additional
[differential check](../../../test/vexec/differential.sh), seed 191213.
This check exited nonzero on **both** 8ff0816 and the final build.
In each of postgres, arrow and random layouts, 228 of 243 PostgreSQL
tests matched off, 7 had accepted differences and 8 differed. Those
eight were collate.icu.utf8, explain, incremental_sort, memoize,
partition_prune, select_parallel, stats and subselect. They include
case differences in ICU grouping output and a row estimate in stats.
The two builds' result files matched byte for byte within each layout.
The differential reports were identical after dropping elapsed times.
The two pg_vexec differential tests passed in every layout.
