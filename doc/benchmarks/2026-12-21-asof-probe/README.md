# ASOF on PostgreSQL 19 — indexing the time ranges that cursors miss

Both builds run `VecAsOfJoin`. The baseline is `f51cc09`, including the earlier [per-symbol cursors](../2026-12-21-asof/README.md) and [batched quote build](../2026-12-21-asof-build/README.md). All numbers are local whole-query measurements. The linked papers and implementations informed the experiments.

**One million shuffled trades against 200,000 quotes took 58.252 → 31.575 ms.** The median paired reduction was 46.1% on CPU 5 and 42.2% on CPU 11. Widely spaced symbol IDs also benefited when trades were already ordered. With compact symbols and ordered probes the existing cursors were already effective, and some runs slowed slightly.

## Final results

The main comparisons used unlogged heaps with shared buffers. The standard case has 100,000 trades, 20,000 quotes inserted in time order, 128 symbols, a nullable integer price, bigint time and 16 MB of work_mem. The million-trade cases use 32 MB. Times are median execution milliseconds. Percentages are medians of the individual paired time reductions, so they can differ from ratios of medians. Negative values indicate a slowdown.

| Workload | CPU 5, 20 pairs | Reduction | CPU 11, 16 pairs | Reduction |
|---|---:|---:|---:|---:|
| Trades in time order | 2.439 → 2.339 | 4.0% | 2.281 → 2.330 | −2.0% |
| Trades by symbol and time | 2.324 → 2.327 | −0.1% | 2.255 → 2.280 | −1.5% |
| Shuffled trades | 3.832 → 2.530 | 33.9% | 3.786 → 2.839 | 30.1% |
| 100,000 quotes, shuffled trades | 6.060 → 3.854 | 36.5% | 6.482 → 4.440 | 28.3% |
| Widely spaced IDs, time order | 4.230 → 2.499 | 41.0% | 4.490 → 2.733 | 39.6% |
| Widely spaced IDs, shuffled | 4.303 → 2.829 | 34.2% | 4.051 → 2.737 | 32.2% |
| Irregular quote times | 4.330 → 3.381 | 22.0% | 4.289 → 3.310 | 22.0% |
| Bursts of quotes | 3.883 → 2.808 | 27.7% | 3.771 → 2.756 | 26.5% |
| One long quote gap | 2.537 → 2.537 | 0.1% | 2.385 → 2.442 | −2.4% |
| One extreme at each end per symbol | 3.878 → 2.575 | 33.6% | 3.898 → 2.848 | 23.6% |
| One million trades | 58.252 → 31.575 | 46.1% | 63.216 → 35.939 | 42.2% |
| One million trades, quotes also shuffled | 65.449 → 39.372 | 40.0% | 64.848 → 40.790 | 38.3% |

The middle 50% of the million-trade reductions covered 43.5–47.0% on CPU 5 and 31.0–51.9% on CPU 11. CPU 5 has 96 MiB of shared L3 on its complex and CPU 11 has 32 MiB. The host was shared. These runs do not isolate the effect of cache size. Scheduler CPU time fell 45.7% for the same query on CPU 5.

| Series | Cases | Faster pairs | What changed |
|---|---:|---:|---|
| `shared` | 55 | 1,022/1,100 | CPU 5, all cases, including two equivalent 20,000-symbol controls |
| `repeat` | 33 | 434/528 | CPU 11, reversed starting build |
| `postgres` | 33 | 457/528 | CPU 5, temporary tables, 8 MB of local buffers |
| `arrow` | 17 | 252/272 | CPU 5, shared buffers, Arrow batch layout |
| `serialize` | 17 | 191/272 | CPU 5, shared buffers, server text conversion |
| `follow` | 14 | 244/336 | CPU 21, the sibling of CPU 5, including earlier slow cases |

With temporary tables the large case took 58.779 → 32.728 ms (44.2%). With Arrow batches, pre-1970 timestamps took 4.760 → 3.450 ms (27.7%). Including text conversion reduced the shuffled-trade gain to 11.1% (10.535 → 9.336 ms) and the irregular gain to 7.2%. Time-ordered trades with text conversion slowed by 1.9%.

**Limits.** On CPU 5 the 4,096-symbol ordered case slowed by 1.6%. The long-gap case slowed by 3.0% on temporary tables and by 2.4% on the CPU 21 repeat. The first probes can trigger a time directory even though later probes frequently reuse the cursor. On CPU 21 the reverse quote order and single-symbol shuffled quote cases were within 0.1% of baseline. For workloads dominated by compact IDs in time order, benchmark with the actual output format before enabling this operator.

## Reading a plan

Use the [same indexed LEFT JOIN LATERAL](../2026-12-14-asof/README.md#using-the-experimental-operator). This stays **off by default**. The planner still requires a unique ascending B-tree, a serial unfiltered probe and the original parameterized backward lookup. The operator retains the nested loop's estimated costs. Run `EXPLAIN (ANALYZE, VERBOSE, BUFFERS, TIMING OFF)` on the top-level SELECT.

* `ASOF Hashed Symbols` shows whether sparse integer IDs got a hash table. `ASOF Range Bytes` includes its keys and cursors. Compact IDs still use direct offsets.
* `ASOF Time Probes` counts probes sent to the time directory, including attempts on missing keys and short runs. It is a subset of `ASOF Range Probes`. A count of zero is expected when cursors already work well, runs are short or the budget is tight.
* `ASOF Time Bytes` counts reserved time descriptors and offsets. `ASOF Peak Build Bytes` includes all ASOF arrays, including any time directory allocated during probing. It excludes allocator overhead, scan batches and other backend memory. Scratch storage freed during quote ordering can be reused within the budget.

At 20,000 quotes and 128 compact symbols, `shuffled` allocated 164,608 bytes for time lookup after freeing the scatter array. The peak stayed at 961,536 bytes. The new path handled 99,936 of 100,000 probes. In time order the same input needed zero time-directory bytes. At 512 kB the range directory fit but the time directory did not. At 469 kB only the quote array fit. With 20,000 widely spaced singleton keys, the hash table alone used 2,097,152 bytes and the peak rose to 2,577,152 bytes. Recheck memory on high-cardinality workloads.

## What the executor does

[The executor](../../../modules/vexec/exec/asof.c) keeps the sorted array of `(symbol, time, payload)`. It preserves the original probe order, row multiplicity, null payloads, and latest quote with time ≤ trade time. No SQL ordering guarantee is implied.

1. For compact IDs the build already has exact symbol ranges. If that directory is absent, `hash_ranges` counts distinct symbols in the sorted array. It allocates a power-of-two table with at least four slots per symbol when it fits. Each entry holds the actual key and its contiguous range. A probe compares full keys. After 32 occupied slots on insertion the operator discards the table and uses the global search. No key value is reserved as a sentinel.
2. Each batch starts with cursor lookups until a time directory exists. If at least 16 of the first 64 trades need binary search within a symbol, `build_times` tries once to allocate time offsets. The trigger can fire in a later batch as probe order changes. A successful directory lasts for the query. The short-run guard requires at least eight quotes per direct slot or two per hash slot on average.
3. Each indexed run leaves its first and last quotes outside the scale. This keeps timestamp infinities and isolated extremes from stretching all bins. For the remaining times, unsigned differences from the second timestamp cover the full signed domain without overflow. A right shift bounds the table to at most twice the run length in bins. The offsets delimit the exact slice of quotes with each time prefix. Empty bins share offsets.
4. `time_match` checks the two tails directly. In the interior a bin containing zero or one quote needs one predecessor comparison. Larger bins use a local binary upper bound. Short runs of one to three quotes use a normal upper bound. The candidate never infers an answer from the spacing of timestamps.
5. If the optional structures do not fit, the existing cursor, per-symbol binary search and interleaved global search remain available. If even the required quote array does not fit, the original indexed nested loop can still start before any trade is consumed.

## Experiments and rejected alternatives

These are separate runs. Compare columns within each experiment. The [archive](measurements.zip) contains the variants, including unsuccessful ones.

### Search strategy

[Interpolation search with slope reuse](https://pages.cs.wisc.edu/~jignesh/publ/Revenge_of_the_Interpolation_Search.pdf) and the [SOSD benchmark](https://arxiv.org/pdf/1911.13014#page=2) suggest testing both predictable and skewed keys. [Lemire's interleaving experiment](https://lemire.me/blog/2019/09/14/speeding-up-independent-binary-searches-by-interleaving-them/) and [Cimple `7.1](https://arxiv.org/pdf/1807.01624) motivated running independent per-symbol searches together. In `first`, five variants rotated over ten rounds on CPU 5. Values below are median milliseconds.

| Case | Baseline | Cursor then interpolation `guess` | Interpolation first `only` | Binary `binary` | Interleaved `lanes` |
|---|---:|---:|---:|---:|---:|
| Time order | 2.368 | 2.369 | 2.554 | 3.638 | 3.229 |
| Shuffled | 3.836 | 2.752 | 2.623 | 3.606 | 3.290 |
| Bursts | 3.918 | 4.575 | 4.215 | 3.681 | 3.340 |
| Irregular | 4.362 | 5.178 | 4.759 | 4.136 | 3.825 |
| Long gap | 2.498 | 2.524 | 4.208 | 3.412 | 3.197 |

Interpolation verified the candidate and fell back to exact search on a miss. It still lost on irregular inputs. Interleaving across unequal symbol ranges slowed ordered probes. We retained the earlier interleaved search for its existing fallback role.

### Time buckets and outliers

[SOSD's radix binary search](https://arxiv.org/pdf/1911.13014#page=2), [RadixSpline](https://arxiv.org/pdf/2004.14541#page=2) and [its implementation](https://github.com/learnedsystems/RadixSpline) use prefixes to narrow a search. Here offsets point directly into quote runs. In `bins`, ten rounds on CPU 5 compared up to one, two or four bins per quote. `hint` added a direct check for empty and singleton bins at the two-bin cap.

| Case | Baseline | `bin1` | `bin2` | `bin4` | `hint` |
|---|---:|---:|---:|---:|---:|
| Shuffled | 3.883 | 2.974 | 2.824 | 3.016 | 2.752 |
| Irregular | 4.384 | 3.651 | 3.700 | 3.590 | 3.447 |
| Bursts | 3.830 | 3.124 | 2.946 | 2.837 | 2.943 |
| One million trades | 58.112 | 36.615 | 34.053 | 35.167 | 32.398 |

The two-bin cap kept space down. The direct check helped most on the million-trade workload and did little on bursts. In `cutoff`, two extreme timestamps per symbol made `both4` take 4.059 ms versus 3.939 ms for the baseline. Excluding those endpoints from the scale (`trim`) took 2.592 ms. The endpoints still participate in the result.

### Sparse symbols

[DuckDB's discussion of linear probing](https://duckdb.org/2022/03/07/aggregate-hashtable) and [Shanbhag, Madden and Yu's CPU hash join study](https://arxiv.org/pdf/2003.01178#page=10) informed the collision and occupancy tests. `sparse` compared slot counts on CPU 5 over 12 rounds. Times for sparse IDs in time order fell from 4.247 ms to 2.542, 2.496 and 2.527 ms at two, four and eight slots per distinct key before power-of-two rounding. For shuffled trades the four-slot table alone gave 4.235 → 4.173 ms. Adding time offsets (`both4`) gave 2.865 ms.

`card` removed the prototype's minimum of four quotes per symbol. With 20,000 widely spaced symbols and one quote each, `base` took 5.097 ms, `both4` 5.072 ms, `all2` 4.289 ms and `all4` 4.187 ms. We kept the four-slot target with a hard memory check.

### When to switch

[QuestDB's ASOF guidance](https://questdb.com/docs/concepts/deep-dive/sql-optimizer-hints/) describes the importance of match locality. [Cuttlefish](https://arxiv.org/abs/1802.09180) studies runtime selection. We tested a local cursor miss counter. Always building the directory in `adaptive` took 2.661 ms for trades grouped by symbol versus 2.346 ms for the baseline. Waiting for evidence of misses (`auto`) brought that to 2.415 ms.

`cutoff` tested 16, 32 and 48 misses in 64 probes, plus 128 in 256. When every tenth trade moved, the medians were 2.547, 2.928, 2.817 and 2.840 ms respectively, against 2.787 ms for the baseline. `policy` repeated the comparison after integrating endpoint handling. The chosen 16/64 took 2.526 ms, 32/64 took 2.840 ms and 64/256 took 2.609 ms. The threshold is a workload-dependent heuristic. A long gap can cause initial misses even when most later trades reuse the same quote.

### Keeping the per-row path small

[PostgreSQL's `pg_noinline`](https://doxygen.postgresql.org/c_8h_source.html) offers a way to keep setup code out of frequently executed functions. [Research on query loop fusion](https://arxiv.org/abs/1610.09166) motivated measuring code organization as well as algorithm choice. The extension used ordinary C compilation with JIT disabled.

`loops` compared separate paths for hashed IDs, larger groups of direct probes and keeping setup routines out of the row loop. Combining split loops and large groups cost 2.542 ms versus 2.372 ms in time order. The variant with separate functions took 2.365 ms. The archive's `screen/` series cover this first integrated build, labeled `indexed`. Some ordered workloads slowed on repeat, so we tested five more variations against it. `layout` on CPU 11 was noisy. In `layout2` on CPU 5, marking `load_quotes` itself `pg_noinline` took 2.425 → 2.382 ms in time order and 2.571 → 2.548 ms shuffled. The change won 217/304 pairs across 19 cases. The dense case went from 4.305 to 4.332 ms. Separate width-specific output code gave no consistent reason to duplicate the existing reader.

## Method and reproduction

All timing builds use `f51cc09d80bdc9b7b67ca79d0eb3ed18a314172d` and vary only `modules/vexec/exec/asof.c`. Linux host with shared load, AMD Ryzen 9 9955HX3D, GCC 14.2, PGXS with `-O2` and `-Werror`. PostgreSQL 19.0 at `5c839a2a08b9b87a349be97371fac6c5a2873b10` ran without assertions. Each server had its own data directory and private Unix socket. Timing servers preloaded vexec with fsync and autovacuum off. The driver pinned backends in each comparison to the same logical CPU, disabled JIT, synchronized scans and parallel gather, and alternated AB/BA after two warmups. Multi-variant runs rotated the starting build.

[probe.py](probe.py) extends [the previous driver](../2026-12-21-asof-build/build.py). Each case first checks each complete result stream against the [indexed SQL](../2026-12-14-asof/asof.py) with `vexec.mode=off`. Every timing requires an active VecAsOfJoin, the expected quote and trade counts, an unused fallback and a peak within `work_mem`. We measured server Execution Time using `EXPLAIN (ANALYZE, VERBOSE, BUFFERS, TIMING OFF, FORMAT JSON)`. CSVs also record planning time and Linux scheduler CPU time for the complete EXPLAIN request. All tests used warm synthetic data. They do not measure network latency, concurrency, writes or cold disks.

The [SQL regression](../../../modules/vexec/sql/vexec_asof.sql) passed with `vexec.debug_check_plans=on`. It exercises the memory boundary, switching within a batch, a zero key, missing symbols, one to four quotes per symbol, a time difference exceeding INT64_MAX, and 33 colliding keys that force a complete hash-table fallback. The indexed SQL is the oracle. For integration we applied only the executor and SQL regression changes to `7b84b72`. The [suite](../../../test/vexec/suite.sh) passed all 60 regressions, 12 metamorphic cases and the client checks on both combined builds. The archive includes the logs under `checks/`.

The archive contains one JSON plan per build and case, per-round CSVs, and independent patches for all 34 alternatives. The two combined builds have consistent names throughout the archive. `indexed` precedes the final change to `load_quotes` and `final` is the implementation in this tree. The first combined comparisons are under `screen/`. Early prototypes lack some of the memory and search counters. Use the [summary script](summarize.py) without a database to inspect wins and inclusive quartiles.

```sh
cd doc/benchmarks/2026-12-21-asof-probe
python3 summarize.py
python3 summarize.py shared --metric backend_cpu_ms
python3 summarize.py first --after guess
python3 summarize.py bins --after hint
python3 summarize.py sparse --before hash4 --after both4
python3 summarize.py cutoff --before both4 --after trim
python3 summarize.py layout2 --before indexed
```

To rebuild, run the following in Bash from the repository root as a non-root user. Set `PG19` to a relocatable PostgreSQL 19 installation with PGXS. Choose logical CPUs available in the current PID namespace. To repeat a prototype, substitute its build label for `final` in the build loop and pass the matching labeled socket to the driver.

```bash
set -euo pipefail
doc=$PWD/doc/benchmarks/2026-12-21-asof-probe
work=$(mktemp -d /tmp/asof-probe.XXXXXX)
export PGUSER=postgres PGDATABASE=postgres
for arm in base final; do
  mkdir "$work/src-$arm"
  git archive f51cc09 include modules test/vexec | tar -x -C "$work/src-$arm"
  if [ "$arm" != base ]; then
    unzip -p "$doc/measurements.zip" "patches/$arm.patch" |
      patch -d "$work/src-$arm" -p1
  fi
  cp -a "$PG19" "$work/pg-$arm"
  (
    export PG_BINDIR="$work/pg-$arm/bin"
    export PG_CONFIG="$PG_BINDIR/pg_config" PATH="$PG_BINDIR:$PATH"
    export VEXEC_SRC="$work/src-$arm" VEXEC_BUILD="$work/build-$arm" MAKE_JOBS=12
    . "$VEXEC_SRC/test/vexec/lib.sh"
    "$VEXEC_SRC/test/vexec/build.sh"
    server_init "$work/$arm" "shared_preload_libraries='vexec'" "autovacuum=off"
    server_start "$work/$arm"
    psql -X -v ON_ERROR_STOP=1 -h "$work/$arm/sock" -c 'CREATE EXTENSION vexec'
  )
done
cd "$work"
export PG_BINDIR="$work/pg-base/bin" PATH="$work/pg-base/bin:$PATH"
. "$work/src-base/test/vexec/lib.sh"
trap 'server_stop "$work/base"; server_stop "$work/final"' EXIT
base="base=$work/base/sock"
final="final=$work/final/sock"
run_comparison() {
  local name=$1
  shift
  python3 "$doc/probe.py" "$@" --plans "$name.json" >"$name.csv"
}
cases="time by_key one_key shuffled sparse dense gaps skew one_random many_keys wide wide_time wide_many wide_unique wide_bursts wide_gaps timestamp little tight tight_dense jitter irregular bursts gap curve outliers random_keys jump10 early late large random_large wide_large"
small="time by_key one_key shuffled sparse dense skew one_random many_keys wide wide_time timestamp tight irregular bursts curve outliers"
run_comparison shared "$base" "$final" --storage unlogged --cpu 5 --pairs 20
run_comparison repeat "$final" "$base" --storage unlogged --cpu 11 --pairs 16 --cases $cases
run_comparison postgres "$final" "$base" --cpu 5 --pairs 16 --cases $cases
run_comparison arrow "$base" "$final" --storage unlogged --cpu 5 --layout arrow --pairs 16 --cases $small
run_comparison serialize "$final" "$base" --storage unlogged --cpu 5 --serialize --pairs 16 --cases $small
run_comparison follow "$final" "$base" --storage unlogged --cpu 21 --pairs 24 \
  --cases one_random_build reverse gap small_runs time one_key by_key many_keys tight_dense shuffled irregular wide wide_time large
python3 "$doc/summarize.py" shared.csv repeat.csv postgres.csv arrow.csv serialize.csv follow.csv
```
