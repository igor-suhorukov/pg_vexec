# Reproducing the text scan measurements

## Starting point

The local knowledge base `/home/iam/dev/projects/algorithm_catalog` describes an earlier pg_vexec revision. The `analysis/README.md` comparison, reproduced with `python3 -B analysis/plans.py`, finds 11 differences in node names over 382 queries. This report uses the query definitions from `data/pg19-modes-20261212/query-times.csv` and the [most recent measurement archive](../2026-12-14-integer-like/measurements.zip) to choose targets. The latter already includes integer LIKE fusion. The new baseline is `b1d825b`.

* `engines/pg_vexec.yaml` entries `heap_cached_projection` and `heap_prefilter` describe direct access at known offsets, with general tuple deformation for uncertain rows. The trials extend that approach to the first variable-length field and its neighbour.
* The `grouped` entry describes hashing and full-key comparison. The grouping trial measures the cost of building probes for one text or bytea column. It retains the existing equality and hash algorithms.
* The matching tests follow the catalog's emphasis on exact results for repeated and multibyte strings, including `catalog.yaml` entry `text.substring_exact`. `OPTIMIZATION.md` and `optimization.yaml` informed the paired design. The archive includes checksums in `scripts/catalog.sha256`.

## Installation and scripts

Run `python3 verify.py` in this directory to check [the archived measurements](measurements.zip). Python's standard library suffices. For a rerun, extract `scripts/` from the archive at `/study` and use the same [build procedure and dependencies](../2026-12-14-integer-like/reproduce.md#build). Use `git archive b1d825b modules include` for the baseline tar. Use PostgreSQL commit `29552d60514c85a069245110f3754f21ea8be32e` from the local `origin/REL_19_STABLE` and the local PostGIS 3.7.0 source archive, SHA-256 `c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`. Use a non-root account, a writable `/tmp`, this checkout at `/src` and a separate installation for each build. The original container was `pg_accel/vexec-dev:postgis370-verify` with networking disabled and 3 GiB shared memory.

Run `bash /study/build.sh` for build 0. Builds 1 through 5 correspond to the first five commits in the parent comparison table. The table below identifies later builds. For each N, unpack that revision's `modules` and `include` and use `bash /study/compile N /path/to/tree` followed by `bash /study/server.sh N s 4-7`. The private servers preload vexec and vexec_postgis, use UTF-8 in locale C, 384 MiB shared and temporary buffers and no JIT or parallel gather workers. See `hashes.txt` and `release/r0.txt` for the binaries and versions.

Run `bash /study/trials.sh` for the main experiments and controls. The script records the commands in a convenient sequential order. The recorded trials ran as each build became available. The driver uses three warmups, alternates execution order and records planning and execution times separately. It compares sorted answers with native PostgreSQL in off mode. Except for the preliminary SQL screen, the same SQL runs on both builds. The initial five-pair baseline repeat preceded adding the three extra grouping cases to [bench.py](bench.py). The SQL screen uses the generated fixture's specific non-null columns and key distribution.

The driver uses CPU 4 for the PostgreSQL layout and CPU 7 with reversed starting order for Arrow. The main parent comparisons have 21 pairs per query. For build 5 the combined comparisons use 31 pairs in auto mode, 41 for selected queries in force mode, and 13 for the million-row run. The [general and spatial driver](../2026-12-14-plan-check/compare_scans.py) compares both builds' answers and records every measured pair. Its 13-pair general and 31-pair spatial sweeps repeat on both CPUs in the PostgreSQL layout. Ratios above 1.015 on both CPUs trigger 81 more pairs. The 301-pair repeats include the two remaining flags and related arithmetic controls.

Optional trial patches in `scripts/` are relative to build 0 for `firstA.diff` and build 4 for `groupingA.diff` and `groupingB.diff`. Substitute each trial for its successor and run the corresponding stage of `bench.py`. Its files are stored under the matching subdirectory.

## Correctness and release runs

Run `bash /study/core.sh 5` and `bash /study/pack-test 5` for installcheck and metamorphic verification. The latter supplies the two empty version-switch scripts required by the PostGIS pack tests. An earlier isolated `vexec_agg` run in `focus5.log` missed the extension created by `vexec_scan` and failed on the exchange-area checks. The complete suite runs them in order. The corrected repeat with `bash /study/focus.sh 5` passed both cases. See `focus5-repeat.log`. [edges.sql](edges.sql) compares the actual projected results and selected IDs with native SQL in UTF-8 and LATIN1 using both layouts.

Run `bash /study/release.sh 5` and `bash /study/fresh.sh`, then `bash /study/idle.sh` once all other measurements finish. The [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) runs the 243-test parallel schedule with vexec preloaded on CPUs 0–3, 8–9 and 12–15. The [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py) runs core and uninstall on CPU 10 with its driver on 11. The fresh-cluster repeat reverses order on CPUs 5 and 6. It uses a separate copy of the build directory. Optional PostGIS components, upgrades, slow cases, interrupts and loader/dumper tests are outside this run. Each series discards one warmup pair. Within each pair the [output comparator](../2026-12-13-duckdb-in/compare.py) checks files byte for byte. The archive keeps the resulting digests. The additional PostGIS comparison with off mode normalizes two scan names.

Some runs overlapped on different cores of the same host. Frequency, cache and memory traffic can affect timings. Percentage changes use the median of candidate/baseline time ratios minus one. The intervals use the sign test for a median assuming independent pairs. They summarize uncertainty and do not establish a hard upper limit on regressions.

## Follow-up measurements and final build

The initial 301-pair controls found a smallint slowdown. Run `bash /study/quiet.sh` after `idle.sh` to repeat these queries without a competing benchmark on three sets of servers. The `u`, `k` and `s` prefixes identify the isolated PostGIS, fresh PostGIS and original benchmark clusters respectively.

| Build | Base or commit | Files and commands |
|---|---|---|
| 6 | Apply `widths.diff` to build 5 | `bash /study/widths.sh 6 widths` |
| 7 | Apply `direct.diff` to build 5 | `bash /study/widths.sh 7 direct` |
| 8 | `d229c13` | `bash /study/widths.sh 8 both` |
| 9 | `56587e7` | `bash /study/wider.sh 9 wide`, `bash /study/wide-confirm.sh 9 wide` and `bash /study/heap-test.sh 9` |
| 10 | `12ba8b7` | `bash /study/single.sh 10 single` |

The width comparisons use the general driver, 101 pairs, both CPUs and opposite starting orders. In `both/54.csv`, for example, 5 denotes the reference build and 4 the CPU. The wide confirmation includes 201-pair repeats and a separate 101-pair comparison with one through eight integer sums under force mode. Builds 6 and 7 are rejected alternatives.

The **latest results are in `complete/`**. The earlier `final/` directory contains the comparison ending at build 8, before the wide and single-column changes. Both compare against build 0. To repeat the measurements in order run the following inside the container, after the initial build 5 release tests. The release scripts reuse the original `r0` cluster. The fresh runs use independent clusters and PostGIS build directories.

```sh
. /study/env
for n in 8 10
do
    prefix=final
    if [ "$n" = 10 ]
    then
        prefix=complete
    fi
    bash "/study/$prefix-release.sh" "$n"
    bash "/study/$prefix-fresh.sh"
    bash "/study/$prefix-extras.sh" "$n"
    bash "/study/$prefix-checks.sh" "$n"
    bash "/study/$prefix-targets.sh" "$n"
    bash "/study/$prefix-confirm.sh" "$n"
done
PGHOST=/tmp/s10 psql -XqAt -v ON_ERROR_STOP=1 -f "$d/2026-12-14-text-scans/projections.sql"
bash /study/complete-filter.sh
bash /study/selective.sh
bash /study/complete-idle.sh
bash /study/complete-pg.sh
```

For each build the two upstream runs, extension tests and general controls originally ran concurrently. The targeted tests started after the controls. The `confirm` script repeats the fixed-width controls for 301 pairs per CPU. The `complete-filter` script checks the large fixed sum (51 pairs) and both filtered layouts (151 pairs). The selective filter repeat uses 301 pairs with the opposite starting order on the separate PostGIS comparison servers, once their suite has finished. [projections.sql](projections.sql) forces each layout, checks that EXPLAIN shows a vector scan and compares all 5,401 rows per projection with native PostgreSQL.

The last PostGIS series runs on CPU 4 with its driver on CPU 7, with all other benchmarks stopped. It reverses the initial build order from the first isolated series. For builds 5 and 10 the verifier reports both the first 11 pairs and this extra six-pair series along with their pooled result. The first two series of each build used different server CPUs and different starting orders.

The PostgreSQL auto run includes a separate six-pair repeat after the isolated PostGIS runs. It starts with the candidate cluster and uses the original parallel schedule and CPU set. The verifier reports the original eight and the additional six pairs separately and together.
