# Aggregate kernels on REL_19_STABLE

The baseline is `b12b2dd` and the combined build is `ed752f2`. Both ran on
unmodified PostgreSQL 19.0 at `29552d60514c85a069245110f3754f21ea8be32e`.
All measurements compare builds of pg_vexec.

## Where the changes help

* For plain `sum(real)`, keep the running sum in single precision for the
  batch. PostgreSQL still checks every addition in row order. Plain
  `avg`, variance and standard deviation over real and double precision
  also update one local state. The grouped transitions keep their own
  states. In the final build the floating loops compile separately from
  the main dispatcher.
* For a single checked integer expression such as
  `SELECT sum((i + 7) * 3) FROM generate_series(1,150000) i`, one pass
  computes the sum and the two bounds needed to prove each operation
  safe. Addressing a block through a pointer let GCC vectorize this
  reduction under PostgreSQL's `-fwrapv`. Keeping the accumulators across
  adjacent fully selected blocks saves more work. A NULL or a gap in
  the selection ends the run. A possible intermediate overflow sends
  the expression back through normal evaluation.
* PostgreSQL's CPU feature check selects AVX2 where available. The same
  C loops build for baseline CPUs. For plain bigint sums and averages,
  the vector loop reduces 32-bit halves and merges them in 128 bits.
* For a single filter on a heap column with a cached offset, bind the
  offset once per batch. The reader still checks physical tuple length
  and uses the ordinary path on tuples with NULLs. This helped when
  filtering before reading a wide payload.

Check for `VecAgg`, `VecScan` or `VecSeries` in EXPLAIN and for
`Fused Expression Batches` in EXPLAIN ANALYZE on the integer expression.
The changes require no new settings or query rewrites.

## Individual changes

Each row compares a commit to its immediate parent using 150,000 rows
in auto mode with PostgreSQL batches. The [paired results](measurements.csv)
also include Arrow, controls, discarded variants and reruns. Times are
median server execution milliseconds. Positive percentages mean time saved.

| Change | Run | Query | Pairs | Before (ms) | After (ms) | Saved |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| `239fd6c` | `sum_pg` | `f4_sum` | 51 | 0.997 | 0.587 | 41.1% |
| `94b6bec` | `stats_pg` | `f8_stats` | 51 | 0.949 | 0.632 | 33.4% |
| `f878f3a` | `ptr_pg` | `series_affine` | 51 | 0.156 | 0.126 | 19.2% |
| `e625d28` | `dense_pg` | `series_affine` | 51 | 0.125 | 0.115 | 8.0% |
| `cf9c7bf` | `dispatch_pg` | `series_affine` | 51 | 0.118 | 0.080 | 32.2% |
| `19e796b` | `offset_pg` | `like_sparse` | 61 | 1.213 | 1.150 | 5.2% |
| `faed5da` | `big_pg` | `series_i8` | 61 | 0.099 | 0.088 | 11.1% |
| `ed752f2` | `iso_pg` | `f4_group` | 61 | 1.415 | 1.375 | 2.8% |

## Combined results

All four columns compare the final build to the original baseline.
Times are for `total_pg`. Runs `total_pg` and `total_arrow` used auto
mode at 150,000 rows. Run `total_force` forced vector plans at 50,000
rows. Each covered 382 queries. Run `total_large` used auto mode at
one million rows for 55 queries. Each used 41 measured pairs per
query. A dash marks an omitted query. The table retains the first
sweep even where subsequent runs gave different results.

| Query | Before (ms) | After (ms) | PG 150k | Arrow 150k | PG 50k forced | PG 1M |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `f4_sum` | 1.053 | 0.591 | 43.9% | 44.0% | 43.0% | 27.2% |
| `f4_filter32` | 0.949 | 0.713 | 24.9% | 25.3% | 24.4% | 13.5% |
| `f4_avg` | 0.971 | 0.650 | 33.1% | 33.5% | 33.0% | 18.8% |
| `f8_avg` | 1.003 | 0.672 | 33.0% | 33.6% | 32.9% | 20.3% |
| `f4_both` | 1.521 | 0.740 | 51.3% | 51.6% | 51.0% | 35.6% |
| `f8_both` | 1.071 | 0.736 | 31.3% | 31.3% | 30.6% | 20.0% |
| `f4_stats` | 0.976 | 0.652 | 33.2% | 33.5% | 18.1% | 19.1% |
| `f8_stats` | 1.002 | 0.666 | 33.5% | 33.5% | 16.2% | 18.8% |
| `f4_group` | 1.397 | 1.377 | 1.4% | 1.7% | 0.0% | 1.5% |
| `f8_group` | 1.354 | 1.349 | 0.4% | 0.6% | 1.2% | 2.0% |
| `float4` | 1.644 | 1.160 | 29.4% | 29.0% | 28.9% | 17.1% |
| `float8` | 1.158 | 1.144 | 1.2% | 1.0% | -0.3% | -2.6% |
| `series_affine` | 0.160 | 0.079 | 50.6% | 49.4% | 44.1% | 53.4% |
| `affine` | 0.890 | 0.795 | 10.7% | 10.6% | 10.9% | 0.2% |
| `affneg` | 0.610 | 0.519 | 14.9% | 15.3% | 13.1% | 4.8% |
| `affnull` | 0.817 | 0.808 | 1.1% | 1.1% | -0.3% | 2.6% |
| `affsparse` | 0.928 | 0.869 | 6.4% | 5.8% | 5.5% | 3.0% |
| `series_i8` | 0.095 | 0.086 | 9.5% | 10.5% | 5.4% | 12.7% |
| `series_down` | 0.094 | 0.085 | 9.6% | 10.8% | -3.0% | — |
| `scan_single8` | 0.556 | 0.544 | 2.2% | 2.7% | 3.2% | — |
| `wide_mod128` | 1.168 | 1.121 | 4.0% | 3.4% | 2.4% | -4.3% |
| `wide_mod97` | 1.180 | 1.134 | 3.9% | 2.9% | 3.1% | 2.4% |
| `sparse_eq` | 1.302 | 1.256 | 3.5% | 11.7% | 3.9% | 3.2% |
| `like_sparse` | 1.243 | 1.195 | 3.9% | 3.8% | 4.0% | 0.1% |
| `like_short` | 2.311 | 2.424 | -4.9% | -2.6% | 2.7% | — |
| `integer` | 1.347 | 1.337 | 0.7% | 0.8% | 0.5% | 4.2% |
| `modulo` | 1.166 | 1.155 | 0.9% | 1.9% | 1.1% | 1.8% |
| `series_mod4_128` | 0.101 | 0.101 | 0.0% | 0.0% | -2.6% | — |
| `nullable_last` | 1.713 | 1.742 | -1.7% | -0.7% | -1.8% | — |

## Experiments that changed the implementation

* A 32-bit partial sum for each dense group of 64 smallints left
  `i2_sum` at 0.538 ms and made `i2_avg` 0.6% slower. This variant
  (`trial_int2`) was dropped.
* The first single-precision loop (`trial_real`) saved 46.5% on
  `f4_sum`, but adding opposite infinities followed by a NaN changed
  the sign bit of the NaN result. The accepted version calls PostgreSQL
  for the addition of two NaNs with distinct bit patterns. The first
  local statistics state (`trial_avg`) also changed a NaN result.
  The accepted version leaves the state untouched and uses the existing
  transition loop if nonfinite values enter it.
* Enabling AVX2 on the original integer loop saved 14.7% on
  `series_affine` (`trial_target`). Disassembly still showed scalar
  loads. Splitting the sum and bounds into two passes cost 19.9%
  (`trial_split`). A block pointer with one pass allowed packed
  comparisons and additions on the baseline CPU target. With AVX2
  added to that version (`trial_avx`), the series improved by 31.7%
  but `affsparse` lost about 4% in both layouts. Reducing just the
  dense prefix helped the series another 9% but cost 5.2% on the
  nullable input against `trial_avx` in `pref_avx`. Reducing each
  dense run kept the gain on the series and helped nullable inputs.
* The first combined sweep at `cf9c7bf` exposed slower selective scans.
  In `repeat_pg`, `like_sparse` lost 2.6% and `wide_mod97` lost 1.8%.
  Both also lost about 2% in `repeat_arrow`. Moving the offset lookup
  out of the per-row path in `19e796b` recovered those losses.
* The 50k rerun at `19e796b` still showed a one-microsecond loss on
  `series_mod8_128`. The exact bigint AVX2 reduction saved 6.3% on
  that query at 150k in `big_pg`. After that change the grouped real
  sum was 1.6–2.3% slower than its parent. Keeping the floating loops
  out of the common dispatcher recovered 2.8–3.5% on that control.
  This gave back 1.5–3.4% on plain `sum(real)` against the parent.
  The combined gain on the latter remained about 44% against the baseline.

## Regression checks

At 150k, 339 of 382 medians improved on PostgreSQL batches and
351 improved on Arrow. In forced mode at 50k, 288 improved. At 1M,
37 of 55 improved. These counts include small, noisy differences.
For example, the median reduction across the 382 queries in
`total_pg` was 1.3%. The largest improvements were concentrated in
the changed operations.

I repeated every case more than 1.5% slower in the four combined sweeps,
reversing socket order and changing CPU. This threshold selected
queries for further testing. I used no formal significance test. The 43
flagged comparisons included the same queries at different sizes or
layouts. Seven were still over 1.5% slower in the first repeats.

* At 150k, the point lookup uses a PostgreSQL index scan. It tied at
  0.003 ms in 1,001 pairs on fresh servers (`indices`). On these
  servers `nullable_last` was 1.0% slower in `quiet_pg`, and
  `like_short` was 0.5% faster in `quiet_arrow`. The latter initially
  lost 2.6% on Arrow and 4.6% on reversal.
* At 50k, `series_mod4_128` tied in 301 pairs in `quiet_force`.
  At 1M the three remaining queries were `i4_sum`, `wide` and
  `wide_mod128`. In 61 fresh pairs they took 1.5%, 1.7% and 3.1%
  less time respectively (`quiet_large`). The large `affine` heap
  test only improved 0.2% initially and 2.8% in this repeat. The
  series version avoids the cost of scanning the heap.
* The short runs used 38 queries at 10k and 1k rows in force mode.
  At 10k, the bigint series lost 3 µs on PostgreSQL batches initially
  and saved 1 µs in 501 fresh pairs. At 1k, differences of a few
  microseconds can dominate the percentages. In `quiet_tiny` the
  filter aggregate went from 25 to 26 µs. Two servers with the original
  binary showed the same difference in `same_tiny`.

Some initial sweeps overlapped regression tests on other cores or a
second benchmark pair. The `quiet` runs used fresh servers after these
jobs finished. The benchmark and clean test builds had identical
`.text` sections in the aggregate object. The final source comment
changed line numbers in error paths. The fresh servers used the exact
libraries from the original and clean final builds.

No slowdown over 1.5% persisted through the repeat checks of the four
combined sweeps. The [CSV](measurements.csv) contains 5,269 summaries
including the slower results. These are serial synthetic tests on one
host. They cannot rule out regressions for other CPUs, concurrent
workloads, short queries or different data distributions.

## Method and reproduction

The server came from a Git archive of the local `origin/REL_19_STABLE`
revision listed above. PostgreSQL was configured with ICU, libxml,
LZ4, Zstandard and zlib, without readline. Each server had a private
installation copied from the same build, a separate socket and data
directory, and its own preloaded and created extension. The host was
an AMD Ryzen 9 9955HX3D with GCC 14.2. The servers used C locale, UTF-8,
256 MB each of shared and temporary buffers and 4,096-row batches.

[bench.py](bench.py) extends the [previous driver](../2026-12-12-fixed-columns/bench.py).
It pins both backends to the same logical CPU, disables JIT and parallel
query, checks sorted results and plan node types and alternates execution
order. Three warmups precede each measurement. Execution time comes from
EXPLAIN ANALYZE with per-tuple timing off. Setup, planning and client
time are excluded. The CSV records medians, p10 and p90 in milliseconds.
It puts the older build first and computes time saved as
`100 * (1 - after_ms / before_ms)`. For reverse runs, the newer server
was the first socket argument. The run names in the CSV identify the
reported comparisons.

Use two local servers as above, with PGUSER and PGDATABASE set for psql
and permission to set backend affinity. From this directory, the three
full comparisons and selected one-million-row cases can be run with

```sh
python3 bench.py /tmp/base/sock /tmp/new/sock --cpu 6 --pairs 41 --modes auto
python3 bench.py /tmp/new/sock /tmp/base/sock --cpu 4 --pairs 41 --layout arrow --modes auto
python3 bench.py /tmp/base/sock /tmp/new/sock --cpu 5 --pairs 41 --rows 50000 --modes force
python3 bench.py /tmp/new/sock /tmp/base/sock --cpu 7 --pairs 41 --rows 1000000 --modes auto \
  --queries f4_sum f4_avg f8_avg f4_both series_affine affine series_i8 wide_mod97
```

## Correctness

A clean build passed all 50 extension regressions and 12 metamorphic
cases. All 243 PostgreSQL tests passed in each configuration with the
extension installed, preloaded in off mode and preloaded in explain mode.
The two tests in the vexec differential schedule matched native execution
in PostgreSQL, Arrow and randomized layouts with seed 121219.

The new tests check float wire bytes, cancellation, overflow, signed
zero, NaNs, filtered rows, missing attributes and gaps in dense runs.
A separate build with `USE_AVX2_WITH_RUNTIME_CHECK` disabled in a copy of
the server headers passed the settings, arithmetic, fused aggregate,
dense bigint, dense min/max and modulo prefilter regressions. This checks
the portable path on the same x86 host. The regular build provided all
performance numbers.
