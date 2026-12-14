# Reproducing the integer LIKE and fixed-width scan study

## Inputs

The local knowledge base at `/home/iam/dev/projects/algorithm_catalog` describes revision `146e9de`. Its `analysis/README.md` section 1 and `data/pg19-modes-20261212/query-times.csv` name the `lazy` query and its negative result in force mode. Running `python3 -B analysis/plans.py` there identified 11 plan differences across 382 cases. The `heap_prefilter` and `vecscan` entries in `engines/pg_vexec.yaml` describe comparing attributes before deformation and the cost of handing batches to an aggregate. `optimization.yaml` and `OPTIMIZATION.md` informed the matched builds, controls and result checks. File hashes are in `scripts/catalog.sha256` in the [archive](measurements.zip).

The baseline for the experiments here was `ea9b08d`. To verify the archived counts, timings and plan changes, run `python3 verify.py` in this directory. The archive includes raw measurements, first measured JSON plans for the integer driver, suite output manifests, build hashes, test logs and the scripts referenced below. The suite drivers compare the full output files during the runs. Only digests of those outputs are archived.

## Build

These measurements used a disposable, network-isolated Linux container from `pg_accel/vexec-dev:postgis370-verify` with 3 GiB shared memory on a Ryzen 9 9955HX3D. GCC 14.2, ICU 76, GEOS 3.13.1 and PROJ 9.6.0 were available. PostgreSQL 19.0 came from the local `origin/REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. The SHA-256 of `test/results/postgis370-20261208/postgis-3.7.0-source.tar.gz` was `c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`.

Mount this checkout at `/src`, extract the archive's scripts under `/study` and use a non-root build user. Supply an empty `/study/setup.sql` and ICU headers under `/study/unicode`. Place a git archive of the PostgreSQL revision at `/study/pg.tar` and a git archive of the baseline's `modules` and `include` at `/study/base.tar`. Run `bash /study/build.sh`. It builds PostgreSQL and PostGIS once and starts the baseline. PostGIS optional components and the vexec Flight and Parquet modules are excluded. See also the [build notes](../2026-12-13-datetime/README.md#reproduction).

For each further revision, unpack its `include` and `modules` to a separate source tree. Run `bash /study/compile N /path/to/tree` and `bash /study/server.sh N s 4-7`, replacing N with its build number. Each installation has its own prefix `/tmp/pN` and a cluster using socket `/tmp/sN`. The clusters use locale C, UTF-8, no JIT, no gather workers, 384 MiB shared buffers and 384 MiB temp buffers. Both vexec_postgis and vexec are preloaded.

| N | Revision or experiment | Measurements |
|---|---|---|
| 0 | `ea9b08d` | Baseline and SQL screen |
| 1 | `047469b` | Suffix |
| 2 | `827af4a` | Substring |
| 3 | `d00e1ed` | Exact literal |
| 4 | `6dccc41` | Unique index |
| 5 | 4 plus `p5.diff` | Matcher outside heap reader |
| 6 | 4 plus `p6.diff` | First dense loop |
| 7 | 6 plus `p7.diff` | Pairwise interval search |
| 8–11 | 4 plus the corresponding `pN.diff` | Loop placement and offsets |
| 12 | `5dfd328` | Two and three columns |
| 13 | `ff19b5f` | One column |
| 14 | `a93b076` | Decimal prefix lookup, final build |

The header in `scripts/trial1.h` replaces `expr/intlike.h` in the first suffix experiment. Its results are under `trial1/`. All numbered patches are optional rejected experiments. The release comparisons require only 0, 4, 12, 13 and 14.

## Focused experiments

* Run `bash /study/measure.sh` for the SQL screen, the first four changes and the two- and three-column change. The script uses [compare.py](compare.py) and the [general and spatial driver](../2026-12-14-plan-check/compare_scans.py). `bash /study/variants.sh` repeats the intermediate loop experiments. `bash /study/repeat-final.sh` measures single-column inputs and the combined result. Use a fresh results folder between builds for files with common names. Results from 4, 12 and 13 are under `four/`, `twelve/` and `thirteen/`, respectively. The root contains final controls and extension checks. The runs in `check/` belong to 13. The final build uses `bits.sh` for the targeted tests under `bits/`. The `check/` repeats use CPUs 4 and 7 with no other benchmark backend pinned there.
* For the integer tests, each connection creates a table of the same positive IDs, mixed-sign and nullable integers, a payload and a unique index on the ID. The driver checks each answer against mode off and saves server planning and execution times separately. It uses three warmups and alternates execution order. The stage files use 21 measured pairs per case. PostgreSQL layout ran on CPU 4 and Arrow on CPU 7 with the opposite starting order. `screen` uses 15 pairs on the baseline. The screen's arithmetic expressions are specific to its positive ID range. `probe5` and `probe6` use 301 pairs each.
* For the 382 general and nine spatial controls, run `bash /study/controls.sh 0 N controls`, `python3 /study/summarize.py` from `/tmp/runs` and `bash /study/follow-final.sh N`. Both CPUs compare answers between builds. The 13-pair general and 31-pair spatial runs trigger an 81-pair follow-up when both median candidate/baseline ratios exceed 1.015. The threshold is a screening rule. Keep the individual results when interpreting small changes. A 151-pair series and a separate 81-pair series repeat the catalog query.
* Run `bash /study/core.sh N` and `bash /study/pack-test N`. The latter supplies two empty version-switch scripts used by the pack's test fixture. Run [edges.sql](edges.sql) with each batch layout and [permissions.sql](permissions.sql) in a separate disposable database as the bootstrap superuser. Both use transactions and roll back.

## Release comparisons

Run the archived scripts from the same container. Build 4 used `release.sh 4` and `confirm.sh`. Build 12 used `final.sh 12` and `fresh12.sh`. Build 13 used `last.sh 13` and `fresh13.sh`. The first release run initializes the baseline r0 server for later runs. The folder names in the archive are chronological. **The final build used `bits-release.sh 14` and `fresh14.sh`. Its results are under `bits-release/` and `bits-fresh/`.**

[postgres.py](../2026-12-13-duckdb-in/postgres.py) runs the full PostgreSQL parallel schedule with vexec preloaded on CPUs 0–3, 8–9 and 12–15. [active.py](../2026-12-13-duckdb-comparisons/active.py) runs PostGIS core plus uninstall using the server on CPU 10 and driver on 11. Independent repeats reverse server order and use fresh clusters on CPU 5 and a driver on 6. The PostGIS scope excludes upgrades, interrupts, slow cases, optional components and the loader/dumper tests. Each series has a warmup pair. Each measured pair alternates order. [The comparison script](../2026-12-13-duckdb-in/compare.py) compares paired output byte for byte. Its additional enabled-versus-off PostGIS check normalizes two vector scan names.

The suites and some smaller trials overlapped on the same host. CPU frequency, cache and memory traffic vary. In particular the 5/6 repeats under load overlapped the fresh-cluster trial. The separate `check/` series repeats the key controls on other CPUs. The reported percentage change is the median of paired time ratios minus one. Medians of the two columns may give a different ratio.

The PostgreSQL force comparison for build 13 includes six more measured pairs from `pg-repeat.sh` with the order reversed after the first series showed a small positive median. Run it after `last.sh`. The archive also includes `check/stats4` and `check/stats7`, two 251-pair repeats at a statistics target of 500. These controls address the variation in the text payload estimate when the original `ANALYZE` sampled a subset of the table.

For build 14 the new prefix cases in the extension test include both neighbours of powers of two. Run the first part of `bits.sh` before the suites. Run its `bits/full` and `bits/million` commands after the control sweep. The `bits/against` runs compare 0 to 14 on both CPUs. The `bits/parent` runs compare 13 to 14 on the PostgreSQL and Arrow layouts respectively. Build 13 also has two quieter 151-pair repeats named `check/quiet` after the other benchmarks stopped.
