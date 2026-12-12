# Fixed-width scans and checked arithmetic on REL_19_STABLE

This follows the [constant arithmetic experiments](../2026-12-12-constant-arithmetic/README.md).
The starting point for the second pass is `46d40be`. The combined measurements
compare all eighteen changes at `304ae70` with the original `05d7595` on PostgreSQL
19.0, commit `29552d60514c85a069245110f3754f21ea8be32e`.

## Where to expect a gain

Use EXPLAIN to check for a vector scan. Large heap gains came from
reading a few fixed-width columns with known offsets, such as
`SELECT sum(i), sum(b) FROM narrow_scan`. The reader prepares offsets for
up to eight projected columns per page. A NULL before the last requested
attribute can move later values. Such rows and old tuples missing a column
still use ordinary heap deformation. The fast path excludes TIDs, active
checks, join filters and scans with a sort bound.

A separate change handles a single filter on an attribute with a known
offset. For example, a scan can check `b = 7` before fetching a long text
value. This works on tuples without NULLs when no join filter is active.
The arithmetic changes use PostgreSQL's overflow checks at the result
width. They cover both operand orders and preserve failure reporting for
active rows. For LIKE patterns with several literal fragments, a
two-byte fragment needs only the two endpoint comparisons on AVX2.
Single bytes go straight to `memchr`.
No new setting or SQL rewrite is required.

## Evidence for each change

Each row compares a commit with its parent at 150,000 rows in auto mode
with PostgreSQL batches. Times are median server execution milliseconds.
The [CSV](measurements.csv) includes both layouts, controls, rejected
trials, percentiles and repeats. Positive percentages mean time saved.

| Commit | Change | Query | Pairs | Before | After | Saved |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| `56446c8` | Constant-length attribute copies | scan_pair | 31 | 1.131 | 0.965 | 14.7% |
| `f4ff83c` | Cached column offsets | scan_single4 | 31 | 0.793 | 0.501 | 36.8% |
| `f4ff83c` | Cached column offsets | nullable_two | 31 | 1.364 | 1.067 | 21.8% |
| `c5ff764` | Checked bigint addition | add8_flat | 41 | 0.794 | 0.702 | 11.6% |
| `8d1ca7c` | Checked integer subtraction | sub4_flat | 41 | 0.767 | 0.679 | 11.5% |
| `3de0bf2` | Checked integer multiplication | mul4_flat | 41 | 0.761 | 0.683 | 10.2% |
| `3722642` | Mixed-width operations | add84 | 41 | 0.813 | 0.696 | 14.4% |
| `170876d` | Single cached filter | like_sparse | 61 | 1.427 | 1.214 | 14.9% |
| `ccfc1e6` | Two-byte LIKE fragments | like_many | 51 | 3.712 | 3.500 | 5.7% |
| `304ae70` | Single-byte LIKE fragments | parts_one | 41 | 4.426 | 4.160 | 6.0% |

These runs are `stepb1`, `stepb7`, `stepb8`, `stepb9`, `stepba`,
`stepbb`, `stepbd`, `stepbe` and `stepbf`. The reverse-order Arrow runs
start with `rev`. For the last three changes `revbd`, `revbe` and `revbf`
compare with the original build. All 18 mixed-width column expressions
improved against their parent by 6.7–14.7% on PostgreSQL batches
and 5.4–14.1% on Arrow. This also cut the variable-divisor bigint
expression `int8` from 1.772 to
1.426 ms. Its additions mix bigint columns with integer constants.

## Trials and regressions that changed the implementation

* A single-column loop saved 49.3% for one column but cost 7.8% for
  two and 10.5% for three (`stepb2`). Unrolling the first three widths
  cost 5.5% for `nullable_last` (`stepb3`).
* A loop limited to three columns missed a four-column opportunity.
  In force mode, `scan_four` saved 17.5% in `textb4` and 42.5% with
  the eight-column limit in `textb7`, both against `46d40be`.
  Reverting the rest of a page to the general loop after a NULL or
  missing column cost 5.6% for `nullable_two` (`stepb5`).
* Allocating offsets for an arbitrary number of columns at scan setup
  cost 3.3% for `length_short` and 2.9% for `like_short` (`textb6`).
  The bounded array in `textb7` brought both within 0.6% of baseline.
* The combined build at `3722642` repeatedly lost 2–3% on `like_sparse`
  at 150k rows. Specializing only integer equality still cost 8.3% on
  that query in force mode (`textbc`). Testing a single cached attribute
  before the tuple walk also helped range, IN and modulo filters. In
  `stepbd`, `sparse_lt`, `sparse_in` and `wide_mod97` saved 12.5%,
  11.3% and 14.1% against `3722642`.
* At `170876d`, `like_many` took 2.4% longer than the original
  build on PostgreSQL batches in `finalpg` and 2.5% longer in `extrapg`.
  This query matches `%ab%cd%ef%`. With a known length of two, GCC
  can skip verification of the middle bytes. Against its parent,
  `ccfc1e6` saved 5.7% on that pattern, 5.3% on `%ab%cd%` and
  4.7% on `%xy%zz%`. The single-byte pattern was unchanged. The
  heap modulo control `wide_mod97` lost 3.3% in this parent run.
  It does not use the string search. See below for the combined tests.
* In force mode at 50k, the single-byte pattern `%a%b%c%` took 1.6%
  longer in `doneforce` and 1.8% longer in `retryforce` compared with
  the original build. Bypassing the indirect search call in `304ae70`
  saved 4.7% against that baseline in `textbf`. The mixed-length pattern
  `%a%bc%` saved 5.0% in the same run.

## Combined results

The first two times are milliseconds in auto mode on PostgreSQL batches
at 150k rows. The four percentages compare `05d7595` with `304ae70` in
the initial sweeps, before repeats. Runs `totalpg` and `totalarrow` used
31 pairs each at 150k rows in auto mode. Run `totalforce` used 31 pairs
at 50k rows. Each covered 302 queries. Run `totallarge` used 31 pairs in
auto mode at 1M rows on 42 selected queries. A dash means the query was
omitted. The plan column in the CSV matters. For example, `scan_four`
uses a plain sequential scan under a vector aggregate in auto mode and
a vector scan in force mode.

| Query | Before | After | PG 150k | Arrow 150k | PG 50k | PG 1M |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `scan_single4` | 0.829 | 0.495 | 40.3% | 39.5% | 39.0% | 15.2% |
| `scan_pair` | 1.130 | 0.648 | 42.7% | 43.3% | 43.3% | 18.5% |
| `scan_three` | 1.489 | 0.851 | 42.8% | 43.4% | 42.9% | 25.5% |
| `scan_four` | 4.780 | 4.849 | -1.4% | -0.1% | 42.5% | — |
| `nullable_two` | 1.627 | 1.075 | 33.9% | 34.8% | 34.2% | 28.4% |
| `nullable_last` | 1.674 | 1.657 | 1.0% | 3.6% | 4.7% | 4.0% |
| `scan_bigexpr` | 1.286 | 0.742 | 42.3% | 41.9% | 42.8% | 24.4% |
| `int8` | 2.277 | 1.419 | 37.7% | 36.5% | 37.9% | 22.7% |
| `integer` | 2.020 | 1.270 | 37.1% | 36.3% | 35.4% | 14.0% |
| `add84` | 1.292 | 0.706 | 45.4% | 45.6% | 45.1% | 24.3% |
| `sub24` | 1.307 | 0.694 | 46.9% | 46.8% | 45.7% | 25.3% |
| `mul42` | 1.288 | 0.715 | 44.5% | 44.7% | 43.5% | 22.6% |
| `add_const` | 1.118 | 0.833 | 25.5% | 24.1% | 25.8% | 12.7% |
| `mul_const` | 1.118 | 0.825 | 26.2% | 25.7% | 25.4% | 12.0% |
| `sub_const` | 1.119 | 0.836 | 25.3% | 25.5% | 24.7% | 12.5% |
| `coalesce` | 1.077 | 0.773 | 28.2% | 27.9% | 27.6% | 18.0% |
| `div4_7` | 1.251 | 0.763 | 39.0% | 38.4% | 38.5% | 14.3% |
| `div84_7` | 1.148 | 0.605 | 47.3% | 47.9% | 47.2% | 38.5% |
| `mod4_128` | 1.251 | 0.751 | 40.0% | 38.4% | 38.3% | 21.0% |
| `signed_mod8_n97` | 1.103 | 0.586 | 46.9% | 47.5% | 46.6% | 39.0% |
| `series_div4_7` | 0.296 | 0.102 | 65.5% | 66.2% | 61.7% | 68.3% |
| `group_int` | 1.891 | 1.390 | 26.5% | 25.0% | 25.2% | 12.1% |
| `filter_mod97` | 1.266 | 0.786 | 37.9% | 35.9% | 37.3% | 19.4% |
| `wide_mod97` | 1.272 | 1.109 | 12.8% | 12.9% | 14.6% | -1.4% |
| `like_sparse` | 1.351 | 1.166 | 13.7% | 12.3% | 9.8% | 9.3% |
| `sparse_eq` | 1.348 | 1.222 | 9.3% | 9.4% | 10.6% | 6.7% |
| `divide` | 1.552 | 1.100 | 29.1% | 29.0% | 29.5% | 0.1% |
| `modulo` | 1.551 | 1.099 | 29.1% | 29.1% | 28.9% | 11.1% |
| `filter_agg` | 1.416 | 0.951 | 32.8% | 32.1% | 31.8% | 3.8% |
| `length_short` | 2.299 | 2.290 | 0.4% | -1.1% | 0.9% | — |
| `scan_count` | 0.143 | 0.145 | -1.4% | 0.0% | 7.0% | — |
| `lazy` | 6.735 | 6.712 | 0.3% | -1.9% | 3.0% | — |
| `like_miss` | 2.799 | 2.843 | -1.6% | -1.3% | -0.5% | — |
| `like_many` | 3.456 | 3.367 | 2.6% | 2.5% | 3.9% | -2.4% |
| `parts_one` | 4.191 | 4.003 | 4.5% | 2.7% | 4.1% | 1.3% |
| `parts_pair` | 3.540 | 3.456 | 2.4% | 1.7% | 3.4% | 2.1% |
| `parts_long` | 4.034 | 4.089 | -1.4% | -1.3% | -0.3% | 0.7% |
| `sparse_two` | 2.494 | 2.480 | 0.6% | 0.3% | 6.5% | — |

## Repeat checks

Across the 302 queries, 273 medians improved in PostgreSQL auto mode,
275 in Arrow auto mode and 286 in PostgreSQL force mode. At 1M rows
40 of 42 improved. The columns and expressions that slowed down in the
first report (`int8`, `add_const`, `mul_const`, `sub_const` and
`coalesce`) improved across all four sweeps.

I repeated cases that took over 1.5% longer with the server order
reversed on another CPU. The CSV includes both the original comparisons
and these repeats. This threshold selects cases to rerun. It is not a
statistical confidence bound.

* In `confirmpg`, `null_series` went from 0.070 to 0.069 ms and
  `like_miss` from 2.934 to 2.949 ms (0.5% slower). The Arrow
  `lazy` control went from 6.778 to 6.767 ms in `confirmarrow`.
* In force mode, `series_mul` and `sub4_series` each took one
  microsecond longer in the first sweep. In `confirmforce` both
  had identical medians to the baseline, 0.057 and 0.060 ms.
* The 150k `sparse_two` control uses a plain index scan. A 3.4%
  difference between two servers running the original binary
  (`freshbase`) was larger than the difference in the final sweep.
  In `confirmindex`, 1,001 pairs on `point` and `minmax` yielded
  identical medians of 0.002 and 0.011 ms, respectively.
* At 1M rows, the wide modulo filter took 1.45% longer initially.
  The reversed run saved 7.5% and a fresh pair of servers saved 6.9%.
  The three-fragment LIKE query took 2.4% longer initially, 1.1% longer
  on reversal and 0.7% longer with the fresh servers.
  Two additional 101-pair runs saved 1.0% and 0.5% (`longpg` and
  `longrev`). Two servers with the same final binary differed by
  1.7% (`longsame`). This query has no clear gain at 1M rows.

The fresh-server checks in `verify` also show why small differences
need care. For example, `lazy` uses a plain sequential scan in auto
mode. The PostgreSQL layout took 4.4% longer in `verifypg` and 1.6%
longer in `repeatauto`, yet saved 1.2% on the original servers in
`compareauto`. Both force-mode runs with a vector scan saved about 3%.

I also ran 23 queries in auto and force mode on both layouts at 10k
rows (201 pairs, `mid`) and 1k rows (301 pairs, `micro`). At 10k,
87 of the 92 medians improved and none lost more than 1.5%. At 1k,
auto generally used native plans. Several force-mode medians varied by
a few microseconds. For example, the PostgreSQL two-column sum went
from 16 to 19 µs initially and from 19 to 16 µs on reversal and on
fresh servers. The short LIKE control took 1–2 µs longer on several
runs and tied at 28 µs in the 1,001-pair `verifymini` run. The CSV
retains all these results, including `reversemini` and `repeatmini`.

These are warm synthetic tests on one host. In particular, the results
for very small inputs, text-heavy scans and plans that use PostgreSQL's
own scan cannot establish a general absence of regressions.

## How to reproduce

This used the full PostgreSQL build from the
[first report](../2026-12-12-constant-arithmetic/README.md#method) on
an AMD Ryzen 9 9955HX3D with GCC 14.2. Each server used the same PostgreSQL
executable with its own pg_vexec build, UTF-8, C locale, 256 MB each of
shared and temporary buffers and 4,096-row batches. The extension was
preloaded and created on both servers.

[bench.py](bench.py) adds table definitions and queries to the paired
driver. It pins both backends to one CPU, turns off JIT and parallel
query and checks that results and plan node types agree. After three
warmups, it alternates which server runs first. Execution time comes
from EXPLAIN ANALYZE with per-tuple timing off. It excludes setup,
planning and client time. Median, p10 and p90 are in milliseconds.
The CSV puts the older build first and recalculates time saved as
`100 * (1 - after_ms / before_ms)`. In `reverse` runs the newer build
was the first socket argument.

Set PGUSER and PGDATABASE for local psql access. Run from this directory
on a host where the client can set backend CPU affinity. The 1M example
uses a subset. The CSV lists the queries for every run.

```sh
python3 bench.py /tmp/base/sock /tmp/new/sock --cpu 5 --modes auto --pairs 31
python3 bench.py /tmp/new/sock /tmp/base/sock --cpu 7 --layout arrow --modes auto --pairs 31
python3 bench.py /tmp/new/sock /tmp/base/sock --cpu 6 --rows 50000 --modes force --pairs 31
python3 bench.py /tmp/base/sock /tmp/new/sock --cpu 4 --rows 1000000 --modes auto --pairs 31 \
  --queries scan_pair nullable_two group_int integer int8 div4_7 wide_mod97 like_sparse like_many
python3 ../2026-12-12-constant-arithmetic/check.py /tmp/new/sock
```

## Correctness

At `304ae70`, a fresh build passed all 50 extension tests, 12
metamorphic cases and all 243 PostgreSQL tests in each of installed,
off and explain configurations. The benchmark and regression builds
had identical machine code in the .text sections of all 104 pg_vexec
object files. The new heap cases compare forced
page and slot scans with native PostgreSQL for both batch layouts.
They cover NULLs that shift offsets, missing defaults, UUIDs, partial
batches and single filters. The text tests compare LIKE and NOT LIKE
over datum, offsets and view layouts with two-byte fragments crossing
vector boundaries.

All 3,090 integer division and remainder expressions per batch layout
matched native PostgreSQL. Rebuilding with AVX2 dispatch disabled in
a copy of the server headers passed the same comparisons and the
arithmetic and text metadata regression tests. Performance measurements
used the regular build with AVX2 available.
