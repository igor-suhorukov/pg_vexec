# High CPU across all hosts on one PostgreSQL server

The largest gain came from writing integers directly into PostgreSQL's text result buffer. This query returns 11 integer fields and a timestamp for **1.56–1.67 million rows per request**. Reformatting all those integers in the leader cost more than the preceding predicate optimization saved. The result columns, protocol, schema, indexes and generated SQL stayed unchanged.

## Final measurements

The combined changes cut warm median server time **42% with seven local workers** and **23% with no workers**. The exact TSBS high-CPU query was faster in all 12 warm pairs and all six first executions under both settings.

| Local execution and timer | Before | After | Speedup |
| --- | ---: | ---: | ---: |
| Seven workers, warm server | 455.20 ms | 263.84 ms | 1.73× |
| Seven workers, first server execution | 470.50 ms | 314.16 ms | 1.50× |
| Seven workers, warm including psql rendering | 1,011.17 ms | 836.00 ms | 1.21× |
| Serial, warm server | 1,188.70 ms | 912.20 ms | 1.30× |
| Serial, first server execution | 1,207.43 ms | 919.70 ms | 1.31× |
| Serial, warm including psql rendering | 1,742.12 ms | 1,469.37 ms | 1.19× |

The server timer covers processing and sending rows. For a client that renders all fields as text, the more relevant gain on this host was **175 ms per warm seven-worker query**. All 228 complete result sets across tuning experiments and final measurements matched PostgreSQL's row counts and hashes.

The starting build is `ae1cdd9`. It already contains the exact numeric filter optimization from the [previous TSBS experiment](../2026-12-18-tsbs-local/README.md). The combined build is `3ddfc3d`. Both ran in `vexec.mode=auto`. The numbers in the two studies come from separately loaded heaps. Use the contemporaneous baseline to attribute changes.

## What to enable

For a single-server monitoring application that needs all the readings, keep the BRIN time index and use an ordinary, unbounded, text-format SELECT with `vexec.mode=auto`. No client change is needed for this usage. Check for a top-level Gather or PostgreSQL Bitmap Heap Scan. To confirm actual use during a test, set `client_min_messages=debug1` and look for `vexec: direct integer result output`. This optimization runs at result delivery. An EXPLAIN destination, including EXPLAIN ANALYZE, does not exercise it.

The receiver requires at least two output columns, all int4 except for at most one timestamptz, and an estimated result of at least `vexec.min_rows` (10,000 by default). It handles an unnamed portal on its first unrestricted forward run, when server and client encodings match. Both simple and extended text requests are covered. The direct route also requires `vexec.enable_scan`, ordinary built-in type output, and an unmodified PostgreSQL destination. Native delivery remains in place for binary results, named cursors, distributed plans, a previous ExecutorRun hook, modified output functions, and other unsupported cases. It does not change the scan or parallel worker count.

### Experiments behind the commits

The local `algorithm_catalog` entries `arrow_egress`, `integer_like_kernel`, and `batch_constant_dictionary_encoding` in `engines/pg_vexec.yaml` suggested testing direct output, retaining exact integer conversion semantics, and avoiding repeated evaluation of identical values. The implementation uses PostgreSQL's text protocol. The figures below are local experiments.

| Change | Warm baseline → candidate | Faster pairs | Decision |
| --- | ---: | ---: | --- |
| Write decimal fields directly into DataRow, seven workers | 449.38 → 266.38 ms | 12/12 | `a32bfc3` |
| Reuse the last formatted timestamp on top of direct integers | 265.00 → 248.42 ms | 12/12 | `aded4f5` |
| Special-case integer values 0–99 on top of both changes | 250.41 → 248.04 ms | 8/12 | Rejected |
| Enable the same receiver for serial bitmap heap scans, two windows | 1,154.80 → 876.61 ms | 4/4 | `3ddfc3d` |

1. PostgreSQL's `pg_ltoa` writes each signed integer straight into the reusable message buffer. The integer path avoids a separate allocation, string length scan, and encoding conversion per value. The executor retains its own instrumentation and cancellation checks. PostgreSQL sends row descriptions and frames the messages.
2. Nearby CPU readings often share a timestamp. The receiver reuses one server-encoded string within the current execution, checking the instant, session time zone, date style, and date order. On a miss, PostgreSQL's output function formats the value. The reported time benefit is workload dependent.
3. The extra decimal shortcut improved the warm median by less than 1% and raised first-execution time from 298.39 to 301.98 ms. The shipped code keeps the standard integer conversion. A separate comparison of the two accepted parallel changes gave 446.48 → 257.56 ms.
4. With parallelism turned off, PostgreSQL picked a serial BRIN-backed Bitmap Heap Scan. A two-window screen supported enabling the same output route for this node. The final six-window comparison tests that decision independently.

## Method and checks

The fixture is TSBS `cpu-only`, seed 123, 4,000 hosts at ten-second intervals over January 1–7, 2025 UTC. The 241,920,000 readings were loaded from the previous study's seven Parquet files. The query uses a twelve-hour window and the exact `usage_user > 90.0` predicate. The heap has a BRIN on time with 64 pages per range and a B-tree on (tags_id, time DESC). The input comes from TSBS revision `e0bac4d8fe421b61b75cdf1a3d0d93901b3942b5`. This is a local benchmark.

PostgreSQL 19 was built with ICU on `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. The shared host was an AMD Ryzen 9 9955HX3D. The server used cores 0–7, 4 GiB shared buffers, 128 MiB work memory, JIT off, and either seven workers per Gather or none. The container had a 42 GiB memory limit. The main comparisons used the same data directory with clean server restarts between arms, alternating which build went first. The first executions retain the OS page cache. Two more executions per window supply the warm medians. Some runs overlapped independent checks on cores 8–15.

The driver captures server duration from auto_explain, with buffer counters on and node timing off. It also records psql's own timer. In the final runs a separate elapsed timer covers the complete psql command including writing unaligned output to a local memory-backed file. That timer includes neither sorting nor hashing. The query has no ORDER BY, so the driver sorts complete rows in the C locale, retaining duplicates, and verifies the SHA-256 and row count against the original PostgreSQL results. Network latency to an external application was outside the experiment.

## Regression checks

All 55 pg_vexec regression tests, 12 metamorphic cases and 16 pg_vexec_postgis tests passed. The new [client test](../../../test/vexec/remote.py) also compared actual text output against off mode and checked receiver selection. It covers signed integer limits, nulls, a wide row, repeated and changing timestamps, daylight-saving transitions, non-UTC zones, date styles, a lossy BRIN recheck, and fallback paths. The separate libpq control checked binary output, field metadata, a binary cursor, an encoding change, the disabled and explain modes, and reuse after a query error.

### REL_19_STABLE and PostGIS 3.7.0

For each mode, both arms ran one warm-up and three timed repetitions in alternating order. PostgreSQL and PostGIS ran concurrently on separate groups of physical cores. Every one of the 243 PostgreSQL files matched its baseline byte for byte in every pair. All 137 PostGIS script outputs were identical between builds and the two uninstall checks were also run. Only the names of vector scans differed between PostGIS enabled modes and off. The final column below lists pre-existing differences from upstream expected files, common to both builds.

| Suite and mode | Before, median seconds | After, median seconds | Change | Upstream differences |
| --- | ---: | ---: | ---: | ---: |
| PostgreSQL off | 4.946 | 4.901 | −0.90% | 0 |
| PostgreSQL auto | 4.884 | 4.920 | +0.73% | 31 |
| PostgreSQL force | 5.122 | 5.181 | +1.16% | 86 |
| PostGIS off | 9.157 | 9.992 | +9.12% | 0 |
| PostGIS auto | 7.940 | 7.659 | −3.54% | 3 |
| PostGIS force | 7.449 | 7.452 | +0.04% | 9 |

The largest wall-time difference was in the off control, where the new receiver is disabled. A separate PostGIS off test with the other suites stopped, one warm-up and four measured pairs gave 8.385 → 8.505 s elapsed (+1.43%) and 7.158 → 7.190 s of database active time (+0.45%). All 139 checks passed in each repetition.

These are elapsed suite times on a shared host with appreciable variation. For example, the three PostgreSQL off baseline times were 8.638, 4.946 and 4.932 s. The sample cannot exclude small timing regressions.

### ClickBench 10M

The two installations used the same analyzed ten-million-row heap, 16 workers per Gather and Arrow batches. All 43 queries matched in both modes with deterministic tie-breaking. The timed SQL stayed unmodified. Some LIMIT queries choose different rows among ties or without ordering. Their original output hashes and the separate deterministic checks are both retained.

Each direction had two warm-ups and six measured pairs. The installations exchanged binaries halfway through. All plan signatures matched. Times are sums of the 43 per-query median execution times. The 2.5th–97.5th percentile ranges resample paired rounds within each direction 2,000 times.

| Mode | Before | After | Change | Within-run range |
| --- | ---: | ---: | ---: | ---: |
| auto | 2,414.26 ms | 2,423.38 ms | +0.38% | −1.00% to +1.12% |
| force | 2,549.47 ms | 2,533.20 ms | −0.64% | −3.07% to +2.40% |

The geometric mean of query times rose 0.91% in auto and 1.57% in force. In 24 extra pairs per query with server assignments reversed halfway through, the two largest absolute increases from the first run disappeared. Q22 auto changed from 72.66 to 72.42 ms and Q28 force from 67.65 to 67.39 ms. Q15 and Q40 in auto were 5.94% and 6.23% slower in this follow-up. A final isolated 64-pair auto repeat measured 41.37 → 41.90 ms for Q15 (+1.28%) and 62.80 → 61.68 ms for Q40 (−1.79%). The candidate was faster in 34 of 64 pairs on each query.

ClickBench measures EXPLAIN ANALYZE execution. It does not invoke the new remote output path. The aggregate measurements do not establish a repeatable suite-wide slowdown, and individual regressions cannot be excluded.

### Reading the archive

The filenames `ints`, `time`, `small` and `serial` identify the four individual experiments. `full` compares the first two changes with the prior build. `wall7` and `wall0` contain the final comparisons. The archive's `base-final` directory contains the intermediate PostgreSQL and PostGIS checks and the full ClickBench run on the final three-change binary. `base-local` contains the final PostgreSQL and PostGIS checks. `ref-test` and `start-end` hold the targeted ClickBench repeats. `base-quiet` is the isolated PostGIS control. The verifier checks the per-suite manifests and recomputes medians from the raw samples.

## Reproduction

[Measurements, plans and drivers](measurements.tar.gz) include the full timing records, reference digests, original queries, rejected shortcut patch, and client checks. Run the verifier from this directory using Python 3.11 or later.

```sh
mkdir -p replay
tar -xzf measurements.tar.gz -C replay
python3 verify.py replay
python3 replay/scripts/variation.py replay/study/guard/base-final
```

For a new run, use the [same disposable Linux test environment and data](../2026-12-18-tsbs-local/README.md#reproduce). Mount the extracted archive at `/work`, the fixture at `/bench`, the project at `/src`, and the ClickBench input at `/click-input`. Generate or supply the seven Parquet files and `tags.csv` in the fixture. Provide source archives in `/work` for the two pg_vexec builds (`before.tar` from `ae1cdd9` and `after.tar` from `3ddfc3d`, each containing Makefile, include and modules), PostgreSQL (`pg.tar`), and PostGIS (`postgis-3.7.0-source.tar.gz`). This setup uses ICU 76 shared libraries with matching headers in `headers.tar` under `unicode/`. Use a new container and private writable `/tmp`. The scripts use fixed test server paths.

```sh
bash /work/scripts/setup.sh
for k in 7 0
do
    WORKERS=$k taskset -c 0-7 bash /work/scripts/wall.sh local high-cpu-all > "/tmp/wall$k.jsonl"
done
bash /work/scripts/sw.sh local
cp -a /tmp/p0 /tmp/pext
bash /work/scripts/extcheck.sh
cc -I/tmp/p0/include -L/tmp/p0/lib /work/scripts/client.c -lpq -o /tmp/client
PGHOST=/tmp/sock PGDATABASE=postgres PGUSER=postgres LD_LIBRARY_PATH=/tmp/p0/lib /tmp/client
taskset -c 0-7 bash /work/scripts/guards.sh base local pg 3
taskset -c 8-15 bash /work/scripts/guards.sh base local gis 3
python3 /work/scripts/checkgis.py
taskset -c 0-15 bash /work/scripts/guards.sh base local click 6
cp /tmp/study/base.so /tmp/study/ref.so
cp /tmp/study/local.so /tmp/study/test.so
taskset -c 0-15 bash /work/scripts/followup.sh ref test click 12
cp /tmp/study/local.so /tmp/study/quiet.so
taskset -c 8-15 bash /work/scripts/off.sh base quiet gis 4
cp /tmp/study/base.so /tmp/study/start.so
cp /tmp/study/local.so /tmp/study/end.so
taskset -c 0-15 bash /work/scripts/recheck.sh start end click 32
```
