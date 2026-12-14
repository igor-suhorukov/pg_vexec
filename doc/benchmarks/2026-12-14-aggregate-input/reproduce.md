# Reproducing the aggregate input measurements

## Starting evidence

The local knowledge base at `/home/iam/dev/projects/algorithm_catalog` describes an earlier pg_vexec revision, `146e9de`. Running `python3 -B analysis/plans.py` there reproduced 11 of 382 differences in plan names. The archived timing claims apply to that earlier comparison. All timings in this report are new measurements.

* `analysis/README.md`, section 1 and `optimization.yaml`, policy `aggregate_input`, propose pricing a complete scan and aggregate before dropping alternatives. On the new baseline, `scan_four` and `nullable_all` already used batches. This study asks where the same conversion cost remains.
* `engines/pg_vexec.yaml`, entries `vecscan` and `vecagg`, distinguish converting slots to batches from direct handoff. The `fused_sum` entry describes a narrower case with a column and constants. The two-column experiment changes path selection only.
* `OPTIMIZATION.md` and the `aggregate_vector_input` hypothesis informed the matched-build comparisons, separate native result checks and the `lazy` and `minmax` controls. The [archive](measurements.zip) includes the catalog file digests in `scripts/catalog.sha256`.

## Build and load

Use a disposable Linux environment with the [same dependencies and build options](../2026-12-13-datetime/README.md#reproduction). These runs used the local image `pg_accel/vexec-dev:postgis370-verify`, no network, 3 GiB shared memory, a Ryzen 9 9955HX3D, GCC 14.2, ICU 76, GEOS 3.13.1 and PROJ 9.6.0. PostgreSQL 19.0 came from `origin/REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. The SHA-256 of the local PostGIS 3.7.0 source archive was `c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`.

Use clean installation prefixes p0 through p4 with the same PostgreSQL and PostGIS binaries. The corresponding pg_vexec revisions are `937c9fa`, `eed52c8`, `6806008`, `21c72c9` and `242bca8`. The archive records binary SHA-256 values in `hashes.txt` and version output in `release/`. The archived shell scripts record local paths and CPU assignments. They assume this checkout at `/src`, scripts at `/study`, a writable `/tmp` and a non-root build user. The test database contains only generated data.

For the recorded build, export the PostgreSQL tree with `git archive` to `/study/pg.tar` and the baseline's `include` and `modules` directories to `/study/base.tar`. Supply the ICU headers under `/study/unicode` and an empty `/study/setup.sql`. Run `bash /study/build.sh` to build p0. For each other revision unpack its `include` and `modules` under a distinct root and run `bash /study/compile N ROOT` followed by `bash /study/server.sh N s 4-7`. Use separate build trees. The sockets are `/tmp/s0` through `/tmp/s4`. Both packs are preloaded. There is no need for the OSM fixture.

## Timing

Run from this directory in the backend PID namespace, with matching psql on PATH, PGUSER and PGDATABASE set to postgres, and permission to pin the test backends. Adapt affinity to the machine. This example reproduces the four representative measurements and the larger, skewed input.

```sh
python3 compare.py /tmp/s0 /tmp/s1 plain --queries counts means bounds profile nullable wide
python3 compare.py /tmp/s1 /tmp/s2 groups --queries g_sums g_count g_profile g_null g_big g_uniq
python3 compare.py /tmp/s2 /tmp/s3 filters --queries mask mask_sparse mask_empty mask_null g_mask
python3 compare.py /tmp/s3 /tmp/s4 math --queries calc revenue delta net arith_null g_revenue
python3 compare.py /tmp/s0 /tmp/s4 skew --rows 1000000 --pairs 16 --cpu 5 --skew \
    --queries counts profile g_sums g_profile mask g_mask revenue g_revenue sums minmax
for layout in postgres arrow; do
    psql -X -qAt -h /tmp/s4 -c "SET vexec.batch_format=$layout" -f edges.sql
done
```

The JSON files enumerate the exact queries for each run and contain sample round-zero plans. [compare.py](compare.py) checks sorted answer rows from both builds against native execution, preserving duplicates. Round −3 through −1 warms each query. Build order alternates within a persistent session per arm. Only server execution from `EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)` enters the speedups. Planning is recorded separately. Setup, verification and client round trips are outside these times. JIT and parallel workers are disabled in serial runs. Work memory defaults to 4 MiB on this fixture.

* The initial `screen` used s0 twice with `--pairs 9 --force`. The `expr-screen` repeat used s2 twice with `--pairs 13 --force`. Force mode tests a candidate and can bypass ordinary planning choices. Each implementation comparison runs both builds in auto.
* For every parent comparison, the default uses 21 pairs on CPU 4. The `-arrow` repeat adds `--layout arrow --reverse --cpu 7`. The `-par` repeat uses `--workers 2 --rows 500000 --pairs 15` and a regular table inside a rolled-back transaction so workers can scan it. Serial inputs are temporary tables. Backends for parallel runs inherit CPUs 4–7.
* Run the archive's `groups.sh 1 1 screen --force` and `groups.sh 1 2 auto` with bash for the group-count and memory trials. The `full-*` repeats use s0 and s4 with `--cpu 6 --reverse --pairs 17` and the indicated row count.

## Controls and release suites

Use `bash /study/controls.sh 0 4 controls`, `python3 /study/summarize.py` and `bash /study/follow.sh` for the [general, spatial and catalog controls](../2026-12-14-plan-check/compare_scans.py). Run the same driver on general with `--queries minmax --pairs 400` on CPU 5 then CPU 6 with reversed order for the additional index checks. The driver compares both builds' answers and checks focused queries against native. Repeats use fresh sessions.

Run the archived `core.sh 4` and `pack-test 4` with bash for both installchecks and the metamorphic tests. For the full paired runs, use `release.sh 4` followed by `confirm.sh` with bash. They invoke [postgres.py](../2026-12-13-duckdb-in/postgres.py) on CPUs 0–3, 8–9 and 12–15. The [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py) runs on CPU 11 against dedicated servers r0 and r4 on CPU 10. This covers PostGIS core and uninstall, excluding optional components, upgrades, interrupts, slow cases and loader/dumper tests. The PostgreSQL regression run preloads vexec. The PostGIS servers preload vexec_postgis and vexec.

[compare.py for the release suites](../2026-12-13-duckdb-in/compare.py) checks every saved output file byte for byte within a pair and normalizes only two vector scan names when checking PostGIS enabled results against off. The archive stores the resulting manifests, raw timings and test counts. Run `python3 verify.py` here to check the archive and print the tables.

For the independent PostGIS auto repeat, run `bash /study/fresh.sh` after the first two auto series. It initializes the candidate cluster first, runs both new servers on CPU 5 and the driver on CPU 6, and uses six measured pairs plus a warmup pair. The tail of the second off-mode series ran on separate CPUs during the start of this repeat. Use `python3 /study/gis_times.py` to extract per-test times where the runner logged milliseconds. These times exclude cases without individual timings. The reported release numbers use the entire suite.

For the million-row and boundary checks, use the same sessions and configuration as above. [edges.sql](edges.sql) checks nullable arithmetic, `bigint` limits, NaN, infinities and empty aggregate inputs against native SQL by bidirectional `EXCEPT ALL`. Each of the six cases reached the batch path on each layout.
