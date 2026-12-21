# Faster indexed ASOF lookups on PostgreSQL 19

The [next experiment](../2026-12-21-asof-build/README.md) keeps this search algorithm and replaces the forward index scan used to build the quote array.

For 100,000 trades and 20,000 quotes across 128 symbols, median server execution fell from **6.005 to 3.740 ms in time order** and **12.069 to 5.174 ms with shuffled trades**. Both builds ran `VecAsOfJoin`. The [first study](../2026-12-14-asof/README.md) measured the much larger gain from replacing the indexed nested loop. This study measures the additional gain over that implementation at `46c96ec`.

The operator remains **off by default**. Use the [same indexed LEFT JOIN LATERAL and settings](../2026-12-14-asof/README.md#using-the-experimental-operator). Run `EXPLAIN (ANALYZE, VERBOSE, BUFFERS, TIMING OFF)` on the top-level SELECT. The planner still requires the original parameterized, unique backward index lookup and a serial, unfiltered VecScan. Extra output columns can change that scan choice. The wrapper still reports the nested loop's estimated cost.

## Final measurements

Times include the quote scan, search, output slot construction and executor shutdown. Percentages are medians of each pair's elapsed-time reduction, so they can differ slightly from ratios of the displayed medians. The first seven rows reproduce the eligible cases from the original benchmark. The standard input is 100,000 trades, 20,000 quotes, 128 symbols and bigint times.

| Input | PostgreSQL batches, CPU 5, ms | Reduction | Arrow batches, CPU 5, ms |
|---|---:|---:|---:|
| Time order | 6.005 → 3.740 | 37.7% | 5.875 → 3.705 |
| Shuffled | 12.069 → 5.174 | 57.1% | 12.017 → 5.173 |
| Symbol, then time | 5.858 → 3.691 | 37.0% | 5.875 → 3.715 |
| One symbol | 5.185 → 2.892 | 44.2% | 5.183 → 2.888 |
| 4,096 symbols | 5.837 → 3.723 | 36.3% | 5.822 → 3.732 |
| 2,000 quotes | 3.958 → 2.338 | 40.8% | 3.951 → 2.335 |
| 100,000 quotes, shuffled | 20.810 → 12.583 | 39.5% | 20.791 → 12.701 |
| Descending | 5.968 → 3.941 | 33.9% | 5.927 → 3.957 |
| One symbol, shuffled | 10.436 → 4.771 | 54.3% | 10.460 → 4.784 |
| Missing symbols inside the range | 13.620 → 4.896 | 64.1% | 13.599 → 4.842 |
| Widely spaced keys, shuffled | 12.245 → 5.572 | 54.5% | 12.310 → 5.582 |
| Widely spaced keys, time order | 6.030 → 5.615 | 6.8% | 5.972 → 5.569 |
| One quote per symbol, shuffled | 12.197 → 4.014 | 67.1% | 12.183 → 4.028 |
| 469 kB work_mem, shuffled | 12.059 → 5.521 | 54.2% | 12.058 → 5.541 |
| 469 kB work_mem, time order | 5.963 → 5.531 | 7.4% | 5.899 → 5.477 |
| 90% on one symbol, shuffled | 11.197 → 4.921 | 56.1% | 11.178 → 4.887 |
| Timestamp before 1970, shuffled | 12.117 → 5.279 | 56.4% | 12.189 → 5.885 |
| 100,000 quotes stored price first, shuffled | 19.862 → 13.364 | 32.7% | 19.697 → 13.599 |
| 1 million trades, 200,000 quotes, shuffled | 243.330 → 167.757 | 31.2% | 241.353 → 170.730 |

The candidate won all 456 PostgreSQL pairs on CPU 5 and all 304 Arrow pairs in the repeat on CPU 5. The initial 456 Arrow pairs ran on CPU 11 and 442 favored the candidate. That run was noisier, especially for 100,000 quotes stored price first (median reduction 8.9%, inclusive quartiles 1.8% to 18.0%, 19 wins in 24). The CPU 5 repeat reversed the starting build relative to the PostgreSQL run. All three series are included. These are synthetic temporary heaps on a shared host. Cache sizes, index locality, symbol distribution and output width can change the result.

**Cost of returning rows.** Normal EXPLAIN ANALYZE discards the output. Adding `SERIALIZE TEXT` on CPU 5 reduced the measured gains to 18.4% for time order (12.055 → 9.828 ms), 36.9% for shuffled (18.861 → 11.898 ms) and 30.4% for dense (27.157 → 18.906 ms). With tight memory and time order the gain was 3.7%. These 20-pair comparisons include server text conversion and exclude network and client time.

**Quote reads.** In the million-trade case, the candidate reported 168,223 local blocks read with the default 8 MB temp_buffers, including 162,817 under the quote index scan. With 96 MB the local reads dropped to zero. In that separate 16-pair run, the baseline took 145.317 ms and the candidate 72.169 ms, a paired median reduction of 50.0%. Local reads can hit the OS cache. This sensitivity applies to temporary tables. It does not predict the effect of changing shared_buffers for permanent tables.

## Where time went

The original executor scanned the quotes once in index order, then interleaved 16 binary searches for each set of trades. With 20,000 quotes that means 15 rounds of comparisons per trade, even when the last trade for that symbol hit exactly the same quote. Shuffling the trades roughly doubled elapsed time with the same 16,839 local buffer hits and no local reads. The comparison experiment below tests whether changing the inner loop helps. We did not measure hardware branch misses.

The [new executor](../../../modules/vexec/exec/asof.c) keeps the same forward index scan, snapshot and original nested loop. It requests `(key, time, value)` in that order to let core skip projection for a matching physical table. It reads the three attributes together. Each quote still stores the signed time, by-value payload, symbol and NULL flag.

* **Narrow the search.** After the scan, compute the full integer key span in 64 bits. If it fits both the number of quotes and the unused part of `work_mem`, index the sorted array by symbol offset. Each entry stores the start, exclusive end and last upper bound. Gaps have empty ranges. An unsigned offset check handles signed key extremes.
* **Check the previous match.** Reuse it only if its time is at or before the trade and its successor is later or absent. Try advancing one quote under the same rule. Otherwise binary-search this symbol's entire range. This works across batches, reversals, repeated probes and rescans. The order of the trades is never changed. In the example the symbol holds 156 or 157 quotes, so even a full local search takes eight rounds.
* **Keep independent searches available.** If the table of ranges cannot be built, search all quotes in groups of 16. The loop evaluates the key and time comparisons together. The upper bound on the position plus the remaining width never exceeds the array length, so the inner bounds check is redundant. A final key check rejects a predecessor belonging to another symbol.
* **Adapt within a batch.** Starting after 64 probes, if at least half of the probes so far required binary searches of runs with 512 or more quotes, use the interleaved whole-array search for the rest of that batch. Retry the range approach next batch. The thresholds are empirical, and either search returns the same answer.
* **Avoid repeated conversion.** Read contiguous, flat integer keys and native-epoch times directly. Fast output applies only to flat by-value fixed columns without a validity bitmap and with no special type conversion. The regular reader handles other layouts, including Arrow timestamp conversion.

For M quotes and N probes the worst case remains O(M + N log M). With a range table the constant-time cursor checks often suffice. A jump costs O(log m) for a symbol with m quotes until a batch switches strategies. The optional range table uses 12 bytes per possible symbol here. The quote array uses 24 bytes per reserved row. It has first claim on the budget. If it cannot fit at execution, the original indexed nested loop starts before any trade has been consumed.

In EXPLAIN ANALYZE, `ASOF Search` stays `batched upper bound` for both search paths. Use `ASOF Range Bytes` and `ASOF Range Probes` to distinguish them. The latter counts trades handled by the range path, including misses. For time-ordered trades the example used 480,000 quote bytes, 1,536 range bytes and 100,000 range probes. For 100,000 shuffled quotes and 100,000 trades, only 1,600 probes used ranges (64 in each of 25 batches). At 469 kB of work_mem the 20,000-quote array fits with 256 bytes to spare and both range counters are zero.

## Experiments behind the changes

All timings below are full SELECT medians in milliseconds. Each comparison here uses arms in the same rotating run. The [archive](measurements.zip) includes the experimental source diffs, timings and JSON plans. The studies below informed the design. Their effects overlap and should not be added together.

| Experiment and series | Observation | Decision |
|---|---|---|
| Evaluate both comparisons, `variants` base → cmp, 10 rounds | Shuffled 12.139 → 6.701, time order 6.005 → 6.567, sparse 3.941 → 4.564 | Keep this for the interleaved path. Applying it alone penalized predictable probes. |
| Search one range, `variants` base → range | Shuffled 12.139 → 6.005, 4,096 symbols 5.847 → 4.825, one ordered symbol 5.200 → 5.947 | Exploit the equality prefix, then test a cursor for locality. |
| Reuse the upper bound, `variants` range → cur | Time order 5.980 → 4.571, one symbol 5.947 → 3.760, shuffled 6.005 → 6.281 | Verify both neighboring times. Retain a way to handle frequent jumps. |
| Flat input, `variants` cur → flat | Time order 4.571 → 4.155, shuffled 6.281 → 5.869 | Guard by physical layout and epoch. |
| Interleave without inner bounds checks and read flat inputs, `variations` flat → noguard, 12 rounds | Widely spaced shuffled keys 12.114 → 6.093, tight shuffled 12.671 → 6.671. Tight ordered 5.776 → 6.053 | Use the combined fallback and check the ordered cases again with the full change. |
| Flat output, `variations` noguard → project | Time order 4.184 → 3.843, shuffled 5.630 → 5.318 | Use the fixed by-value shortcut. |
| Build projection, `shape` project → attrs → phys, 18 rounds | Dense 15.987 → 14.755 → 13.713, time order 3.990 → 3.898 → 3.729 | Deform once and request key, time, value. Also tested 8, 16 and 32 lanes. The small differences on wide and tight cases gave no consistent reason to change 16. |
| Adaptive search, `adaptive` v1 → a512, 12 rounds, 96 MB temp_buffers | One shuffled symbol 6.614 → 4.773, skew 6.529 → 4.912, large 87.391 → 77.142. Time order 3.600 → 3.574 | Switch for repeated long searches. Counting every binary search (a0) hurt descending probes, 3.911 → 5.441. |

The last experiment required at least 64 probes and held the fraction of long searches at one half. Minimum run lengths of 256 and 512 both kept the short-run wins and switched on the dense case. At 1,024 the dense case stayed at 13.051 ms versus 12.431 at 512. The 512 cutoff is a conservative choice between measured alternatives. It is not a universal crossover point.

### Research and applicability

* [DuckDB's ASOF design](https://duckdb.org/2023/09/15/asof-joins-fuzzy-temporal-lookups) partitions by equality keys before matching ordered times. [HoneyComb §5](https://arxiv.org/html/2502.06715v1) uses offset ranges into sorted subarrays. Here the B-tree already supplies those runs, so we can use offsets without sorting the probes.
* [QuestDB's temporal join guidance](https://questdb.com/docs/concepts/deep-dive/sql-optimizer-hints/) distinguishes access patterns. [Galloping in fast-growth natural merge sorts](https://arxiv.org/abs/2012.03996) analyzes mixing short advances and longer searches. The tested cursor tries one step before binary search. We make no ordering assumption and did not implement exponential search.
* [Khuong and Morin](https://arxiv.org/abs/1509.05053) study conditional moves and array search layouts. [Lemire's interleaving experiment](https://lemire.me/blog/2019/01/16/faster-intersections-between-sorted-arrays-with-shotgun/) motivates keeping independent searches in flight. [Cuttlefish](https://arxiv.org/abs/1802.09180) explores runtime operator selection. Here the choice uses a local count of long searches.
* [DuckDB's vector formats](https://duckdb.org/docs/current/internals/vector) and [MorphStore](https://arxiv.org/abs/2004.09350) motivate operating directly on compatible representations. PostgreSQL's [projection check](https://doxygen.postgresql.org/executor_8h.html) and the local [Datum reader](../../../modules/vexec/batch/rows.c) determine the actual safe shortcuts. The published systems use different workloads. The numbers above come from this extension.

## Verification and reproduction

The [driver](compare.py) reuses [the original SQL](../2026-12-14-asof/asof.py). Each backend gets identically populated temporary tables, with parallel workers, synchronized scans and JIT disabled. Before timing, the driver compares each complete result stream against the indexed query with `vexec.mode=off`. This checks the observed order as well as multiplicity, unmatched rows and NULL prices on these heaps. SQL without ORDER BY has no general ordering guarantee. Every measured plan must report the right counts, an active VecAsOfJoin, an unexecuted fallback and allocations within work_mem. After two warmup rounds the driver alternates AB/BA, or rotates the first build for multiple variants. It records server execution and planning times separately with per-node timing off.

The [SQL regression](../../../modules/vexec/sql/vexec_asof.sql) exercises both search paths in the same batch, signed key extremes, interior gaps, out-of-order probes, exact memory fit, reordered columns, NULLs, timestamp infinities, stale statistics, plan caching and unsupported plans. It passed with `vexec.debug_check_plans=on`. With the changes applied to `46c96ec`, [suite.sh](../../../test/vexec/suite.sh) passed 55 tests. The same changes on the later `b7956da` revision passed 57. Both passed 12 metamorphic cases and client checks. Only the isolated `46c96ec` builds were timed. The original ten-case driver also passed on the baseline and final builds, including its low-memory, small-input and missing-index controls.

The machine was an AMD Ryzen 9 9955HX3D with 96 MiB L3 on the CPU 5 complex and 32 MiB on the CPU 11 complex. PostgreSQL 19.0 at `5c839a2a08b9b87a349be97371fac6c5a2873b10` ran without assertions. GCC 14.2 compiled the extension with PGXS, -O2 and warnings as errors. Servers used private Unix sockets, no TCP, fsync off, autovacuum off and only vexec preloaded for timing. Both backends were pinned to the same logical CPU for each pair.

Recompute the figures without a server. The [summary script](summarize.py) prints per-build medians, inclusive quartiles of paired reductions and win counts. Pass a path ending in .csv to read a fresh measurement.

```sh
cd doc/benchmarks/2026-12-21-asof
python3 summarize.py postgres arrow5 arrow buffered serialize
python3 summarize.py variants --before range --after cur
python3 summarize.py variations --before noguard --after project
python3 summarize.py shape --before attrs --after phys
python3 summarize.py adaptive --before v1 --after a512
```

To rebuild, start from the repository root as a non-root user. Set PG19 to a relocatable PostgreSQL 19 installation with PGXS. Run the following in bash. The two disposable copies keep the baseline and candidate libraries separate. A named experimental patch can replace `final` to repeat a prototype.

```bash
set -eu
root=$PWD
bench=$root/doc/benchmarks/2026-12-21-asof
work=$(mktemp -d /tmp/asof.XXXXXX)
export PGUSER=postgres PGDATABASE=postgres
for arm in base final; do
  mkdir "$work/src-$arm"
  git archive 46c96ec include modules test/vexec | tar -x -C "$work/src-$arm"
  if [ "$arm" != base ]; then
    unzip -p "$bench/measurements.zip" "patches/$arm.patch" |
      patch -d "$work/src-$arm" -p1
  fi
  cp -a "$PG19" "$work/pg-$arm"
  (
    export PG_BINDIR="$work/pg-$arm/bin"
    export PG_CONFIG="$PG_BINDIR/pg_config" PATH="$PG_BINDIR:$PATH"
    export VEXEC_SRC="$work/src-$arm" VEXEC_BUILD="$work/build-$arm" MAKE_JOBS=12
    "$VEXEC_SRC/test/vexec/build.sh"
    . "$VEXEC_SRC/test/vexec/lib.sh"
    server_init "$work/$arm" "shared_preload_libraries='vexec'" "autovacuum=off"
    server_start "$work/$arm"
    psql -X -v ON_ERROR_STOP=1 -h "$work/$arm/sock" -c 'CREATE EXTENSION vexec'
  )
done
export PATH="$work/pg-base/bin:$PATH"
. "$root/test/vexec/lib.sh"
cd "$work"
base="base=$work/base/sock"
final="final=$work/final/sock"
python3 "$bench/compare.py" "$base" "$final" --cpu 5 --pairs 24 --plans postgres.json >postgres.csv
python3 "$bench/compare.py" "$final" "$base" --cpu 11 --layout arrow --pairs 24 --plans arrow.json >arrow.csv
python3 "$bench/compare.py" "$final" "$base" --cpu 5 --layout arrow --pairs 16 --plans arrow5.json >arrow5.csv
python3 "$bench/compare.py" "$final" "$base" --cpu 5 --pairs 16 --temp-mb 96 --plans buffered.json \
  --cases dense reordered large >buffered.csv
python3 "$bench/compare.py" "$base" "$final" --cpu 5 --pairs 20 --serialize --plans serialize.json \
  --cases time shuffled by_key one_key many_keys sparse dense timestamp tight_time >serialize.csv
python3 "$bench/summarize.py" postgres.csv arrow.csv arrow5.csv buffered.csv serialize.csv
server_stop "$work/base"
server_stop "$work/final"
```

Use logical CPUs available to the current user and run the driver in the servers' PID namespace. The archive stores a representative JSON plan for each build and case in each series. Experimental patches apply individually to the same baseline. The early variants lack range instrumentation, so a zero in their CSV range column can mean the field was unavailable. The `original/` and `control/` files use the older driver's separate on/off format. The `checks/` directory contains test logs.
