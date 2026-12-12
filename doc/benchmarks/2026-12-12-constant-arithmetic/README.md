# Constant integer arithmetic on REL_19_STABLE

These experiments compare pg_vexec at `05d7595` with `46d40be` on unmodified
PostgreSQL 19.0, commit `29552d60514c85a069245110f3754f21ea8be32e`.

The [follow-up measurements](../2026-12-12-fixed-columns/README.md)
cover the later scan, arithmetic and text changes against the same
starting build, including the controls that slowed down here.

## When this helps

Check for a column divided by a constant, bucketing with `id % 128`, or
a filter such as `id % 97 = 7`. The expression kernel recognizes a flat
left operand and a constant right operand at execution time. This also
covers parameters represented as constants. There is no need to change
SQL or planner settings. A divisor read from a different column still
uses the original path. A wide scan that rejects rows in the heap
prefilter before the expression runs may see little change.

## Evidence for each change

Each row compares a commit with its immediate parent in auto mode,
PostgreSQL batch format, 150,000 rows. Times are median execution
milliseconds. See [measurements.csv](measurements.csv) for both layouts,
percentiles, trials and repeats. Positive percentages mean time saved.

| Commit | Change | Query | Pairs | Before | After | Saved |
| --- | --- | --- | ---: | ---: | ---: | ---: |
| `2378954` | Bias and mask powers of two | group_int | 41 | 1.928 | 1.759 | 8.8% |
| `196379d` | Exact integer reciprocal | div4_7 | 41 | 1.299 | 1.152 | 11.3% |
| `da63695` | Signed 64-bit multiplier | series_div8_7 | 41 | 0.223 | 0.195 | 12.6% |
| `b86f009` | AVX2 signed masks | signed_mod4_128 | 41 | 1.258 | 0.833 | 33.8% |
| `29840aa` | Remainder from quotient | signed_mod8_n97 | 41 | 1.128 | 0.914 | 19.0% |
| `2cd53a2` | Mixed-width division | div84_7 | 41 | 1.133 | 0.915 | 19.2% |
| `b6484d4` | Zero unit remainders | series_mod8_n1 | 61 | 0.124 | 0.111 | 10.5% |
| `d7b0db9` | AVX2 high products | series_mod4_7 | 41 | 0.181 | 0.104 | 42.5% |
| `46d40be` | Checked int4 addition | integer | 51 | 2.083 | 1.815 | 12.9% |

The parent runs use `step01`, `02`, `04`, `08`, `09`, `10`, `11` and `12`,
respectively. The corresponding `rev` runs reversed server order on
Arrow batches. `identical` and `step03` compare the same code on two
servers. `check04` repeated bigint tests after the first heap loss of
3.1% on `div8_7`. Three repeats saved 1.8–2.1%.

The initial scalar mask loop made an unpredictable branch for each
signed input. Merging it with the reciprocal loop in `trial-merged`
also increased time on positive bigint series from 0.150 to 0.167 ms.
Explicit scalar sign bits (`trial-sign`) and fixed blocks of 16
(`trial-block`) improved mixed signs but cost 6.8% and 9.4% on positive
int4 series. The AVX2 version improved both. A branchless scalar loop
handles tails and machines without AVX2. A unit divisor bypasses both
loops, including the `MIN % -1` case.

The reciprocal is calculated once per batch. Rounding it strictly up
ensures the shifted product can be corrected with one sign bit, even
for exact negative multiples. A double-width integer holds the product.
The code documents the error bound. Zero divisors and overflowing
negations still set the row failure bits for evaluation by PostgreSQL.

## Method

The host was an AMD Ryzen 9 9955HX3D with GCC 14.2 and the default
PostgreSQL optimization flags. The first eight parent tests used a build without ICU,
readline or zlib. Combined tests used ICU, libxml, LZ4, Zstandard and zlib
without readline. Both servers in a pair shared the PostgreSQL executable
and loaded separate extension libraries. Each used UTF-8 with the C locale,
256 MB each of shared and temporary buffers and 4,096-row batches.

[bench.py](bench.py) extends the existing paired driver. It pins both
backends to one CPU, checks matching results and plan node types, warms
each query three times, alternates execution order and measures server
execution with EXPLAIN ANALYZE and per-tuple timing disabled. Setup,
planning and client time are excluded. JIT and parallel query are off.
The signed input uses integer hashes. The first five trial numbers
preceded addition of that table to setup. The CSV always lists the older
build first, including when `order=reverse`.

To rerun, preload vexec and create the extension on each server. Use the
same client environment for both local sockets, with permission to set
backend CPU affinity.

```sh
python3 bench.py /tmp/base/sock /tmp/new/sock --cpu 5 --modes auto --pairs 41
python3 bench.py /tmp/new/sock /tmp/base/sock --cpu 7 --layout arrow --modes auto --pairs 41
python3 bench.py /tmp/base/sock /tmp/new/sock --cpu 6 --rows 50000 --modes force --pairs 31
python3 check.py /tmp/new/sock
```

## Checking the combined result

The eight division and remainder commits together exposed a slowdown
of about 2% on `integer`, which calculates
`sum((id+7)*(b::int+3)/(b::int+1))`. Runs `allpg`, `repeatpg`,
`repeatfarrow` and `balance1` reproduced it. Splitting the expression
showed losses on the numerator and denominator. The variable division
loop itself had identical machine instructions. The ninth change uses
`pg_add_s32_overflow` for the same-width sums. See `stepf2` against
`d7b0db9` and `revf2` against the starting build. Those tests used the
full server build. The arithmetic object was byte-identical after
moving the helper and adding a debug assertion.

The table compares all nine changes with `05d7595`. The first two times
are milliseconds in auto mode on PostgreSQL batches at 150k rows. The
four percentage columns show time saved in each sweep. The first two
sweeps used auto mode at 150k rows, then force at 50k and auto at 1M.
The 150k and 50k sweeps contain 213 queries each. The 1M sweep contains
28 queries. A dash indicates an omitted case.

| Query | Before | After | PG 150k | Arrow 150k | PG 50k | PG 1M |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `div2_7` | 1.309 | 1.134 | 13.4% | 12.7% | 14.8% | 3.7% |
| `div4_7` | 1.281 | 1.13 | 11.8% | 13.0% | 15.5% | 0.2% |
| `div8_7` | 1.357 | 1.218 | 10.2% | 10.8% | 8.8% | 1.5% |
| `div84_7` | 1.138 | 0.922 | 19.0% | 19.2% | 18.4% | 17.7% |
| `signed_div8_n97` | 1.111 | 0.917 | 17.5% | 17.3% | 16.5% | 16.0% |
| `series_div4_7` | 0.293 | 0.098 | 66.5% | 66.7% | 62.0% | 68.2% |
| `mod4_128` | 1.283 | 1.102 | 14.1% | 12.7% | 15.5% | 2.5% |
| `mod4_7` | 1.273 | 1.105 | 13.2% | 12.7% | 14.0% | 2.0% |
| `signed_mod4_128` | 1.023 | 0.828 | 19.1% | 19.4% | 18.1% | 16.9% |
| `signed_mod8_n97` | 1.119 | 0.92 | 17.8% | 19.0% | 18.0% | 18.2% |
| `series_mod4_128` | 0.295 | 0.099 | 66.4% | 67.8% | 63.0% | 69.5% |
| `series_mod4_7` | 0.294 | 0.102 | 65.3% | 66.1% | 61.1% | 67.8% |
| `group_int` | 1.906 | 1.708 | 10.4% | 10.3% | 10.5% | 9.4% |
| `filter_mod97` | 1.319 | 1.104 | 16.3% | 16.2% | 13.7% | 1.8% |
| `wide_mod97` | 1.296 | 1.302 | -0.5% | 0.7% | -0.9% | — |
| `integer` | 2.05 | 1.826 | 10.9% | 11.2% | 10.6% | 6.6% |
| `divide` | 1.575 | 1.576 | -0.1% | -0.5% | -0.2% | 7.0% |
| `modulo` | 1.567 | 1.576 | -0.6% | -0.3% | -0.2% | 3.0% |
| `int8` | 2.326 | 2.311 | 0.6% | 0.4% | -0.2% | -1.7% |
| `filter_agg` | 1.443 | 1.437 | 0.4% | 0.1% | -0.2% | 5.8% |

I repeated cases slower by more than 1.5% with reversed server order.
The CSV preserves the initial results and the `rerun`, `verify` and
`more` measurements. These are warm synthetic tests on one machine.
A few controls remain worth investigating. At 150k rows `add_const`,
`mul_const`, `sub_const` and `coalesce` were about 2–3% slower in several
sessions. Two servers with identical arithmetic objects also differed by
up to 2.2% on these queries (`verify6`). At 1M rows the variable bigint
expression `int8` was 1.7% slower initially and ranged from 3.2% slower
to 0.5% faster on repeats. The same expression was 0.6% faster at 150k.
These results prompted further checks on narrow scans and integer
expressions. They do not imply a performance guarantee on other inputs.

## Correctness

[check.py](check.py) compares materialized results in both directions
with EXCEPT ALL. It requires vector kernels without fallback in the
projection plan. It covers large signed values, powers of two and their
neighbors, random divisors, all smallint dividends for selected divisors,
NULLs and partial batches. All 3,090 expressions per format matched
native PostgreSQL on the full build. The same checks passed at `d7b0db9`
with AVX2 disabled in a copy of the PostgreSQL headers. The extended
`vexec_arithmetic` test includes division errors and generic plan reuse.

At `d7b0db9` the minimal build failed four extension tests involving
frame sizes, ICU and XML. Rebuilding PostgreSQL with the full options
above passed all 50 extension tests, 12 metamorphic cases and 243
PostgreSQL tests in each of installed, off and explain. No expected
outputs were relaxed. The ninth change passed the extended arithmetic
test and native comparisons.
