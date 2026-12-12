# pg_vexec date and text benchmarks on REL_19_STABLE

The baseline is pg_vexec `d54ba11`. The final code is `833e1cd`. Both use
unmodified PostgreSQL `REL_19_STABLE` at
`29552d60514c85a069245110f3754f21ea8be32e`. DuckDB source references
use `bdceff3c1f15dae2dff269d4fb7fcc41e09ab206`. All measurements compare
pg_vexec builds running the same SQL.

## Where the changes help

For reporting queries, look first for casts of timestamps to dates and
weekday filters. For text searches, check the length of the values and
the literal. At 150k rows the timestamp-to-date filter fell from 2.669
to 1.056 ms and the timestamp weekday sum fell from 2.923 to 1.425 ms.
Searching 128-byte strings with `NOT LIKE '%ab%'` took 4.200 ms, down from
7.055 ms. These times use the PostgreSQL batch format in automatic mode.
Searching short group names for two bytes brought much smaller changes
with the default layouts. With offsets explicitly enabled, that search
saved 17.7%. Applications can keep their SQL and planner settings.

The table shows reductions in median execution time against the baseline.
The 50k and 150k runs covered 113 queries per layout with 50 and 51
pairs respectively. The 1M column covers 22 queries with 31 pairs on
PostgreSQL batches. Negative numbers indicate slower medians. A dash
means the query was omitted at that size. See the `v15_` runs in
[measurements.csv](measurements.csv) for all queries and the controls
below for the effects of variable host load.

| Query | 50k force PG | 50k force Arrow | 150k auto PG | 150k auto Arrow | 1M auto PG |
| --- | ---: | ---: | ---: | ---: | ---: |
| `date_filter` | 60.1% | 55.3% | 60.4% | 55.5% | 54.5% |
| `ts_filter` | 9.8% | 7.8% | 13.1% | 7.2% | 7.5% |
| `ts_year` | 17.2% | 15.4% | 14.1% | 14.9% | 16.2% |
| `ts_month` | 16.2% | 15.0% | 14.7% | 15.1% | 13.5% |
| `dow` | 48.3% | 45.3% | 48.5% | 45.5% | 43.1% |
| `ts_dow` | 52.7% | 49.2% | 51.2% | 49.2% | 48.1% |
| `ts_doy` | 24.3% | 22.8% | 22.0% | 22.2% | 20.8% |
| `trunc_day` | 4.6% | 3.2% | 3.2% | 2.6% | 2.9% |
| `trunc_min` | 3.4% | 1.6% | 1.1% | 1.5% | — |
| `trunc_ms` | 9.3% | 8.3% | 9.3% | 8.4% | 6.5% |
| `trunc_us` | 18.0% | 14.8% | 17.5% | 14.7% | 14.2% |
| `eq` | 15.5% | 12.4% | 15.7% | 10.4% | 5.1% |
| `wildcard` | 20.5% | 7.2% | 20.0% | 6.6% | 4.6% |
| `like_many` | 45.0% | 38.8% | 37.6% | 28.4% | 27.4% |
| `like_contains` | 49.4% | 38.9% | 40.5% | 30.7% | 26.9% |
| `like_short` | 14.5% | 5.1% | 14.4% | 5.0% | 16.0% |
| `like_anchors` | 8.2% | 4.4% | 7.6% | -2.4% | 12.2% |
| `like_three` | 11.1% | 5.6% | 6.1% | 3.5% | — |
| `like_four` | 6.9% | 5.6% | 8.1% | -0.5% | — |
| `like_long` | 7.4% | 3.1% | 10.6% | 4.7% | — |
| `like_small` | 0.8% | -0.4% | -2.6% | -2.6% | -0.3% |
| `like_32` | 0.6% | -0.7% | 5.0% | -2.0% | -0.4% |
| `like_4` | 42.1% | 33.9% | 37.6% | 33.2% | — |
| `like_miss` | 26.0% | 17.3% | 21.7% | 15.2% | 15.4% |
| `group_int` | 0.1% | 0.4% | 0.5% | 0.1% | -1.7% |
| `case_mixed` | 2.3% | 0.9% | 0.5% | -0.1% | 0.3% |
| `ts_epoch` | 0.1% | -0.9% | -6.4% | -1.7% | 1.9% |

## Each commit against its parent

These medians are in milliseconds with `vexec.mode=auto` and PostgreSQL
batches. The `966dcda` row explicitly sets `vexec.batch_varlena_layout=offsets`.
Every other row uses the default variable-length layout. The `d3525d4`
and `833e1cd` rows use `--payload mixed` to generate many near matches.

| Commit | Query | Rows | Pairs | Parent (ms) | After (ms) | Time saved |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `ba45635` | `date_filter` | 150,000 | 41 | 2.599 | 1.031 | 60.3% |
| `169c39b` | `ts_filter` | 150,000 | 41 | 1.197 | 1.078 | 9.9% |
| `dc9aa54` | `ts_year` | 150,000 | 41 | 2.407 | 1.990 | 17.3% |
| `614a9a3` | `ts_dow` | 150,000 | 41 | 2.654 | 1.330 | 49.9% |
| `aa7a973` | `ts_doy` | 150,000 | 41 | 2.861 | 2.268 | 20.7% |
| `d82f501` | `trunc_ms` | 150,000 | 61 | 1.269 | 1.145 | 9.8% |
| `966dcda` | `like_small` | 150,000 | 41 | 2.747 | 2.304 | 16.1% |
| `395b066` | `like_contains` | 50,000 | 41 | 1.942 | 1.016 | 47.7% |
| `cfcd5ec` | `eq` | 50,000 | 41 | 0.884 | 0.750 | 15.2% |
| `672d537` | `wildcard` | 150,000 | 41 | 2.534 | 2.090 | 17.5% |
| `d3525d4` | `like_near31` | 25,000 | 61 | 4.560 | 1.898 | 58.4% |
| `6c31bac` | `like_short` | 50,000 | 51 | 0.869 | 0.771 | 11.3% |
| `ad87654` | `like_anchors` | 50,000 | 61 | 0.956 | 0.874 | 8.6% |
| `9348a87` | `like_long` | 50,000 | 61 | 0.978 | 0.894 | 8.6% |
| `833e1cd` | `like_late` | 50,000 | 61 | 0.958 | 0.877 | 8.5% |

## Source observations and implementation

* `ba45635` and `169c39b` draw on `Timestamp::GetDate` and
  `TryFromDatetime` in DuckDB's `src/common/types/timestamp.cpp`.
  PostgreSQL dates and timestamps use the same epoch. Divide microseconds
  by a day, rounding down before the epoch. In the reverse direction check
  the range before multiplying. Both casts preserve infinities and let
  PostgreSQL replay errors on the rows that need them.
* `dc9aa54` follows the timestamp overloads in
  `extension/core_functions/scalar/date/date_part.cpp`. Only the day
  is needed for calendar fields, so use PostgreSQL's `j2date` directly.
  `614a9a3` and `aa7a973` follow `ExtractISODayOfTheWeek` and
  `ExtractDayOfTheYear` in `src/common/types/date.cpp`. Use `j2day`
  for weekdays and subtract the Julian day of January 1 for day of year.
  Existing UTC checks for timestamps with time zone stay in place.
* `d82f501` specializes fixed units as in `TruncFixed` in
  `extension/core_functions/scalar/date/date_trunc.cpp`. The compiler
  sees the divisor in each loop. PostgreSQL handles larger calendar units.
* `966dcda` takes the backwards traversal of empty bitmap words from
  `WindowBoundariesState::FindPrevStart` in
  `src/function/window/window_boundaries_state.cpp`. The last nonempty
  word gives the last selected row with one highest-set-bit operation.
* `395b066` applies the candidate rejection idea in
  `src/function/scalar/string/contains.cpp` to pg_vexec's existing AVX2
  search. When at least one complete vector fits, test the final 32 legal
  starts for matching endpoints before entering the scalar tail. Both
  reads stay inside the string. Short strings keep the scalar loop.
* `cfcd5ec` adapts constant string dispatch from
  `src/include/duckdb/common/vector_operations/string_comparison.hpp`.
  Decode a constant once per batch, preserving the dedicated offsets path
  and existing collation and blank-padding rules.
* `672d537` follows constant pattern simplification in
  `src/optimizer/rule/like_optimizations.cpp` and the empty prefix case
  in `src/function/scalar/string/prefix.cpp`. For an all-percent pattern,
  use the active rows after strict NULL handling. NOT LIKE leaves the
  initially clear bitmap unchanged. Neither case needs the payload.
* `d3525d4` targets the repeated near matches that lead DuckDB's
  `ContainsLong` in `src/function/scalar/string/contains.cpp` to switch to
  Knuth-Morris-Pratt search. In pg_vexec, if every AVX2 lane matches
  both ends and the two 32-byte loads overlap, they must cover one run
  of identical bytes. Test just the first candidate. At literal length
  33 the loads can cover different bytes, so keep checking every candidate.
* `6c31bac` draws on the short byte comparisons in
  `src/function/scalar/string/prefix.cpp` and the length test in
  `src/function/scalar/string/suffix.cpp`. After reserving space for both
  anchored segments, compare a one-byte segment directly. The time for
  `a%f` fell by 10.1% on PostgreSQL batches and 8.0% on Arrow.
* `ad87654` applies the same idea to two-byte segments. A constant
  length lets the compiler inline the comparison without assuming
  alignment. A separate check of space for both anchors prevents an
  input like `aba` matching `ab%ba`.
* `9348a87` uses DuckDB's prefix rejection in `prefix.cpp` for longer
  anchors. A mismatch in either of the first two bytes can reject the
  anchor. On a match, compare just the remaining bytes.
* `833e1cd` builds on the fixed-width comparisons in DuckDB's
  `contains.cpp`. Two loads from opposite ends cover an anchor of two
  through eight bytes. Use two-byte comparisons up to length four and
  four-byte comparisons up to length eight. A longer anchor uses a
  four-byte prefix test and an exact comparison for the rest.

## Experiments that changed the implementation

* Moving the final AVX2 block into the main loop (`tail`) raised
  `like_small` from 0.738 to 0.820 ms. Moving it out (`overlap`) and
  changing the bounds (`bounds`) still cost 8.8% and 8.0%. GCC emitted
  an out-of-line search helper in the latter build. With forced inlining,
  searching the full overlapping block took 6.088 ms for `like_near31`
  against 4.254 ms for the parent. Masking duplicate positions still
  cost 10.7%. Testing for an empty candidate mask and retaining the scalar
  check on a possible hit kept this control within 0.3% of the parent.
* Merging constant equality with the offsets loop (`eq`) increased
  offsets `like_contains` times by 4.2% at 50k rows and 4.9% in the 150k
  reverse run. Separate loops kept the reverse run within 0.3%. A
  standalone all-percent kernel (`wild`) cost 4.6% and 6.7% on
  `like_short`. Putting the check in the existing kernel kept the reverse
  run within 0.1%. These are observed cross-query effects. The experiments
  do not establish their compiler or hardware cause.
* Testing all changes together at `672d537` exposed a 9.5% slowdown for
  both `like_near` and `like_near31` on repetitive text at 25k rows.
  Reversing the servers at 50k reproduced a 9.3% loss for `like_near`.
  The repeated-byte change cut the parent times from 5.631 to 2.705 ms
  and 4.560 to 1.898 ms. The final build saved 45.4% and 54.3% against
  the original baseline in `v15_mixed`. A 1.9% loss on `like_short`
  in `runs_reverse` led to the one-byte anchor experiment.
* The first twelve changes improved `a%f` but left `ab%cd` slower in
  six Arrow repeats (`outlier_arrow_*`, 51 pairs each) with a median
  loss of 1.48%. Against that build, `ad87654` saved 8.6% on PostgreSQL
  batches and 4.9% on Arrow at 50k. The reverse runs at 150k saved 7.9%
  and 6.1% respectively. Three-byte and eight-byte anchor controls stayed
  within 1% of the parent on those reverse runs.
* Against the original baseline, `ad87654` took 1.7% longer for
  `abcd1234%1234efab` over 150k PostgreSQL rows in `confirm_postgres_reverse`.
  Checking the first two bytes also for longer anchors saved 8.6% for
  this query and 8.3% for `abc%def` at 50k against `ad87654`. On mixed
  input, matching `aaa%aaa` and `aaaaaaaЖ%aaaaaaaa` saved 2.0% and 2.7%.
  Failing at the third byte in `aab%aaa` was 0.1% slower.
* The `aab%aaa` case was slower against the original baseline in four
  new sessions, by a median 1.71% with `9348a87` (`balanced_mixed_*`).
  A prototype that special-cased only three and four bytes (`edge`)
  cut the time for a third-byte miss by 8.2% but cost 2.5% on the longer
  match `aaaaaaaЖ%aaaaaaaa`. Extending the fixed-width check through
  eight bytes saved 8.5% for the miss and 1.5% for the longer match.
  `like_short` was 1.6% slower than the parent in the 50k PostgreSQL
  run. Against the original baseline that query saved 14.4% at 150k rows.
  The final build saved 6.2% on the third-byte miss and 7.6% on the
  fourth-byte miss at 25k rows with the mixed payload.

## Method and reproduction

The host was an AMD Ryzen 9 9955HX3D with AVX2 and GCC 14.2. PostgreSQL
19.0 used release settings with ICU, libxml, LZ4 and Zstandard, without
readline. Each version used the same PostgreSQL binaries and a separate
cluster. In the final comparison each server pair shared the same
postgres executable through hard links and had distinct extension
libraries. The library paths and hashes were verified. Build each
revision with [build.sh](../../../test/vexec/build.sh) against its own
installation. Set `PG_CONFIG` to that installation's
`pg_config` and `VEXEC_SRC` to the revision. The optional Flight, Parquet
and Python modules were excluded. Initialize as in
[lib.sh](../../../test/vexec/lib.sh) with C locale, UTF8, vexec preloaded,
256 MB shared buffers and 384 MB temp buffers. Create the vexec extension
in the postgres database. Use the default 4,096-row batches.

[bench.py](bench.py) extends the existing
[paired driver](../2026-12-12-expressions-and-aggregates/paired.py).
Both sessions use equivalent temporary tables with short group names,
128-byte repeated MD5 strings and timestamps on both sides of the epoch.
The mixed payload is seven copies of `a`, one `Ж` and another 119 copies
of `a`. The sessions use UTC and disable JIT and parallel query.
The driver checks sorted results and plan node sequences including custom
providers. It pins both backends to one logical CPU and alternates which
server goes first in each pair. After three warmup pairs, it records
server execution time in milliseconds from
`EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)`, excluding planning. The host was shared. Some 50k and 150k measurements
ran while correctness suites used other CPU cores. The million-row run
and final repeats followed the main suites. Some additional native
comparisons ran on separate cores around the start of the larger test.

Run the driver as the server OS user in the same PID namespace. Substitute
the socket directories and CPUs available on the host. The two socket
pairs here allow independent cluster instances for each batch layout.

```sh
export PGUSER=postgres PGDATABASE=postgres
bench=doc/benchmarks/2026-12-12-datetime-and-text
old=/tmp/tbb/sock
new=/tmp/tbw/sock
for layout in postgres arrow
do
    auto_cpu=6
    force_cpu=5
    if [ "$layout" = arrow ]
    then
        old=/tmp/tab/sock
        new=/tmp/taw/sock
        auto_cpu=7
        force_cpu=6
    fi
    python3 "$bench/bench.py" "$old" "$new" --cpu "$auto_cpu" --layout "$layout" \
        --rows 150000 --pairs 51 --modes auto
    python3 "$bench/bench.py" "$new" "$old" --cpu "$force_cpu" --layout "$layout" \
        --rows 50000 --pairs 50 --modes force
done
old=/tmp/tbb/sock
new=/tmp/tbw/sock
python3 "$bench/bench.py" "$old" "$new" --cpu 6 --rows 1000000 --pairs 31 \
    --modes auto --queries date_filter ts_filter ts_year ts_month dow ts_dow \
    ts_doy ts_epoch trunc_day trunc_ms trunc_us eq wildcard like_many \
    like_contains like_small like_miss like_short like_32 group_int case_mixed like_anchors
python3 "$bench/bench.py" "$old" "$new" --cpu 6 --rows 25000 --pairs 61 \
    --payload mixed --modes auto --queries like_near like_near31 like_early \
    like_miss like_small like_32 like_4 like_many eq_long eq_cols \
    like_hit3 like_hit4 like_hit8 like_late like_late4 like_long like_three
PGOPTIONS='-c vexec.batch_varlena_layout=offsets' \
    python3 "$bench/bench.py" "$old" "$new" --cpu 6 --rows 150000 --pairs 61 \
    --modes auto --queries like_any like_small like_contains like_miss like_early \
    like_many like_sparse like_prefix eq ne
python3 "$bench/check.py" "$new"
python3 "$bench/../2026-12-12-expressions-and-aggregates/check_like.py" "$new"
```

[measurements.csv](measurements.csv) contains the medians and 10th and
90th percentiles for each query and run. `parent` compares each commit
with its parent. `combined` compares the original baseline with the final
code. `intermediate` compares the baseline with an earlier combination.
`rejected` names uncommitted experiments with a `trial-` prefix.
`control` compares two instances running the same build.
`order=reversed` means the candidate socket came first on the command
line. All columns in the file use the original direction, including
`reduction_pct = 100 * (1 - after_ms / before_ms)`. The `format` value
for `varlena` means the batch format selects the default string layout.

## Controls and repeats

### Choosing the server setup

In the twelve-change build (`6c31bac`), the `lazy` control showed a
0.5–1.1% loss in four repeats. This query applies `id::text LIKE '%7%'`
in a native sequential scan and passes the qualifying rows to a vector
aggregate. Two instances of the same baseline differed by 1.0% and two
instances of the twelve-change build differed by 3.8%.

I ran two more experiments on `lazy` and the `group_int` control. Each
used 12 fresh pairs of connections, 150k rows, 31 timed pairs per query
and mode, and PostgreSQL batches. The `session` runs rotated among
three cluster pairs with byte-identical copies of the postgres executable.
The `shared` runs used two fresh cluster pairs with equal-length paths
and hard links to the same executable within each pair. The loaded
extension paths and hashes were checked separately. Both experiments
rotated through CPUs 6, 7, 5 and 4, reversed socket order on odd runs
and switched mode order every two runs.

The table reports the median percentage reduction across the 12 runs,
calculated from the unrounded ratios.

| Servers | `lazy` auto | `lazy` off | `group_int` auto | `group_int` off |
| --- | ---: | ---: | ---: | ---: |
| Separate copies | -0.49% | -2.38% | 0.29% | 1.43% |
| Shared executable | 0.91% | 0.39% | 0.00% | -0.31% |

To include the off mode in one such run, call the driver directly from
this directory. For the next run swap the sockets, resetting the sessions.

```python
from types import SimpleNamespace
from bench import paired

args = SimpleNamespace(before="/tmp/base/sock", after="/tmp/anchor/sock",
                       rows=150000, cpu=6, layout="postgres", payload="ascii",
                       pairs=31, queries=["lazy", "group_int"], modes=["off", "auto"])
with paired.connect(args.before) as a, paired.connect(args.after) as b:
    paired.run(args, [a, b])
```

### Repeats of the final build

The first sweeps had occasional slower medians. I repeated cases over
1.5% slower, along with controls for unaffected operators. I swapped
server pairs between layouts, reversed socket order for the scan
queries and changed CPUs for the automatic-mode runs. The margin
served to select repeats.
The experiment does not establish a universal bound on performance.
The `repeat15_` runs used 100 pairs in automatic mode at 150k rows, 101
pairs in forced mode at 50k rows, 40 pairs at 1M rows, 120 pairs on the
mixed payload at 50k rows and 2,000 pairs for index controls.

| Query at 150k | PG | PG repeat | Arrow | Arrow repeat |
| --- | ---: | ---: | ---: | ---: |
| `like_short` | 14.4% | 13.9% | 5.0% | 6.3% |
| `like_anchors` | 7.6% | 7.2% | -2.4% | 5.1% |
| `like_three` | 6.1% | 5.8% | 3.5% | 5.1% |
| `like_four` | 8.1% | 6.1% | -0.5% | 6.0% |
| `like_long` | 10.6% | 6.2% | 4.7% | 6.0% |
| `like_small` | -2.6% | -0.2% | -2.6% | 1.2% |
| `like_32` | 5.0% | 0.1% | -2.0% | 0.5% |
| `like_prefix` | -2.1% | -0.2% | -1.8% | 1.4% |
| `ts_epoch` | -6.4% | -0.4% | -1.7% | 0.0% |
| `case_mixed` | 0.5% | -0.3% | -0.1% | 4.0% |
| `group_int` | 0.5% | 0.2% | 0.1% | 1.1% |
| `lazy` | -0.8% | -2.2% | 0.8% | -0.4% |

Of 42 cases where the initial median was more than 1.5% slower, 39
came back within that margin or faster. A point lookup originally
reported twice the time in one configuration. Two thousand pairs gave
2 µs on both builds, and the index min/max control took 11 µs on both
builds in both layouts. The third-byte miss on mixed input improved
6.3% on PostgreSQL batches and 3.6% on Arrow in the 120-pair repeat.

Three initial losses exceeded 1.5% again on the first repeat. To check
these and other controls, I ran four fresh pairs of sessions, rotating
through CPUs 7, 6, 5 and 4 with both pairs of servers and alternating
socket order. The `balance15_` runs used 31 timed pairs at 1M rows,
51 at 150k and 81 on mixed input at 50k. The last column reports the
median of the four percentage reductions calculated before rounding.

| PostgreSQL batches | Rows | First run | First repeat | Four fresh sessions |
| --- | ---: | ---: | ---: | ---: |
| `affine` | 150,000 | -2.7% | -1.6% | 1.21% |
| `filter_agg` | 150,000 | -2.7% | -1.8% | -0.25% |
| `group_int` | 1,000,000 | -1.7% | -5.8% | 2.66% |
| `case_mixed` | 1,000,000 | 0.3% | — | -3.57% |
| `like_small` | 1,000,000 | -0.3% | — | -0.83% |
| `like_small` | 150,000 | -2.6% | -0.2% | 1.15% |
| `lazy` | 150,000 | -0.8% | -2.2% | -1.08% |

The 1M-row `case_mixed` reductions ranged from -4.7% to 8.0% across
the four sessions. Two longer runs (`long15` and `long15_reverse`, 121
and 120 pairs) gave 8.8% and -0.8% for that control and -0.2% and 0.5%
for `like_small`. The `lazy` control remained 1.08% slower across the
four fresh sessions. It uses a native scan and an unchanged aggregate.
Small effects of that size are hard to separate from server variation
on this host. The tests found no repeatable material slowdown in the
targeted date and text operations. These measurements cover this CPU,
these queries and warm temporary tables. They cannot rule out losses on
other workloads.

## Correctness on PostgreSQL 19.0

* [suite.sh](../../../test/vexec/suite.sh) passed all 50 tests and 12
  metamorphic cases on both release and `--enable-cassert` builds.
  [pgregress.sh](../../../test/vexec/pgregress.sh) passed all 243 tests
  in each of the installed, off and explain configurations.
* [check.py](check.py) passed 266 ordered comparisons against native
  PostgreSQL on release, assertion-enabled and scalar builds. These
  include the timestamp limits, pre-epoch midnights,
  infinities, NULLs, UTF8, long values, partial batches, sparse masks and
  mismatches at each byte of one- through ten-byte anchors.
  The existing [LIKE checker](../2026-12-12-expressions-and-aggregates/check_like.py)
  passed 480 comparisons with seed 121219. A separate extension build
  with `USE_AVX2_WITH_RUNTIME_CHECK` undefined in a copy of the server
  headers passed `vexec_scan` and all 266 comparisons. Performance numbers
  above use the normal release build.
* The [differential suite](../../../test/vexec/differential.sh) with
  `VEXEC_SEED=121219` passed its two vexec tests across all sessions.
  **The forced PostgreSQL corpus still returns a failure on both builds.**
  For each of postgres, arrow and randomized layouts, 228 of 243 tests
  matched native results after normalization, seven had recorded differences
  and eight had additional differences. Those eight are `collate.icu.utf8`,
  `explain`, `incremental_sort`, `memoize`, `partition_prune`,
  `select_parallel`, `stats` and `subselect`.
  Comparing the baseline directly with the final build using
  [differential.py](../../../test/vexec/differential.py) and the same
  volatile-output rules gave **243 of 243 matches in each of off, postgres,
  arrow and random**, including the SQLSTATE comparisons. No expected
  differences were added.
