# Reproducing the radius experiments

## Evidence and scope

The local `algorithm_catalog` snapshot describes pg_vexec `146e9de`. Its `analysis/plans.py` reproduced earlier plan differences for 11 of 382 queries. Those historical numbers were excluded from this comparison. The starting points for this experiment were the following entries.

| Catalog source | What was tested |
|---|---|
| `engines/sedona-db.yaml`, lines 4749 and 659, `spatial_distance_extraction` and `dwithin_join` | Express the inclusive distance threshold as a constant-radius predicate. Check for expanded box search and verify the full result. |
| `engines/pg_vexec.yaml`, line 676, `spatial_join` | Check the actual [radius binding](../../../modules/vexec/exec/spatial.c#L150), [box expansion](../../../modules/vexec/exec/spatial.c#L965) and [exact recheck](../../../modules/vexec/exec/spatial.c#L1757) against the baseline source. |
| `engines/sedona-db.yaml`, lines 762, 4771 and 4790 | Test a specialized point refinement in a separate build, including semi and anti joins. |
| `OPTIMIZATION.md` | Pair runs by round, keep warmups separate, isolate build and SQL changes, check both directions of EXCEPT ALL and retain negative results. |

The pg_vexec baseline was `29d81b2b08d37f88e3a3411ad52a9bad83785c56`. PostgreSQL 19.0 was built from the local `origin/REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. PostGIS 3.7.0 source archive SHA-256 was `c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`. The machine used a Ryzen 9 9955HX3D, GCC 14.2, ICU 76.1, GEOS 3.13.1 and PROJ 9.6.0. The [archive](measurements.zip) contains binaries' SHA-256 values in `release/hashes.txt`, version output, raw rounds, sample JSON plans and the output comparison manifest.

## Running the SQL comparison

Use disposable databases with `vexec_postgis,vexec` preloaded and vexec, postgis and vexec_postgis installed. Use matching psql on PATH, set PGUSER and PGDATABASE, and run the drivers from this directory in the backend PID namespace with CPU affinity permitted. Use an available CPU number on other hosts. The generated case needs no input files.

```sh
export PGUSER=postgres PGDATABASE=postgres
python3 radius.py /tmp/f0 --cpu 5 --grid --plans grid.json > grid.csv
```

For the OSM trials, follow the [environment instructions](../2026-12-14-plan-check/reproduce.md#environment) and [fixture hashes](../2026-12-12-osm-spatial/README.md#reproduction). Use loader `6c8e5223c23890c8680d633040079e70cd85a101`. The run used 384 MB each of shared and temp buffers. Generate the fixture with [setup.py](../2026-12-12-osm-spatial/setup.py) and the loader's `database_init.sql`. Supply the two inputs under the server's `/inputs` or substitute the actual directory in the generated SQL. Run it with psql on each measurement server. The query drivers need only the resulting `preimport_ways_32767` table. Clusters s0 and f0 used the baseline, s1 and f1 the prototype. All four postmasters ran on CPUs 4–7.

```sh
for cpu in 4 7; do
    set -- --cpu "$cpu"
    if [ "$cpu" = 7 ]; then set -- "$@" --reverse; fi
    python3 radius.py /tmp/s0 "$@" --plans sql$cpu.json > sql$cpu.csv
    python3 radius.py /tmp/s0 "$@" --controls --plans limits$cpu.json > limits$cpu.csv
    python3 radius.py /tmp/s0 "$@" --threshold --plans threshold$cpu.json > threshold$cpu.csv
done
python3 radius.py /tmp/f0 --cpu 5 --holdout --plans holdout.json > holdout.csv
```

Each case rotates the starting query and reverses direction every full cycle. Rounds −3 through −1 warm up the tables. Rounds 0 through 11 measure the complete count query with `EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)`. The CSV separates planning from execution. Projection into the test tables, index construction, settings, result checks and client round trips are outside execution time. JIT and parallel workers are off, work_mem is 4 MB. Temporary tables keep the inputs local. The threshold case uses the first 4,096 sites by ID. The limits run starts with the full sample then reduces it to 4,096. The holdout removes the last 128 IDs from the sites and uses them for anchors.

[The SQL driver](radius.py) checks each query's full ID pairs against native `ST_Distance <= r` before timing. [The prototype driver](prototype.py) checks each build against native execution of the same predicate, then checks plans, decision counts and remaining exact tests. Both use bidirectional `EXCEPT ALL` in off mode and also check the count. Run [summarize.py](summarize.py) to validate and read the saved rounds. Its percentage is the median of the per-round changes relative to the first arm. A speedup divides the first arm by the second within each pair.

## Reproducing the rejected build

Build the baseline and prototype in separate disposable prefixes p0 and p1 using the same PostgreSQL and PostGIS binaries. The experiment uses the [repository build script](../../../test/vexec/build.sh) with `VEXEC_SKIP_MODULES="vexec_flight vexec_parquet"`, explicit PG_CONFIG, VEXEC_SRC and separate VEXEC_BUILD directories. To generate the trial source from this directory, set `repo` to the root of this checkout.

```sh
trial=$(mktemp -d)
git -C "$repo" archive 29d81b2 include modules | tar -x -C "$trial"
unzip -p measurements.zip experiment.patch | patch -d "$trial" -p1
```

For the following commands start both s servers, then use fresh f servers for the longer runs. The last 41 pairs per case ran after all release tests ended.

```sh
for cpu in 4 7; do
    set -- --cpu "$cpu"
    if [ "$cpu" = 7 ]; then set -- "$@" --reverse; fi
    python3 prototype.py /tmp/s0 /tmp/s1 "$@" --plans trial$cpu.json > trial$cpu.csv
    python3 prototype.py /tmp/f0 /tmp/f1 "$@" --pairs 41 --plans final$cpu.json > final$cpu.csv
done
python3 prototype.py /tmp/s0 /tmp/s1 --cpu 4 --layout arrow --reverse --plans arrow.json > arrow.csv
for layout in postgres arrow; do
    psql -X -h /tmp/s1 -c "SET vexec.batch_format=$layout" -f edges.sql
done
```

The [scan driver](../2026-12-14-plan-check/compare_scans.py) ran on s0 and s1, 150,000 rows, CPU 5 then CPU 6 with `--reverse`, 13 pairs for general and 31 for spatial. Repeat on f0 and f1 with 81 pairs for the general cases listed in `followup/cases`, reversing CPU 5 instead. The 101-pair prototype checks on these same servers used `--cases zero intersection indexed polygon medium`. For `standalone/cases` the scan driver used 151 pairs in the order f0/f1, f0/s0 and f1/s1 on CPU 4, then CPU 7 with `--reverse`. The last two comparisons use the same build on both servers.

## Release runs

Use [postgres.py](../2026-12-13-duckdb-in/postgres.py) on CPUs 0–3,8–9,12–15 with the built PostgreSQL regression directory and prefixes p0 and p1 for six pairs per mode. Start separate clusters r0 and r1 on CPU 10. Run [active.py](../2026-12-13-duckdb-comparisons/active.py) on CPU 11 with the configured PostGIS source tree, r0 and r1 for six auto, six force and two off pairs. The PostGIS suite excludes optional modules, upgrades, interrupts, slow cases and loader/dumper tests. [compare.py](../2026-12-13-duckdb-in/compare.py) takes the output directories for PostgreSQL and PostGIS off, auto and force in that order, with `--after 1`. It checks every pair's saved outputs before writing the digests.

For the extension installchecks use the server settings in [suite.sh](../../../test/vexec/suite.sh) and the temporary version scripts from [pack.sh](../../../modules/vexec_postgis/test/pack.sh). Run the pack Makefile's default installcheck to include metrics and batch_extent.
