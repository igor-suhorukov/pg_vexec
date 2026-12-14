# Repeating the measurements

The local `algorithm_catalog` snapshot matched pg_vexec `146e9de9d71f13425f3c087b09d2f4a4d8ac5d2a`. The starting points were `analysis/README.md`, `optimization.yaml` (aggregate_input), `engines/pg_vexec.yaml` (vecscan, vecagg, join_extent, spatial_join and bloom), SedonaDB's spatial index and the DuckDB-inspired `analysis/bloom.py` model. Running `python3 analysis/plans.py` in the catalog reproduced the archived mode comparisons. All timings in this report come from new SQL runs.

## Environment

Use the [PostgreSQL and PostGIS build instructions](../2026-12-13-datetime/README.md#reproduction) and [OSM input checksums and setup](../2026-12-12-osm-spatial/README.md#reproduction). Install contrib/hstore as well as dblink. This run used the local `origin/REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, PostgreSQL 19.0, PostGIS 3.7.0 core, GEOS 3.13.1, PROJ 9.6.0, GCC 14.2, ICU 76 and a Ryzen 9 9955HX3D. PostGIS source SHA-256 was `c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`. The loader checkout was `6c8e5223c23890c8680d633040079e70cd85a101`.

Use three **separate disposable** PostgreSQL installations p0, p1 and p2 with the same PostgreSQL binaries. Build the unmodified extension in p0. For p1 apply only `plain-sum.patch` to a source copy and for p2 apply only `bloom-experiment.patch` to another copy, using `patch -p1` at the source root. The latter is a rejected experiment. Build with [build.sh](../../../test/vexec/build.sh), separate VEXEC_BUILD directories, matching VEXEC_SRC and PG_CONFIG and VEXEC_SKIP_MODULES set to `vexec_flight vexec_parquet`.

Start independent clusters on private sockets /tmp/s0, /tmp/s1 and /tmp/s2. Use C locale, UTF8, 384 MB each of shared_buffers and temp_buffers, default work_mem unless overridden by a driver, JIT, autovacuum and fsync off, checkpoint_timeout 1h, max_wal_size 4GB and max_parallel_workers_per_gather 0. These settings are for disposable data. Preload `vexec_postgis,vexec`, then create vexec, postgis and vexec_postgis. Load the Thailand and H3 fixture on s0. Run from this directory with matching psql on PATH and permission to set backend affinity in the same PID namespace.

## Initial experiments

Extract the two patches from [measurements.zip](measurements.zip) for the prototype builds. The original spatial trials used a literal extent subquery. The current assignment driver measures the generic psql helper as well, including the lookup of the column and SRID.

```sh
export PGUSER=postgres PGDATABASE=postgres
a=/tmp/s0
b=/tmp/s1
python3 assignment.py "$a" --cases default box extent --pairs 24 --plans main.json
python3 assignment.py "$a" --cases default box extent --pairs 12 --memory 4
python3 assignment.py "$a" --cases default box extent --pairs 12 --seed
python3 assignment.py "$a" --cases default box extent --pairs 12 --rows 4096
python3 assignment.py "$a" --cases default box extent --pairs 12 --rows 1
python3 assignment.py "$a" --cases default extent box --pairs 12 --outliers
python3 assignment.py "$a" --cases default extent native native_extent --pairs 12
python3 assignment.py "$a" --cases default extent box --pairs 12

python3 compare_scans.py "$a" "$b" general --pairs 17 --cpu 4
python3 compare_scans.py "$a" "$b" general --pairs 17 --cpu 7 --reverse
python3 compare_scans.py "$a" "$b" spatial --pairs 41 --cpu 4
python3 compare_scans.py "$a" "$b" spatial --pairs 41 --cpu 7 --reverse
python3 compare_scans.py "$a" "$b" general --rows 1000000 --pairs 17 --queries scan_four nullable_all
python3 compare_scans.py "$a" "$b" width --rows 500000 --workers 2 --pairs 17
for layout in postgres arrow; do
    set -- --layout "$layout" --cpu 4
    if [ "$layout" = arrow ]; then set -- --layout arrow --cpu 7 --reverse; fi
    python3 compare_scans.py "$a" "$b" general "$@" --pairs 41 --raw "$layout.csv" \
        --queries scan_four nullable_all lazy sparse_two minmax
    for rows in 9999 10000 150000; do
        python3 compare_scans.py "$a" "$b" width "$@" --rows "$rows" --pairs 21
    done
done
python3 edges.py "$a" "$b"
python3 join.py "$a" /tmp/s2 --cpu 6 --seed 13
python3 join.py "$a" /tmp/s2 --cpu 5 --seed 17
```

For `repeat-x` and `repeat-y`, create two fresh server pairs confined to CPUs 4–7. Use the query column of the corresponding CSV for `--queries` in the general run, 81 pairs on CPU 7 and CPU 4 with --reverse respectively. Repeat the parallel width comparison for 41 pairs per server pair. For `local-*`, use the same baseline socket twice and add `--candidate-convert-cost 0.0005` for 41 pairs, CPU 4 then CPU 7 with --reverse. Use the five focused general queries or parallel width at 500,000 rows. The SQL driver checks results against native for focused runs, all width cases and changed plans. The general and spatial sweeps compare both builds. The assignment driver rotates arms, uses three warmup rounds and verifies the first warmup and last timed results against native.

## Prototype release checks

Use the [existing release drivers](../2026-12-13-datetime/README.md#reproduction). For the PostgreSQL parallel schedule run `../2026-12-13-duckdb-in/postgres.py` on CPUs 0–3,8,9,12–15 with p0 then p1 for eight pairs and swap prefixes for six more. For PostGIS create independent r0 and r1 servers pinned to CPU 10. Run `../2026-12-13-duckdb-comparisons/active.py` on CPU 11 in auto, force and off for eight, eight and one pair respectively, then reverse servers and run force, auto and off for four pairs each. This driver records database active time and elapsed time through uninstall, before querying statistics and dropping the database. Each driver adds a warmup pair. Run `../2026-12-13-duckdb-in/compare.py` with the four temporary output paths and `--after 1` for each pass. The archive contains the two output manifests. Installchecks used p1, the [core suite settings](../../../test/vexec/suite.sh) and [temporary version scripts](../../../modules/vexec_postgis/test/pack.sh).

## Implementation checks

Use the same source revisions, compiler, fixture and settings as above. The
implementation archive uses different installation numbers from the initial
experiments. Build `146e9de`, `6386456`, `93904f5`, `d8e640f` and `0ae4018` in
p0, p1, p2, p5 and p7 respectively. Use p7 for the pack tests, including
`batch_extent`. The intermediate three-column loop trials in
`implementation.zip/trials` were discarded. Trial 3 put a third constant
width in the existing function. Trial 4 dispatched the separate function
in the main page loop. Trial 5 uses the committed dispatch in the cached
reader. Trial 6 cached all eight column lengths and trial 7 limits the
length cache to two. The `before-length` folder contains the earlier
release and scan comparisons against p5.

Run these commands from the directory containing this file. Match pN
with socket /tmp/sN. Load the same fixture into s7. Constrain the
parallel servers to CPUs 4–7. For the general and spatial sweeps make
two fresh pairs of servers from p0 and p7 on the same CPUs.

```sh
a=/tmp/s0
b=/tmp/s7
python3 compare_scans.py "$a" /tmp/s1 general --pairs 31 \
    --queries scan_four nullable_all lazy sparse_two minmax
python3 compare_scans.py /tmp/s1 /tmp/s2 width --pairs 31 --workers 2 --rows 500000
python3 compare_scans.py /tmp/s1 /tmp/s2 width --pairs 31 --workers 2 --rows 500000 --layout arrow --reverse
python3 edges.py "$a" "$b"

for cpu in 4 7; do
    set -- --cpu "$cpu"
    if [ "$cpu" = 7 ]; then set -- "$@" --reverse; fi
    python3 compare_scans.py "$a" "$b" general "$@" --pairs 17
    python3 compare_scans.py "$a" "$b" spatial "$@" --pairs 31
    python3 compare_scans.py "$a" "$b" width "$@" --pairs 51 --workers 2 --rows 500000
done

for layout in postgres arrow; do
    set -- --cpu 4 --layout "$layout"
    if [ "$layout" = arrow ]; then set -- --cpu 7 --layout arrow --reverse; fi
    for workers in 0 2; do
        python3 compare_scans.py /tmp/s2 "$b" width "$@" --pairs 81 --workers "$workers" \
            --rows 500000 --queries sum1 sum2 sum3 sum4
    done
    python3 compare_scans.py "$a" "$b" general "$@" --pairs 81 \
        --queries i2_filter1 i2_filter4 i2_filter64 f8_filter8 affdense affsparse scan_single4 scan_pair scan_three scan_four nullable_last nullable_two nullable_all missing_three sparse_two lazy
    python3 compare_scans.py "$a" "$b" width "$@" --pairs 31 --rows 9999
done

python3 assignment.py "$b" --cases default extent box --pairs 21 --plans extent.json
python3 assignment.py "$b" --cases default extent box --pairs 12 --memory 4
python3 assignment.py "$b" --cases default extent box --pairs 12 --seed
python3 assignment.py "$b" --cases default extent box --pairs 12 --rows 4096
python3 assignment.py "$b" --cases default extent box --pairs 12 --rows 1
python3 assignment.py "$b" --cases default extent box --pairs 12 --outliers
python3 assignment.py "$b" --cases default extent native native_extent --pairs 12
```

For the two 81-pair general follow-ups (`repeat`, then `confirm`), pass
the query column of the corresponding CSV to `--queries`. Use CPU 7
then CPU 4 with `--reverse`. Repeat the 500,000-row parallel width
sweep with 81 pairs in each order. For the `length` tests compare p5
and p7 with 81 pairs for the queries in each layout CSV. For the isolated
three-column change compare p2 and p5 with the same width settings.
For `fresh`, create two fresh pairs pinned to CPUs 4–5. Run `spatial`
with `--queries intersects --pairs 101` in auto and off, then `width`
with `--workers 2 --rows 500000 --pairs 101 --queries sum3 sum4`.
Use CPU 4 and then CPU 5 with `--reverse`. The `--raw path.csv` option
saves individual rounds. For the 61-pair placement controls repeat
`intersects` in off, auto and force on CPU 4 on the first fresh pair.
Repeat on a new pair with `postgis-3,vexec_postgis,vexec` preloaded in
that order. Repeat the 101-pair auto and off controls with 121 pairs
on each fresh server pair after all concurrent benchmarking finishes.
Save these under `standalone`.

For the final release measurements, use the same drivers as the prototype
comparison, with `--after 7` for compare.py. The first PostgreSQL run used
CPUs 0–3,8,9,12–15 with p0 then p7 for six pairs per mode. The second used
CPUs 16–19,24,25,28,29 with p7 then p0 for four pairs. For PostGIS use two
servers on CPU 10 and run the driver on CPU 11 with r0 then r7 in auto,
force and off for six, six and two pairs. Repeat on CPUs 30 and 31 with r7
then r0 in force, auto and off for five, five and two pairs. Run auto on
fresh servers on CPUs 6 and 7 for six more pairs with r7 first.
Each mode adds one warmup pair per pass. The PostgreSQL and PostGIS
suites ran concurrently and shared some physical cores via SMT.
The fresh PostGIS output comparison reuses the first PostgreSQL, force
and off output directories. Count only the fresh auto runs from it.
