# Profiling the optimizer ports with pg_otel_probe

Use the ports to find a plan that does expensive work, then time the original
SQL on two builds with the probe unloaded. The [worked example](../../doc/benchmarks/2027-01-02-optimizer/README.md)
covers DuckDB, ClickHouse and QuestDB. The runner supports these three packs.
It keeps the upstream file and marker, including XML query indices, alongside
the location of the translated SQL.

## Capture one pair

Run as a non-root user with PostgreSQL 19, vexec, pg_otel_probe and its agent
installed in the same PostgreSQL prefix. The probe and agent must support
`otel_probe.parquet_drain`. Use a checkout with `capture.py begin --require-drain`
and the advisor branch with `--case-map`. DuckDB cases also require
[vexec_duckdb](../../modules/vexec_duckdb/README.md) and DuckDB v2.0.1.
The other two packs use heap. The offline advisor needs Python with DuckDB
(tested with 2.0.1). Set `PYTHON` to that interpreter if needed.

From the pg_accel root, export the tests and the probe's advisor to a fresh
directory. This works even if neither branch is checked out.

```bash
set -euo pipefail
export PG_BINDIR=/usr/local/pgsql/bin
export PROBE_SRC="$(realpath ../pg_opentelemetry_probe)"
work=$(mktemp -d)
git archive pg_vexec_tests test/clickhouse_optimizer test/duckdb_optimizer \
    test/questdb_optimizer | tar -xf - -C "$work"
git -C "$PROBE_SRC" archive refs/heads/advisor advisor tools schemas | tar -xf - -C "$work"

for mode in off auto; do
    test/vexec/profile_optimizer.sh "$work/$mode" "$mode" clickhouse duckdb questdb \
        --tests "$work/test"
done
cmp "$work/off/cases.csv" "$work/auto/cases.csv"
"$work/advisor/run.sh" --profile engine-optimization --rank-by impact \
    --baseline "$work/off" --candidate "$work/auto" --database ports --case-map "$work/auto/cases.csv" \
    --batch-rows 4096 --since 1d --until "$(date -u +%FT%TZ)" --out "$work/report"
python3 test/vexec/profile_optimizer.py rank "$work/auto/cases.csv" \
    "$work/report/engine.json" > "$work/hotspots.tsv"
head "$work/hotspots.tsv"
```

Each run creates a fresh local cluster with TCP disabled, JIT off, no parallel
query workers and the development probe profile. It tests a real Parquet
writer barrier before starting the workload. Supply `PROBE_REVISION` and
`VEXEC_REVISION` for the installed builds to include them in the manifest.
It runs one psql session
per file, aborts on error and checks for export losses with the probe's
`tools/capture.py`. It retains the Parquet data, manifest, logs and source
map, then stops and removes the cluster. Use a fresh output path each time.
Keep captures private because they can contain SQL and server metadata.

The capture runner enables `vexec.profile_work` for diagnosis. The server
default remains off. Set `VEXEC_PROFILE_WORK=off` for a less instrumented
capture. Keep the setting identical across builds. E02 can now identify
outer rows read singly because the join could not establish safe read-ahead.
E07 distinguishes zero-column row input. E30 measures repeated DuckDB reader
setup using `vexec_duckdb.reader_opens` and `vexec_duckdb.reader_init_us`.
These count successful reader opens across projection steps and rescans.
Opening a reader can reuse a cached database.

## From the report to a code change

1. Read `comparison.md` for elapsed differences. Use the changed-plan section
   for `off` versus `auto`. Different plans can exclude workload comparisons.
   Use `findings.md` and `hotspots.tsv` for node self time and rule IDs.
   The TSV lists custom operators in top-level statements with a case label.
   The generated map puts SELECT, WITH and EXECUTE markers in the query
   group. The advisor ranks these before unknown statements and fixture
   setup. The impact totals still include setup and control statements.
2. Match a TSV row to the original SQL via `app` and `port`. Each marker
   gets a transaction-local application name based on the port file and
   line. Repeated upstream lines and SQL templates stay distinct. Keep the
   same revision on both sides and compare the maps. Inspect the upstream
   test to understand what plan or data distribution it was designed to
   stress. Confirm the actual PostgreSQL plan with EXPLAIN ANALYZE.
3. Repeat a source group on the old and new builds in the same mode.
   Alternate order, use matching subdirectories such as `before/1` and
   `after/1`, and give the two parent directories to the advisor. Use at
   least five pairs for its interval estimates. The filter keeps the source's
   setup, statements and rollback together. Repeat `--source` for more files.

```bash
test/vexec/profile_optimizer.sh "$work/focus" auto duckdb --tests "$work/test" \
    --source test/optimizer/joins/aggregate_key_join_ce.test
```

4. Check answers with the pack's differential runner against stock PostgreSQL.
   The capture script discards results. Measure the selected queries again
   on servers without the probe, excluding setup. Small fixtures can expose
   overheads that change with scale. Check a production-sized workload before
   generalizing the result.

## Check the timings

For focused paired captures, add `--case-map "$work/after/1/cases.csv"` and
`--case-timings "$work/times.csv"` to the comparison. Use the
[measurement script's format](../../doc/benchmarks/2027-01-02-optimizer/times.csv)
or replace `query` with `app` when a marker occurs more than once.
The advisor flags differences in timing signals for review. Verify the
answers independently and use the uninstrumented runs for speed claims.

To check elapsed times against a slowdown budget without loading traces,
use one CSV containing all required suites and the intended measurement
phases. The [archived example](../../doc/benchmarks/2027-01-02-optimizer/benchmark-pairs.csv)
includes both concurrent and dedicated phases. Each is judged separately.
The example below sets a 1% allowance.

```bash
"$work/advisor/run.sh" --profile engine-optimization --benchmark-gate \
    --regression-pct 1 --benchmark-csv "$work/benchmark-pairs.csv" --out "$work/acceptance"
```

Only a PASS for every supplied group returns zero. Check `comparison.md`
for individual results. A RERUN needs more evidence, including when the
interval crosses the budget. The gate cannot check for omitted workloads.
