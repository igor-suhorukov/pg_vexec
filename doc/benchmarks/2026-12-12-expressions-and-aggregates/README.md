# pg_vexec expression and aggregate benchmarks on PostgreSQL 19

All timings compare pg_vexec builds. The starting commit was `c2fe734`
and the final implementation was `143502f`. Both ran on unmodified
PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`.
The implementation references below use source revision
`bdceff3c1f15dae2dff269d4fb7fcc41e09ab206`.

## Which changes matter

For a workload with text filters, check for patterns with several
percent-separated literals first. At one million rows, the
`%ab%cd%ef%` query saved 109 ms per execution (233.280 to 124.102 ms).
For conditional aggregates, prioritize CASE, COALESCE and NULLIF.
In the same run they saved 5.8, 5.5 and 5.8 ms. Constant aggregation
has the largest percentage gain on generated series, where there is
little other work. The filtered and heap cases give a better estimate
when scanning rows dominates.

The table shows reductions in median execution time for the complete
build against `c2fe734` in `auto` mode. At 150,000 rows it shows the
last full repeat for each layout, with 61 pairs for PostgreSQL and 51
for Arrow. The 50,000-row and million-row runs used 51 and 31 pairs,
respectively. A dash means the query was omitted at that size.

| Query | PostgreSQL, 50k | PostgreSQL, 150k | Arrow, 150k | PostgreSQL, 1M |
| --- | ---: | ---: | ---: | ---: |
| `constant_sum` | 88.5% | 89.4% | 89.6% | — |
| `constant_filter` | 34.8% | 35.1% | 33.5% | — |
| `cast_series` | 25.4% | 24.4% | 24.3% | 26.3% |
| `cast24` | 6.2% | 6.7% | 5.0% | -2.7% |
| `cast28` | 1.4% | 5.9% | 4.5% | 5.1% |
| `cast48` | 4.2% | 5.2% | 2.5% | -0.7% |
| `narrow` | 7.5% | 9.3% | 9.5% | 10.8% |
| `case_mixed` | 30.0% | 29.6% | 28.4% | 15.9% |
| `coalesce` | 37.2% | 37.9% | 37.0% | 16.4% |
| `nullif` | 31.8% | 33.8% | 31.7% | 16.9% |
| `is_null` | 14.4% | 16.0% | 14.5% | 8.3% |
| `distinct_int` | 17.5% | 18.2% | 17.9% | 10.3% |
| `like_two` | 39.7% | 41.3% | 34.7% | 22.8% |
| `like_many` | 51.9% | 69.0% | 67.3% | 46.8% |
| `like_contains` | -0.6% | 3.0% | 2.5% | 2.0% |
| `like_general` | 7.2% | 7.9% | 5.8% | 4.5% |
| `fallback` | -2.4% | 8.7% | -0.1% | 1.3% |
| `reverse_dense` | 15.2% | 23.6% | 18.7% | 15.2% |
| `length` | 10.7% | 10.3% | 7.1% | 5.1% |

## Each commit against its parent

The table shows median execution times in milliseconds for PostgreSQL
batches. Each pair runs both builds on the same CPU. All rows use
`auto` except `fallback`, which uses `force` because the planner chooses
a native aggregate for that filtered query at 50,000 rows.

| Commit | Query | Rows | Pairs | Before | After | Time saved |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `cf929e1` | `constant_sum` | 150,000 | 31 | 0.659 | 0.072 | 89.1% |
| `80af8a0` | `case_mixed` | 150,000 | 41 | 2.300 | 1.620 | 29.6% |
| `72cbd40` | `cast_series` | 1,000,000 | 51 | 1.086 | 0.827 | 23.8% |
| `c29ac66` | `like_many` | 50,000 | 31 | 7.828 | 2.255 | 71.2% |
| `ba10c51` | `like_contains` | 50,000 | 41 | 1.966 | 1.890 | 3.9% |
| `caef9bc` | `like_general` | 50,000 | 41 | 1.221 | 1.133 | 7.2% |
| `647dc96` | `is_null` | 150,000 | 41 | 1.342 | 1.171 | 12.7% |
| `bc9b874` | `distinct_int` | 150,000 | 41 | 1.480 | 1.178 | 20.4% |
| `4454073` | `fallback` | 50,000 | 71 | 0.676 | 0.620 | 8.3% |
| `143502f` | `narrow` | 1,000,000 | 51 | 1.216 | 1.075 | 11.6% |

### Implementation details and references

* `cf929e1` follows `AggregateExecutor::UnaryUpdate` in
  `aggregate_executor.hpp` and `ConstantOperation` in `sum.cpp`.
  Plain integer sums and averages use the number of selected rows.
  Constant extrema and booleans need one transition per nonempty
  selection. Floating sums retain their per-row rounding and errors.
* `80af8a0` uses the typed copy and validity handling in
  `execute_case.cpp` (`TemplatedFillLoop`, `FillNulls`). CASE, COALESCE
  and NULLIF copy selected values by width when physical layouts agree.
  Other inputs still go through the existing conversion.
* `72cbd40` specializes casts known to fit, as in `UncheckedNumericCast`
  in `numeric_casts.cpp` and `TemplatedCastLoop` in `vector_cast_helpers.hpp`.
  pg_vexec uses AVX2 sign extension for flat int2 to int4, int2 to int8
  and int4 to int8 when PostgreSQL reports CPU support. Narrowing and
  unsupported machines keep the scalar path.
* `c29ac66` follows `LikeMatcher` in `like.cpp`. Bind two to sixteen
  literals separated by percent signs. Reserve anchored ends and find
  interior literals in order without overlap. Byte matching requires a
  deterministic collation and UTF-8 or a single-byte database encoding.
* `ba10c51` draws on `contains.cpp` and the selection loop in
  `scalar_executor.hpp`. Substring matches go directly into the result
  bitmap. Intersect with active rows after any NOT LIKE inversion.
* `caef9bc` follows the separation of specialized and general patterns
  in `LikeBindFunction` in `like.cpp`. Patterns that require PostgreSQL's
  `textlike`, including underscores, skip redundant byte extraction.
* `647dc96` uses the validity mask approach in `null_operations.cpp`.
  IS NULL and IS NOT NULL operate on whole words and clear tail bits.
  Indexed joins retain the row mapping.
* `bc9b874` uses the null cases in `DistinctFrom::Operation` in
  `comparison_operators.hpp`. Combine validity XOR and packed inequality
  in a private result bitmap, restricted to live rows.
* `4454073` builds on `FirstNonAscii` in `strip_accents.cpp` and
  `LengthPropagateStats` in `length.cpp`. Check for NUL-free ASCII runs
  with PostgreSQL's SIMD helpers. Plain length retains PostgreSQL's
  character walk for other bytes. Fused reverse verifies the remaining
  UTF-8 and replays malformed input through PostgreSQL.
* `143502f` follows `TryCastLoop` in `vector_cast_helpers.hpp` for
  conversions that can fail. Bind source and destination widths once
  for flat bigint to integer or smallint. Reuse the existing range
  checks and row failure bitmap. The int4 to int2 prototype showed
  no measurable gain at 30,000 rows and was dropped.

## Regression checks and rejected variants

The first constant optimization put a branch on the common aggregate
path. At one million rows, nonconstant bigint sum and average went from
0.609 to 0.752 ms. Moving dispatch into the Datum path gave 0.612 and
0.611 ms in a fresh 41-pair run. Descending bigint went from 0.602 to
0.601 ms with the revised dispatch.

After eight changes, the standard `fallback` query, filtered
`length(reverse(payload))`, repeatedly slowed down. In 101 pairs at
150,000 rows it went from 1.942 to 1.988 ms in auto mode. This query
uses an existing fused kernel when vectorized. Timing it separately
led to the ninth change. A prototype that verified all non-ASCII strings
made ordinary length on two Cyrillic letters 41% slower. The retained
version at `4454073` improved that case by 1.4% against the starting
build and reduced the dense reverse time by 5.7% on the same data.
For 64 Cyrillic letters the reductions were 15.3% and 46.4% respectively.

One million bigint values narrowed to integer took 1.126 ms on the
starting build and 1.151 ms after nine changes in a 41-pair recheck.
The final build took 1.060 ms versus 1.189 ms for the starting build
in 31 fresh pairs. Its bigint to smallint case at 30,000 rows improved
9.6% in auto mode and 9.8% in force.

The smallint to bigint case (`cast28`) varied with workload. At one
million rows with the default 128-byte payload, the nine-change build
was 3.1% slower in one run and 4.6% slower in a repeat. The final
build was 5.1% faster in the 31-pair run, 1.3% faster with the sockets
reversed over 100 pairs and 1.2% faster on the shorter four-byte payload.
A further 41-pair run showed a 1.0% slowdown. In the same three
wide-table runs, `cast24` ranged from 2.7% slower to 2.6% faster and
`cast48` ranged from 0.7% slower to 1.7% faster. Treat the million-row
heap cast results as inconclusive.

Host load varied during the sweeps. For example, the first 150,000-row
PostgreSQL run had a 34.6% slowdown on `like_sparse`, with baseline
execution times from 1.682 to 8.865 ms between the 10th and 90th
percentiles. The two repeats gave a 0.3% slowdown and a 5.2% gain.
The 51-pair PostgreSQL repeat also showed a 7.3% slowdown on `is_null`.
The other two runs showed gains of 15.8% and 16.0%. The CSV includes
the full sweeps, including slower results.

The last PostgreSQL sweep showed slower scalar addition and prefix LIKE
at 150,000 rows. Reversing the socket order for 100 pairs on CPU 5 gave
0.6% and 1.2% gains. The same check with Arrow showed a 0.8% slowdown
on wide text extrema. Integer grouping at one million rows was 1.3%
and 2.4% slower in two runs and 0.1% slower in 100 reversed pairs
(30.1165 versus 30.1335 ms). The point and indexed min/max controls
used native PostgreSQL index scans. Both had identical before and after
medians in 2,000 pairs, at 0.004 and 0.015 ms respectively.

These measurements cover serial execution on one machine. The queries
read temporary tables or generated series. Planning, concurrent clients,
different CPUs and real data distributions need separate measurements.

## Reproduction

The host was an AMD Ryzen 9 9955HX3D with GCC 14.2. PostgreSQL used
its default release optimization flags, ICU, libxml, LZ4 and Zstandard.
The servers ran inside one network-isolated container, each with a
separate PostgreSQL installation, C locale, UTF-8, 256 MB shared
buffers, 384 MB temp buffers and 4,096-row batches. Each had the matching
`vexec.so` preloaded and the extension created in the test database.

Run [paired.py](paired.py) from this checkout with Python 3.9 or newer
and PostgreSQL 19's psql in PATH. Set PGUSER and PGDATABASE for both
local servers. The optional CPU argument requires Linux and permission
to set the affinity of both backend processes. Choose a CPU available to
both. Each command writes a fresh CSV.

```sh
bench=doc/benchmarks/2026-12-12-expressions-and-aggregates/paired.py
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 6 --rows 150000 --pairs 41 > pg.csv
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 6 --rows 150000 --pairs 41 --layout arrow > arrow.csv
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 7 --rows 50000 --pairs 51 > small.csv
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 5 --rows 150000 --pairs 51 --modes auto > repeat.csv
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 7 --rows 150000 --pairs 51 --modes auto --layout arrow > repeat-arrow.csv
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 6 --rows 150000 --pairs 61 --modes auto > repeat-pg.csv
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 5 --rows 1000000 --pairs 31 --modes auto \
  --queries series_affine series_i8 series_down series_min narrow cast_series affine scalar \
  fallback group group_int like_prefix cast24 cast28 cast48 integer int8 case_mixed coalesce \
  nullif is_null distinct_int like_two like_many like_any like_contains like_general case_sparse \
  lazy length reverse_dense > million.csv
python3 "$bench" /tmp/orig/sock /tmp/small/sock --cpu 6 --rows 50000 --pairs 51 \
  --payload unicode --modes force --queries fallback length reverse_dense > unicode.csv
```

The harness imports the queries from [microbench.py](../../../test/vexec/microbench.py)
and adds targeted SQL. It keeps one psql session open per build, creates
identical temporary tables and disables JIT and parallel queries.
It compares sorted results once and checks the sequence of plan node
types and custom providers across all runs. For selective LIKE plans,
the script raises one column's statistics target to sample the full
table at the sizes used here. The two series queries that cast to
smallint run only at sizes up to 32,767 to stay in range. Early
aggregate, conditional and cast experiments used the default sampling
target.

After three warmup pairs it reverses execution order on alternate pairs.
Timings are the server's execution milliseconds from
`EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)`. Setup, planning and
network time are excluded. [measurements.csv](measurements.csv) identifies
builds by commit, with named entries for rejected prototypes. It gives
medians and the 10th and 90th percentiles by nearest rank. Positive
reductions mean lower median time. The `step` and `repeat` rows compare
individual commits to their parents. The `intermediate` rows track the
filtered reverse query after eight changes. The `nine` rows retain selected
controls from `4454073`, including the narrowing casts that led to the
tenth change.
The `final` and `recheck` rows compare all ten changes to the original
build. For rows marked `reversed` the candidate socket was passed
first. The archived columns and percentages use the baseline first
throughout.

## Correctness

* All 50 extension regressions and 12 metamorphic checks passed on
  `REL_19_STABLE` and separately on a PostgreSQL 19.0 assertion build
  at `5c839a2a08b9b87a349be97371fac6c5a2873b10`. The core builds used
  warnings as errors. The optional Flight and Parquet modules were skipped.
  The arithmetic regression also passed in a separate build with the
  AVX2 cast code compiled out.
* All 243 PostgreSQL regressions passed in each of the installed,
  preloaded off and preloaded explain configurations.
* With forced execution, the starting and final extensions matched on
  all 243 normalized outputs and SQLSTATEs in each of PostgreSQL, Arrow
  and randomized layouts (seed 121219). Both custom differential cases
  matched native execution across the same layouts.
* The native-versus-forced differential suite still exits with a failure
  on both builds. Each layout has seven recorded differences and eight
  additional differences in `collate.icu.utf8`, `explain`, `incremental_sort`,
  `memoize`, `partition_prune`, `select_parallel`, `stats` and `subselect`.
  The comparison used the repository's existing normalization rules.
* A separate check compared 160 generated LIKE patterns over 1,061
  nullable UTF-8 rows in Datum, view and offsets layouts. All 480
  comparisons matched native PostgreSQL. To rerun, pass the socket
  directory to [check_like.py](check_like.py).
