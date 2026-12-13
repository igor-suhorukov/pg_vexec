# Integer IN lists on PostgreSQL 19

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
