# Private integer hash joins on PostgreSQL 19

The executor now compares the byte sizes of two directories after seeing the complete build. For simple, private, in-memory inner joins on a single integer key, it keeps the existing allowance of two direct heads per build row. Above that limit it uses direct addressing only when the alternative fingerprint table is eligible, fits in memory and would cost at least as many bytes. The direct array must still pass its own allocation and memory checks. Shared, spilled, key-only and device builds retain their existing strategies.

For 80,000 rows the fingerprint table has 131,072 eight-byte entries. The same space can hold 262,144 four-byte heads. With a stride of three the keys occupy 239,998 slots. The old cutoff was 160,000. Check `Direct Integer Slots`, `Hash Fingerprint Slots` and `Memory Usage` in EXPLAIN ANALYZE. The [regression test](../../../modules/vexec/sql/vexec_join.sql) exercises equality at the byte limit and the first key beyond it, including negative keys, duplicate payloads and NULL probes.

## Paired measurements

[The driver](join.py) alternates separate baseline and candidate backends on one CPU. Each case compares count and sum against native PostgreSQL and checks which input was built and the number of joined rows. The principal runs used 17 pairs after two warmups. Values are median execution milliseconds for both scans, join and aggregation. Most cases have 80,000 build rows and 400,000 probes with the scan filter disabled.

| Case | PostgreSQL batches | Arrow batches | Peak join KiB, PostgreSQL |
|---|---:|---:|---:|
| Stride 3 | 20.422 → 13.871 | 22.578 → 15.698 | 3,698 → 3,612 |
| One distant key | 20.407 → 13.826 | 21.800 → 14.839 | 3,698 → 3,612 |
| Exactly 262,144 heads | 20.518 → 13.887 | 21.987 → 14.922 | 3,698 → 3,698 |
| One slot too many | 20.103 → 20.142 | 22.786 → 22.800 | 3,698 → 3,698 |
| Four copies, stride 12 | 40.577 → 35.035 | 44.589 → 38.551 | 3,698 → 3,612 |
| 90,000 build rows, stride 5 | 21.596 → 16.144 | 23.891 → 17.779 | 5,023 → 4,733 |
| 400,000 build rows, 2M probes, stride 4 | 112.366 → 81.339 | 120.317 → 85.926 | 21,395 → 19,453 |
| 1,820 KiB work_mem, chains | 21.409 → 20.834 | 22.980 → 22.815 | 3,186 → 3,186 |
| 1 MB work_mem, spill | 39.958 → 39.961 | 43.754 → 44.016 | 1,889 → 1,889 |

With scan filtering enabled at stride 3, target hit rates of 0%, 10%, 50% and 100% gave 6.496 → 6.182, 8.488 → 7.557, 16.466 → 13.270 and 20.564 → 14.057 ms in PostgreSQL batches. No paired fixture increased reported peak join memory or temporary blocks written.

The unchanged contiguous duplicate path was 1.31% and 1.48% slower by median paired ratio initially and up to 2.22% slower in a 51-pair repeat. Two 101-pair runs gave +0.02% and +0.61%. After concurrent benchmarking stopped the same control gave −0.63% and +0.49%. The stride-3 case won all 122 isolated pairs across two CPUs, with paired median changes of −32.20% and −32.26%.

The archive includes a separate trial deferring the capacity calculation until the old density test fails. That version can repeat the calculation on sparse input. It showed no consistent control advantage across CPUs. Its timings overlapped spatial work, including CPU contention on the second pass. The committed version computes the capacity once.

## Release and regression checks

The baseline was built from the modules at `0fa327e`, identical to `48fe389` where the feature commits start. PostgreSQL used local origin/REL_19_STABLE at `29552d60514c85a069245110f3754f21ea8be32e`. The build used GCC 14.2, ICU 76, Debian 13 and a Ryzen 9 9955HX3D. The [archive](measurements.zip) contains the 51 passing pg_vexec tests, 12 metamorphic cases and 15 passing vexec_postgis tests, representative plans, timings and paired output manifests.

All 243 PostgreSQL and 137 PostGIS 3.7.0 core outputs matched byte for byte between builds in every pair including warmups. The two PostGIS uninstall checks also ran. Existing differences from upstream expected files were unchanged on both builds, 31 and 86 in PostgreSQL auto and force, 3 and 9 in PostGIS auto and force. Both suites matched upstream in off. The PostGIS run excludes optional modules, upgrades, loader utilities, interrupts and slow tests.

Times are elapsed seconds. Percentages are medians of the paired changes, with positive values indicating slower runs. There were six measured pairs per cell after one warmup except for PostGIS off with two pairs. The second pass reversed the starting order and used fresh PostGIS servers.

| Suite | Mode | First pass | Paired change | Repeat | Paired change |
|---|---|---:|---:|---:|---:|
| PostgreSQL | auto | 4.942 → 5.013 | +0.75% | 5.045 → 5.000 | +0.01% |
| PostgreSQL | force | 5.200 → 5.173 | −0.30% | 5.208 → 5.178 | +0.05% |
| PostgreSQL | off | 5.020 → 5.004 | −1.45% | — | — |
| PostGIS | auto | 7.967 → 7.992 | −0.14% | 7.916 → 8.036 | −0.03% |
| PostGIS | force | 8.138 → 8.191 | +1.59% | 8.436 → 8.226 | −0.69% |
| PostGIS | off | 9.674 → 9.300 | −3.86% | — | — |

Two 382-query general sweeps and two nine-query spatial sweeps preserved all results and node lists. Median paired time ratios were 0.99463 and 0.99477 for general SQL, 1.00845 and 0.99810 for spatial SQL. Six general cases slower by over 1.5% in both sweeps were repeated. In isolated runs `scan_count` was about 2% slower on both CPUs at 150,000 rows, a difference of 2–3 microseconds. On fresh servers the paired median was unchanged on both CPUs. At one million rows the fresh comparisons gave +0.79% and +0.10%, with same-build controls between −1.68% and +0.48%. The trials shared a host. They cannot exclude small regressions.

## Reproduction

Use the [release build and fixture instructions](../2026-12-14-plan-check/reproduce.md#environment) with prefix p0 for the baseline and p1 for this change. PostGIS 3.7.0 core used GEOS 3.13.1 and PROJ 9.6.0. Preload vexec_postgis,vexec for the measurement servers. Set PGUSER and PGDATABASE to postgres and use the same PID namespace. Run here with the matching psql on PATH.

```sh
python3 join.py /tmp/s0 /tmp/s1 --cpu 4 --plans postgres.json > postgres.csv
python3 join.py /tmp/s0 /tmp/s1 --layout arrow --cpu 7 --reverse --plans arrow.json > arrow.csv
d=../2026-12-14-plan-check
python3 "$d"/compare_scans.py /tmp/s0 /tmp/s1 general --pairs 16 --cpu 4 --raw general4-raw.csv > general4.csv
python3 "$d"/compare_scans.py /tmp/s0 /tmp/s1 spatial --pairs 40 --cpu 4 --raw spatial4-raw.csv > spatial4.csv
python3 summarize.py
```

Repeat the sweeps on CPU 7 with `--reverse`. Use the case names from each control file with `--cases` and the query names from each repeat with `--queries`. For the first controls and repeats use CPU 7 then CPU 4 with reverse, 51 join pairs and 101 sweep pairs. In focused use CPU 4 then CPU 7 with reverse, 101 join pairs and 301 sweep pairs. In isolated use CPU 7 then CPU 4 with reverse, 61 join pairs and 301 sweep pairs. For counts use fresh c0 and c1 sockets, compare c0/c1, c0/s0 and c1/s1 in that order with 301 pairs per size. Use CPU 4 then CPU 7 with reverse. The optional deferred trial patch applies to this revision.

Use [postgres.py](../2026-12-13-duckdb-in/postgres.py) on CPUs 0–3,8,9,12–15 and [active.py](../2026-12-13-duckdb-comparisons/active.py) on CPU 11 with PostGIS postmasters on CPU 10. Run the pair counts above, then [compare.py](../2026-12-13-duckdb-in/compare.py) with `--after 1`. For the fresh pass put the candidate first, use PostgreSQL auto then force and PostGIS force then auto, with PostGIS postmasters on CPU 6. Compare the output folders with the same driver's compare function for each pair. In this pass the socket names are f0 and f1. The offline [summary](summarize.py) verifies the archive and recomputes the measured medians.
