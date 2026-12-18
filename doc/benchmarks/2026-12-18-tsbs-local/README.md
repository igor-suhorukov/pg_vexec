# Local TSBS CPU queries on PostgreSQL 19

Use the batched bitmap lookup first for a dashboard that plots many hosts over a day. It saved the most milliseconds per request in this test. For frequent latest-reading requests, distributing independent index probes across local workers produced the largest proportional gain. Both depend on the existing B-tree on `(tags_id, time DESC)`. The third optimization reduces filter CPU time, but sending over 1.5 million readings still dominates the fleet query.

## Results

Warm median server time in milliseconds, comparing `vexec.mode=auto` on the parent (`46f4fea`) and combined (`59a07a1`) builds. All 228 outputs, including first executions, matched the original PostgreSQL row counts and SHA-256 digests.

| Generated query | Before | After | Speedup | Faster warm pairs | First run before / after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Maximum CPU, 32 hosts, 24 hours | 176.51 | 128.20 | 1.38× | 12/12 | 373.18 / 272.45 |
| High CPU, all hosts, 12 hours | 462.05 | 452.29 | 1.02× | 8/12 | 457.95 / 460.88 |
| Latest reading per host | 10.75 | 6.26 | 1.72× | 72/72 | 38.70 / 12.01 |

The 32-host query reduced median shared buffer accesses from 277,734 to 201,565. The fleet filter touched the same 178,599 buffers and returned exactly the same rows. Treat its small end-to-end difference as inconclusive. Latest readings still use 4,000 index searches, now shared across local participants.

For comparison with the original report, a separate run of its alternating `off` / `auto` driver on the final build gave 390.77 / 266.39 ms for the maximum, 479.39 / 475.59 ms for the fleet filter, and 11.83 / 5.99 ms for latest readings. This run used six timed pairs and one warm-up pair per query, with no per-query restarts. Physical cache state and run order affect these numbers.

### What changed and when to use it

The design started from the local `algorithm_catalog` knowledge base. Its entries describe candidate techniques. The timings below come from PostgreSQL experiments.

* **Bounded membership, `28e4cb7`**. The `pg_vexec.yaml` entries `bitmap_heap` and `join_bitmap_filter` suggest combining key matches before heap access. The original nested loop read 8,640 readings per key in 32 bitmap heap scans. The revised plan evaluates the uncorrelated dimension lookup once, uses its integer array as a B-tree search key and visits the combined bitmap with a parallel heap scan. PostgreSQL applies index rechecks and the query retains the original grouping and ten maxima. For the 24-hour window the warm SQL screen measured about 166 ms versus 104 ms at 32 keys. For one hour the same change cost 5.6 ms versus 4.6 ms. That reversal is why the optimization requires 16–64 text literals, a unique lookup index, a selective integer key, a matching range index, and a timestamp histogram indicating at least 4,096 hits per key. The threshold is a conservative choice between tested workloads. Small queries, missing statistics and single-worker configurations retain the original plan.
* **One ordered lookup per key, `59a07a1`**. QuestDB's `latest_index` and TimescaleDB's `skip_scan` suggested examining how many entries each key actually needs. The existing lateral query already stops after one match. A trial that raised the outer table's worker count alone stayed serial. The implementation allows an ordinary parallel nested loop only for an ordered, correlated index probe with an immediate unique driving key and a worker-local parameter. Each outer row belongs to one participant. The final sort and uniqueness check stay in the plan. The warm execution-only screen at 1,024 keys measured 2.24 ms serial and 2.56 ms with four workers. At 2,048 keys it measured 4.52 and 3.17 ms. At 4,000 keys it measured 8.85 ms serial and 4.03 ms with seven workers. The code requires an estimate of at least 2,048 driving rows, respects table and server worker limits and leaves the serial path in cost competition. Extra inner filters, offsets, nonunique drivers and unsupported access paths stay on the original path.
* **Exact numeric filters, `0922660`**. The cast preservation rule in DuckDB's `topn_bound` and the catalog's exact integer filters motivated moving the conversion to the constant. An implicit integer-to-numeric comparison with `90.0` becomes an integer comparison with `90` after an exact round trip. The planner retains explicit casts, fractions, out-of-range and nonfinite literals, and predicates on tables with partial or expression indexes. With seven workers, execution without result transport fell from 206.4 ms to 162.6 ms. Serial execution fell from 1,023.6 ms to 696.8 ms. These are 18 warm `EXPLAIN (ANALYZE, TIMING OFF)` measurements per arm and setting, collected in separate blocks. The full query sends 1.56–1.67 million rows. Its measured gain is much smaller. For dashboards that only need counts or trends, measure an aggregate separately before promising similar latency savings for raw exports.

### Measurement controls

The local heap contains 241,920,000 TSBS `cpu-only` readings for 4,000 hosts every ten seconds over January 1–7, 2025 UTC. The generator used seed 123 and commit `e0bac4d8fe421b61b75cdf1a3d0d93901b3942b5`. The fact table has a BRIN on time with 64 pages per range alongside the B-tree. The dimension has a primary key and a unique hostname. Both builds used the same database, indexes, statistics, literal SQL, and session settings. No application SQL or index change is required.

The host was a shared AMD Ryzen 9 9955HX3D. TSBS ran on cores 0–7, with a 42 GiB container limit, 4 GiB shared buffers, 128 MiB work memory, JIT disabled, and up to seven workers per Gather. The PostgreSQL source was `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. The earlier report used a different server revision and cache sequence. Use the paired measurements here for attribution.

For each of six generated statements per type, the two builds alternated which went first. Each arm started after a clean restart of the private instance. First executions have empty PostgreSQL buffers with the OS page cache retained. The warm figures use the next two measurements per statement, or twelve for the invariant latest-reading query. Server durations include delivery to a local psql client. The driver also records client time and JSON plans via `auto_explain` with node timing off. Each output was checked against the original PostgreSQL digest and row count. The raw fleet query is unordered, so the driver sorts complete rows in the C locale before hashing and retains duplicates. Sorting and hashing happen outside the timer.

The archived isolated runs are `num.jsonl`, `batch.jsonl`, `batch-v2.jsonl`, and `probe.jsonl`. The second bitmap trial followed tighter eligibility checks. The combined build was then measured on all three statements. `cross.log` and `cost.log` contain the exploratory sweeps, including slow alternatives. The worker sweep used an exploratory build that admitted smaller drivers to locate the crossover. The short-window and worker cutoffs are workload heuristics. Verify them on other host densities, hardware and concurrency levels before extrapolating.

## Regression and timing checks

The baseline and candidate in each comparison use the same PostgreSQL and extension build options. PostgreSQL and PostGIS each used one warm-up and three measured pairs per mode, alternating order. The following are median elapsed seconds. The original expected-output differences remained identical in both builds.

| Suite | Mode | Before | After | Upstream differences per build |
| --- | --- | ---: | ---: | ---: |
| PostgreSQL, 243 scripts | off | 4.796 | 4.795 | 0 |
| PostgreSQL | auto | 4.882 | 4.882 | 31 |
| PostgreSQL | force | 5.039 | 5.317 | 85 |
| PostgreSQL, six-pair repeat | force | 5.253 | 5.276 | 85 |
| PostGIS 3.7.0, 139 checks | off | 8.218 | 8.343 | 0 |
| PostGIS | auto | 7.571 | 7.523 | 3 |
| PostGIS | force | 7.680 | 7.625 | 9 |

All 243 PostgreSQL outputs matched byte for byte between builds in all 19 pairs including warm-ups. The initial force-mode median rose 5.5%, although two of the three pairs were faster. A six-pair follow-up on CPUs 8–15 measured a 0.4% increase. It ran on a separate CPU cache domain during the combined TSBS run. PostGIS active time fell from 6.259 s to 6.215 s in auto and 6.350 s to 6.315 s in force. The off-mode comparison overlapped an ICU build and extension tests. All 137 PostGIS script outputs matched within each mode. Replacing only the vector scan names with PostgreSQL's names matched all results to off. The other two checks cover uninstallation.

The main PostgreSQL build omitted ICU. The initial extension checks exposed missing ICU collations and dblink. With ICU and dblink installed, all 55 extension regression tests passed along with 12 metamorphic cases. The PostGIS extension passed all 16 tests with dblink installed.

### ClickBench 10M

The input has exactly 10 million rows. Both servers used the same analyzed heap copy, Arrow batches, 16 workers per Gather, and identical settings. Each query ran in both orders with two warm-up pairs per server assignment. The second half swapped the binaries between the two data directories. All 43 queries matched with deterministic tie-breaking in both auto and force. The untouched timing queries can pick different rows at a tied limit or without ordering, including between identical baseline builds. The archive preserves these observations separately from the deterministic answer checks.

All 43 plan shapes matched in each mode. Times below are the sum of per-query median execution times in milliseconds. The first comparison used three measured pairs per server assignment. The follow-up used six, balanced first execution and pinned both servers to CPUs 0–15, one thread per physical core.

| Comparison | Mode | Reference | Second build | Change |
| --- | --- | ---: | ---: | ---: |
| Identical baseline builds | auto | 1,904.87 | 1,912.01 | +0.37% |
| Identical baseline builds | force | 1,887.56 | 1,906.70 | +1.01% |
| Initial comparison | auto | 1,939.49 | 1,976.53 | +1.91% |
| Initial comparison | force | 2,048.72 | 2,031.41 | −0.84% |
| Pinned follow-up | auto | 1,985.53 | 1,992.23 | +0.34% |
| Pinned follow-up | force | 2,019.84 | 2,013.68 | −0.30% |

In the pinned run, resampling complete paired rounds within each assignment 2,000 times gave a 2.5th–97.5th percentile range of −0.77% to +1.12% for auto and −1.13% to +0.60% for force. This describes variability within the run. A small regression remains possible. Geometric mean query time increased 1.1% in auto and 1.0% in force. No ClickBench query uses the three new SQL patterns. A separate 24-pair check of Q05, Q14, Q18, Q25 and Q27 gave changes ranging from −3.4% to +6.6%. The largest increases were Q18 in auto (33.88 to 36.11 ms) and Q05 in force (20.30 to 21.27 ms). The pinned full-suite increases above 10% on Q05 and Q25 in auto and Q27 in force shrank to 0.4%, 0.6% and 3.4% respectively in that check.

## Reproduce

[Download the measurements and drivers](measurements.tar.gz). The archive includes plans, timing samples, reference hashes, generated SQL, loader, generator and the guard scripts. It excludes the large datasets and PostgreSQL source. Check the archived results from this directory with Python 3.11 or later.

```sh
mkdir -p replay
tar -xzf measurements.tar.gz -C replay
python3 verify.py replay
python3 replay/scripts/variation.py replay/study/guard/{base-base,base-final,control-candidate}
python3 replay/scripts/focus.py replay/study/guard/ref-test
```

For a new run use a fresh disposable Linux container with PostgreSQL build tools, PostGIS dependencies, Arrow, Parquet and the project build dependencies. The test image was `pg_accel/vexec-dev:postgis370-verify`. Prepare the following inputs.

1. Copy the existing seven Parquet files and `tags.csv` to the extracted `fixture` directory, or run `bash generate.sh` and `python3 prepare.py` there with the pinned TSBS generator, NumPy and PyArrow available.
2. Create `before.tar` and `after.tar` in the extracted directory with `git archive 46f4fea Makefile include modules` and `git archive 59a07a1 Makefile include modules`. Archive the PostgreSQL revision above as `postgres.tar` and supply an unpackable PostGIS source tree without a top-level prefix as `postgis-3.7.0-source.tar.gz`.
3. Mount the extracted directory at `/work`, its fixture at `/bench`, the project checkout at `/src`, and the ClickBench input directory at `/click-input`. The 10M input was `hits_10m.parquet`, SHA-256 `166352e123c67b7909f82441a64a078aec314803a7d64ebac32b1c2e9aa72388`. Use the container's unprivileged PostgreSQL user, at least 6 GiB shared memory and a private writable `/tmp`. The scripts use fixed temporary paths and replace the extension library only with the test server stopped.

```sh
bash /work/scripts/build.sh
bash /work/scripts/run.sh final lastpoint cpu-max-all-32-24 high-cpu-all > /tmp/combined.jsonl
bash /work/scripts/sw.sh final
PATH=/tmp/p0/bin:$PATH python3 -B /bench/measure.py --queries cpu-max-all-32-24 high-cpu-all lastpoint > /tmp/vs-off.jsonl
for suite in pg gis click
do
    bash /work/scripts/guards.sh base final "$suite" 3
done
python3 /work/scripts/checkgis.py
taskset -c 8-15 bash /work/scripts/force.sh
cp /tmp/study/base.so /tmp/study/control.so
cp /tmp/study/final.so /tmp/study/candidate.so
taskset -c 0-15 bash /work/scripts/guards.sh control candidate click 6
cp /tmp/study/base.so /tmp/study/ref.so
cp /tmp/study/final.so /tmp/study/test.so
taskset -c 0-15 bash /work/scripts/focus.sh ref test click 12
```

The guard scripts reuse the repository's [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) and [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py). For the optional ICU check, the test container had the ICU 76 runtime. Provide its matching headers as `/work/icu-headers.tar` with `unicode/` as the top directory and run `bash /work/scripts/icu.sh`. This creates a separate ICU-enabled build with `contrib/dblink` for the extension's collation and cross-session tests.
