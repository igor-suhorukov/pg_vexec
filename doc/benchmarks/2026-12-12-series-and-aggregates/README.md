# pg_vexec series and aggregate benchmarks on PostgreSQL 19

The baseline is `fd17658` and the combined build is `9682310`. Both ran on
unmodified PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`.
The implementation references below use source revision `2ec022836d`.
All timings measure pg_vexec.

## What changed

| Commit | Implementation reference | Change in pg_vexec |
| --- | --- | --- |
| `e7e1363` | `geohash_dispatch.cpp`, `simd_iota` | Fill the integer series column directly. Count steps in unsigned arithmetic to cover either direction and the entire bigint range. |
| `8a12473` | `geohash_dispatch.h` and `jit/avx2.h` | Intersect packed aggregate FILTER predicates with the selected and valid rows, 64 at a time. |
| `980fd6f` | `BoolAndGroupByFunction` and `BoolOrGroupByFunction` | Stop updating a plain boolean aggregate once the result is fixed. SQL arguments still run, including any errors. |
| `34964de` | `vec_agg.cpp`, `MIN_DOUBLE` and `MAX_DOUBLE` | Run typed float loops in row order with PostgreSQL comparisons for NaNs, infinities and signed zero. |
| `9682310` | `MinVarcharGroupByFunction` and `MaxVarcharGroupByFunction` | Compare borrowed text in each batch and merge its extremum once. This applies to plain aggregates with C byte ordering. |

Each change was measured against its parent. See the `step` rows in
[measurements.csv](measurements.csv) for those results.

## Combined results

The table gives the percentage reduction in median execution time in
`auto` mode. For 150,000 rows it shows the median of three CPU-specific
reductions. Each comparison used 51 measured runs per build on the same
logical CPU, with three warmups. For one million rows each comparison
used 41 measured runs per build.

| Query | 150,000 rows | 1 million rows, CPU 4 | 1 million rows, CPU 5 |
| --- | ---: | ---: | ---: |
| `series_affine` | 74.1% | 74.9% | 75.0% |
| `series_min` | 70.9% | 71.6% | 71.5% |
| `series_i8` | 82.8% | 84.0% | 83.9% |
| `series_down` | 82.8% | 84.0% | 84.0% |
| `filter_agg` | 30.5% | 17.4% | 14.4% |
| `bool_agg` | 34.6% | 16.5% | 21.3% |
| `minmax_f4` | 12.3% | 4.1% | 7.3% |
| `minmax_f8` | 10.4% | 6.8% | 2.9% |
| `wide` | 18.5% | 10.4% | 11.2% |

All nine affected queries improved in each paired comparison in both
`auto` and `force` modes. The 150,000-row sweep also included 17 controls.
No control showed a consistent slowdown across the reruns.

Separate million-row runs initially showed slower boolean and wide-text
aggregates. Alternating builds on two CPUs reversed those results. The
unrelated `float8` arithmetic control also varied, from 1.2–1.8% slower
in the two million-row auto runs to 2.8% faster in a 101-pair recheck.
On a narrower table it moved by less than 1% in either mode. Treat small
changes as inconclusive. These synthetic tests cover serial
execution on this host. Production data, collations and concurrency may
give different results.

## How to repeat the queries

The host was an AMD Ryzen 9 9955HX3D with GCC 14.2 and PostgreSQL's
default optimization flags. Both servers used the C locale, UTF-8,
256 MB each of shared and temporary buffers, 4,096-row batches and the
PostgreSQL batch format. They ran inside one network-isolated container.
The combined comparison used a release build with ICU, libxml, LZ4 and
Zstandard. The first four individual comparisons used a smaller build
of the same PostgreSQL commit without those optional libraries.

Use the same [microbench.py](../../../test/vexec/microbench.py) from
`9682310` against both preloaded servers, with the appropriate libpq
connection settings for each. The following command runs the standard
queries and retains individual plans and timings.

```sh
python3 test/vexec/microbench.py --sizes 150000 --modes auto force \
  --workers 0 --warmup 3 --reps 51 --output /tmp/vexec-run.json
```

For the paired experiments, keep one psql session open per build, create
and analyze the script's temporary table in each, and pin the two servers
to the same logical CPU. Run each query in a single mode on both sessions
in turn, reversing the order on every repetition. The recorded time is
the `Execution Time` from `EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)`.
Planning, setup and client round trips are excluded. JIT and parallel
query workers were disabled. Two further controls used
`SELECT b,min(g),max(g) FROM vexec_bench_input GROUP BY b` (`short_group`)
and the same query with `payload` in place of `g` (`wide_group`).

The CSV includes the plan node names and the 10th and 90th percentiles
by nearest rank. Positive reductions mean faster execution. The `sequential`
rows use separate runs of the command above with 15 repetitions at 4,096
and one million rows. The `probe` rows repeat very short queries 2,001
times because the timings have microsecond resolution. The `recheck`
rows cover the arithmetic and smallint controls, including a temporary
table containing just the original `f8` and `b` columns (`compact_float8`
and `compact_i2`).

## Correctness

* All 50 pg_vexec regressions and 12 metamorphic cases passed on the
  configured branch build and on the 19.0 assertion build.
* PostgreSQL's 243 tests passed with the extension installed, preloaded
  in off mode and preloaded in explain mode.
* In forced PostgreSQL, Arrow and randomized layouts (seed 121219), the
  differential runner matched all 243 normalized outputs and SQLSTATEs
  between the original and final extensions in each layout. Against
  native execution, both versions had seven recorded differences and
  eight further differences in `collate.icu.utf8`, `explain`,
  `incremental_sort`, `memoize`, `partition_prune`, `select_parallel`,
  `stats` and `subselect`.
* A separate 480-case comparison against Python integer ranges checked
  order, steps and endpoints in both formats with 1,024, 2,048 and
  4,096-row batches, including limited queries across the full bigint range.
