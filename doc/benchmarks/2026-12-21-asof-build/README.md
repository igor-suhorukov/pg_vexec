# ASOF on PostgreSQL 19 — reading and ordering quotes in batches

The [next study](../2026-12-21-asof-probe/README.md) keeps this quote build and measures faster lookups for shuffled timestamps and widely spaced symbol IDs.

The [previous change](../2026-12-21-asof/README.md) sped up searches through the quote array. This study starts at that commit, `f30c0b5`, with `VecAsOfJoin` enabled on **both** builds. For one million shuffled trades and 200,000 quotes on unlogged tables, the new operator reduced median paired execution time by **27.7%** and **27.6%** in two runs on different CPUs. The larger **64.7%** gain on temporary tables depends on local buffer pressure.

The operator remains **off by default**. Use the [same indexed lateral join and settings](../2026-12-14-asof/README.md#using-the-experimental-operator). Check `ASOF Search`, `ASOF Quote Order` and `ASOF Peak Build Bytes` in `EXPLAIN (ANALYZE, VERBOSE, BUFFERS, TIMING OFF)`. The original nested loop remains visible as a fallback. Its estimated costs still appear on the wrapper.

For an existing workload, start with the ordering method and the quote child's buffer counters. With time-ordered input and interleaved symbols, the biggest gain came from grouping quotes while preserving their time order. With `in-place sort`, check the memory budget and symbol count. A single unsorted symbol uses that path even with ample memory. If the plan already reports `already ordered`, the executor skipped sorting entirely.

## What changed in the executor

The [ASOF implementation](../../../modules/vexec/exec/asof.c) reads every quote once per statement. The old forward B-tree scan produced sorted rows, but fetched heap pages repeatedly when symbols were interleaved in time. On the million-trade workload, the quote child alone recorded **162,817 → 1,266 shared buffer hits**, with zero shared reads on either build. With 8 MB of local buffers the same counts appeared as local reads. These are PostgreSQL block accesses, which can be served by the OS cache.

1. `vexec_asof_finish_plan` keeps the original index and eligibility checks. The unique ascending B-tree proves there is at most one value per symbol and time. The same backward lookup remains available if the build fails. A separate serial `VecScan` reads just the symbol, timestamp and payload from the heap under the statement snapshot.
2. `load_quotes` copies batches into the quote array. Compatible flat vectors take a direct path. The generic reader handles encodings such as bit-packed booleans and timestamps that need epoch conversion. A failed memory check discards the array before reading any trade, so the original nested loop can start at the first row.
3. `order_quotes` detects existing order by symbol and time. Otherwise it counts quotes by symbol, computes contiguous ranges and scatters in input order. With time-ordered inserts, this preserves time order within a symbol. The PostgreSQL sort template checks each range and sorts disordered input. No physical order is assumed. Probe order and the earlier cursor and binary searches are unchanged.
4. When the signed key span exceeds the quote count, high bits of the offset from the minimum key select up to 4,096 ordered buckets. Local comparisons use the full signed key and time. These temporary buckets are freed. For compact keys the exact ranges stay available for probing, including empty ranges for absent symbols.
5. `asof_exec` checks flat output columns once per probe batch. Only fixed-width by-value columns without a validity bitmap use cached addresses and widths. Every other case goes through the normal reader.

The second array is optional. At 20,000 quotes and 128 symbols, the measured peak for `symbol buckets` was 961,536 bytes, including 480,000 bytes of temporary space. The retained array and directory used 481,536 bytes. At `work_mem = '469kB'` only the 480,000-byte array fit. The executor sorted in place and searched without a directory. The peak metric covers requested quote and bucket array bytes, excluding allocator overhead, internal reallocation, scan batches and other backend memory. It also appears as `vexec.asof.peak_build_bytes` in telemetry.

## Experiments behind the choices

The numbers below are **whole-query median milliseconds**. Compare variants within a series. PostgreSQL [documents the trade-off between index order and scanning then sorting](https://www.postgresql.org/docs/current/indexes-ordering.html). [DuckDB's sort design](https://duckdb.org/2025/09/24/sorting-again) exploits existing order in time-series data. [Shanbhag, Madden and Yu](https://arxiv.org/pdf/2003.01178#page=11) discuss histogram construction and prefix offsets for partitioning. We tested these ideas on PostgreSQL with one CPU per backend.

### Ordering and batch access

`quotes` rotated six variants over 12 rounds on CPU 5. All columns after the baseline use a heap scan. The first two use PostgreSQL tuple slots. The last three read batches.

| Input | Index `base` | Full sort `sort` | Stable buckets `ordered` | Buckets `vec` | Buckets + flat reads `vecflat` | Flat reads + full sort `vsort` |
|---|---:|---:|---:|---:|---:|---:|
| Time order | 3.694 | 3.707 | 2.801 | 2.687 | 2.522 | 3.368 |
| Shuffled trades | 5.164 | 5.043 | 4.252 | 4.104 | 3.982 | 4.809 |
| 2,000 quotes | 2.346 | 2.340 | 2.348 | 2.370 | 2.318 | 2.369 |
| 100,000 quotes | 14.066 | 12.836 | 8.272 | 7.572 | 7.117 | 11.721 |
| 100,000 quotes, both inputs shuffled | 14.607 | 14.185 | 11.614 | 10.969 | 10.657 | 12.956 |
| 100,000 quotes clustered by symbol and time | 9.907 | 8.067 | 8.134 | 7.518 | 6.942 | 6.849 |

Scanning and globally sorting alone was effectively flat in the time-order case. Stable grouping cut the median paired time by 24.2% compared with that global sort. Generic batch access cost slightly more on the 2,000-quote input. Detecting already ordered quotes let us avoid a second array on clustered inputs.

### Sparse symbols

[Stehle and Jacobsen](https://arxiv.org/abs/1611.01137) use high-order partitioning and local sorting on GPUs. Here we tested one CPU partitioning pass with three limits. `buckets` rotated five variants over 10 rounds on CPU 5. Each workload hashes symbol IDs across a wide signed range.

| Input | Full sort `descfast` | `b256` | `b1024` | `b4096` |
|---|---:|---:|---:|---:|
| 128 symbols, 20,000 quotes | 5.259 | 4.433 | 4.269 | 4.294 |
| 4,096 symbols, 100,000 quotes | 12.524 | 10.544 | 9.186 | 7.365 |
| 128 symbols, 200,000 quotes | 70.261 | 60.373 | 59.100 | 60.087 |

We selected a cap of 4,096 for the gain at high cardinality. It costs up to 48 KiB of bucket space. The 1,024 limit was slightly faster for both 128-symbol cases.

### Output projection

[DuckDB's vector formats](https://duckdb.org/docs/current/internals/vector) describe flat and encoded representations. [PolarDB-IMCI](https://arxiv.org/abs/2305.08468) describes vectorized query execution. The safe direct reads here depend on [vexec's own layouts](../../../modules/vexec/batch/types.c) and [Datum conversions](../../../modules/vexec/batch/rows.c).

`projection` rotated four variants over 16 rounds on CPU 5. Moving layout checks out of the row loop (`desc`), then using PostgreSQL's `fetch_att_noerr` for proven fixed widths (`descfast`), took time order from 2.512 → 2.399 → 2.356 ms, shuffled trades from 3.981 → 3.889 → 3.838 ms and the 2,000-quote case from 2.260 → 2.139 → 2.091 ms. We dropped a separate output loop for fully direct projections (`result`). It gave 2.358, 3.870 and 2.123 ms respectively.

## Results with all changes

The default workload has 100,000 trades, 20,000 quotes, 128 symbols, bigint times, quotes inserted in time order and 16 MB of `work_mem`. Every nineteenth quote has a NULL price. `dense` uses shuffled trades and 100,000 quotes. `large` uses one million shuffled trades, 200,000 quotes and 32 MB of `work_mem`. All tables have the same unique index. The [driver](build.py) also tests physical order independently of probe order.

### Shared buffers

These unlogged tables use PostgreSQL's shared buffers. Each run had 16 pairs per case. The second run reversed the initial build order and used a different logical CPU. Reductions are medians of `100 × (1 − final / base)` within pairs. They can differ from ratios of the two median times.

| Workload | CPU 7, ms | Reduction | CPU 2, ms | Reduction |
|---|---:|---:|---:|---:|
| Time order | 4.587 → 2.840 | 38.6% | 4.328 → 2.501 | 41.9% |
| Shuffled trades | 6.460 → 4.643 | 28.3% | 5.737 → 3.974 | 29.9% |
| Single symbol | 3.312 → 2.611 | 21.4% | 3.071 → 2.453 | 20.1% |
| 2,000 quotes | 2.960 → 2.548 | 11.1% | 2.561 → 2.157 | 16.1% |
| Dense | 23.748 → 8.656 | 61.5% | 14.183 → 6.189 | 56.3% |
| Dense, quotes also shuffled | 28.609 → 16.019 | 52.0% | 16.236 → 9.720 | 40.7% |
| Dense, quotes clustered by symbol and time | 12.825 → 8.235 | 29.5% | 8.893 → 6.121 | 31.1% |
| Large | 106.879 → 87.402 | 27.7% | 101.483 → 71.358 | 27.6% |
| Large, quotes also shuffled | 117.132 → 85.728 | 26.4% | 121.926 → 79.484 | 34.2% |

The candidate won 263/272 pairs in `shared` and 272/272 in `repeat`. For `large`, the middle 50% of reductions covered 20.1–30.3% and 26.3–31.9%, respectively. The Linux scheduler CPU-time measurements for the second run also showed a 27.6% median reduction on `large`. They include the complete EXPLAIN request, including planning and JSON generation.

### Temporary tables

With 8 MB of `temp_buffers`, all 32 cases had lower median execution time in `postgres` (CPU 23, 636/640 pairs faster). The Arrow batch run used CPU 21 (223/224 pairs faster across 14 cases). A dash means that combination was omitted.

| Workload | PostgreSQL batches, ms | Reduction | Arrow batches, ms | Reduction |
|---|---:|---:|---:|---:|
| Time order | 4.103 → 2.680 | 34.9% | 3.904 → 2.685 | 31.6% |
| Shuffled trades | 5.723 → 4.310 | 24.5% | 5.502 → 4.046 | 26.2% |
| Trades by symbol and time | 4.100 → 2.666 | 35.0% | 3.800 → 2.437 | 36.2% |
| Single symbol | 3.237 → 2.635 | 19.6% | 3.002 → 2.417 | 20.8% |
| 4,096 symbols | 4.072 → 2.683 | 34.4% | 3.890 → 2.485 | 36.2% |
| 2,000 quotes | 2.591 → 2.290 | 11.6% | 2.499 → 2.213 | 11.5% |
| Dense | 16.064 → 7.699 | 52.4% | 13.033 → 6.915 | 46.6% |
| Dense, quotes also shuffled | 14.866 → 10.683 | 28.3% | 14.626 → 10.862 | 26.4% |
| Pre-1970 timestamps | 5.913 → 4.447 | 24.6% | 5.997 → 4.861 | 19.0% |
| Widely spaced symbols | 6.049 → 4.690 | 22.5% | 5.631 → 4.350 | 22.8% |
| 469 kB work_mem, time order | 6.038 → 5.582 | 7.6% | 5.883 → 5.476 | 7.0% |
| Dense, 2,344 kB work_mem | 13.611 → 11.986 | 12.7% | — | — |
| Large | 183.817 → 64.950 | 64.7% | — | — |

**Memory control.** On the final build, the same time-ordered workload took 5.582 ms at 469 kB of `work_mem` and 2.680 ms at 16 MB. The larger budget enabled both stable grouping and the per-symbol directory. These were separate cases in the same run.

**Buffer control.** At 96 MB of `temp_buffers`, `large` took 80.043 → 60.782 ms (24.6%) and `dense` took 12.564 → 6.646 ms (47.5%). All 96 pairs favored the new build. The local reads for `large` became hits. Buffer size explains why the 8 MB result overstates what to expect when pages stay resident.

**Formatting control.** Adding `SERIALIZE TEXT` reduced the relative benefit. Time order took 10.575 → 9.114 ms (13.7%), shuffled trades 12.743 → 11.325 ms (11.0%), and dense 20.238 → 13.727 ms (32.1%). With 2,000 quotes the gain was only 2.7%. All 144 pairs favored the new build. Client and network costs remain outside the measurement.

**Variability.** The host was shared. An intermediate build in `integration` regressed on a single symbol, 4.183 → 5.620 ms. That reversal did not recur on either final batch layout or either shared-buffer run. The archive retains the intermediate and early exploratory runs. These synthetic, warm, serial queries do not measure cold storage, concurrent clients or write throughput.

## Verification and reproduction

The timing builds used `f30c0b5` with only [asof.c](../../../modules/vexec/exec/asof.c) varied. PostgreSQL 19.0 at `5c839a2a08b9b87a349be97371fac6c5a2873b10` ran without assertions on an AMD Ryzen 9 9955HX3D under Linux. The extension used GCC 14.2, PGXS, `-O2` and `-Werror`. Timing servers used private Unix sockets, vexec preloaded, fsync and autovacuum off, and no JIT, parallel gather or synchronized scans.

For each case the driver first compares the entire output against the [indexed SQL](../2026-12-14-asof/asof.py) with `vexec.mode=off`. This checks observed order, NULLs and multiplicity on these heaps. SQL without ORDER BY offers no general order guarantee. Each measured plan must use the ASOF path, produce the expected row counts and probe batches, leave the fallback unexecuted and stay within the array budget. We use server Execution Time from EXPLAIN ANALYZE with per-node timing off and store planning time separately. Each backend is pinned to the same CPU for a comparison. Two warmup rounds precede alternating AB/BA pairs or a rotation of the starting variant.

The [SQL regression](../../../modules/vexec/sql/vexec_asof.sql) passed with `vexec.debug_check_plans=on`. It covers all four ordering paths, exact memory fit, a directory without space for a second array, both extremes of the signed key range, stale statistics, nullable booleans, timestamp infinities, plan caching and fallback. For integration, we applied the executor and regression changes to `259e38a`. The [suite](../../../test/vexec/suite.sh) passed all 59 regressions, 12 metamorphic cases and client checks on rerun. The initial run failed `vexec_costs` on equal planner costs for a GEQO join. The unchanged `259e38a` passed the full suite and reproduced that failure in 2 of 12 independent runs of `vexec_costs.sql`. The ASOF regression passed on both candidate runs.

The [archive](measurements.zip) includes every timing round, a representative JSON plan per case and build, the individual experimental patches and test logs. `first` and `second` use the [previous driver](../2026-12-21-asof/compare.py), whose block counts cover the whole plan. Later CSVs report the quote child alone. The final series include `backend_cpu_ms` from `/proc/<pid>/schedstat` and the ordering method. Use the [summary script](summarize.py) to recompute medians, inclusive quartiles of paired reductions and win counts without a server.

```sh
cd doc/benchmarks/2026-12-21-asof-build
python3 summarize.py
python3 summarize.py repeat --metric backend_cpu_ms
python3 summarize.py quotes --before sort --after ordered
python3 summarize.py quotes --before vec --after vecflat
python3 summarize.py projection --before vecflat --after descfast
python3 summarize.py buckets --before b1024 --after b4096
```

We verified the instructions below by rebuilding from the archived patch and running all six comparisons with two timed pairs per case. The rebuilt source matched the timed source byte for byte. All result checks passed and the candidate won all 190 pairs. These additional runs are stored separately under `checks/reproduction/` and excluded from the tables.

To reproduce the final comparisons, run the following in Bash from the repository root as a non-root user. Set `PG19` to a relocatable PostgreSQL 19 installation with PGXS. Use available logical CPUs in the same PID namespace as the backends. Each patch applies independently to `f30c0b5`. To repeat an ablation, build each named variant in its own directory and supply its socket to `build.py`.

```bash
set -euo pipefail
root=$PWD
doc=$root/doc/benchmarks/2026-12-21-asof-build
work=$(mktemp -d /tmp/asof-build.XXXXXX)
export PGUSER=postgres PGDATABASE=postgres
for arm in base final; do
  mkdir "$work/src-$arm"
  git archive f30c0b5 include modules test/vexec | tar -x -C "$work/src-$arm"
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
  python3 "$doc/build.py" "$@" --plans "$name.json" >"$name.csv"
}
run_comparison postgres "$base" "$final" --cpu 23 --pairs 20
run_comparison arrow "$final" "$base" --cpu 21 --layout arrow --pairs 16 \
  --cases time shuffled by_key one_key many_keys sparse dense timestamp skew wide tight tight_time random_dense clustered_dense
shared_cases="time shuffled one_key many_keys sparse dense wide tight skew timestamp random_quotes random_dense clustered clustered_dense tight_dense large random_large"
run_comparison shared "$final" "$base" --cpu 7 --storage unlogged --pairs 16 --cases $shared_cases
run_comparison repeat "$base" "$final" --cpu 2 --storage unlogged --pairs 16 --cases $shared_cases
run_comparison buffered "$final" "$base" --cpu 2 --temp-mb 96 --pairs 16 \
  --cases time shuffled dense reordered random_dense large
run_comparison serialize "$base" "$final" --cpu 23 --serialize --pairs 16 \
  --cases time shuffled by_key one_key many_keys sparse dense timestamp tight_time
python3 "$doc/summarize.py" postgres.csv arrow.csv shared.csv repeat.csv buffered.csv serialize.csv
```
