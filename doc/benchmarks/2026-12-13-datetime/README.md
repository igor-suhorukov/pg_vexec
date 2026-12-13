# Faster pg_vexec calendar and clock fields on REL_19_STABLE

On one million rows, grouping by `extract(week FROM t)` fell from
49.965 to 36.222 ms. Grouping by month fell from 36.237 to 31.523 ms
and grouping by hour from 35.849 to 30.722 ms. These are median execution
times from 21 pairs against `d175626`, with all five changes through
`2806ce0` enabled. Look for a vector scan and vector aggregate in EXPLAIN.
Existing SQL and planner settings work unchanged. The timestamp kernels
cover timestamps without time zone and the existing UTC-only subset of
timestamptz operations. Other time zones keep their existing behavior.

All timings compare pg_vexec revisions on PostgreSQL 19.0.

## Each commit against its parent

Times are median server execution milliseconds for 200,000 rows.
The Arrow repeat also reverses the socket order and changes mode and CPU.
Both columns below put the parent first. See the run and query columns in
[measurements.csv](measurements.csv), including runs suffixed `rev`.

| Commit | Run | Query | Pairs | PostgreSQL auto | Arrow force |
|---|---|---|---:|---:|---:|
| `64c0614` | cal2 | d_year | 31 | 2.299 → 1.436 | 2.585 → 1.694 |
| | cal2 | d_doy | 31 | 2.599 → 1.368 | 2.868 → 1.604 |
| | cal2 | by_month | 31 | 5.517 → 4.666 | 5.971 → 5.081 |
| `0157c94` | iso | d_week | 31 | 3.817 → 1.629 | 4.137 → 1.877 |
| | iso | t_isoyear | 31 | 4.221 → 1.726 | 4.591 → 2.022 |
| | iso | by_week | 31 | 7.707 → 5.388 | 8.274 → 5.857 |
| `c471d56` | shift | t_minute | 35 | 1.931 → 0.991 | 2.252 → 1.282 |
| | shift | t_second | 35 | 1.870 → 1.085 | 2.183 → 1.354 |
| | signed7 | recent_minute | 31 | 1.191 → 0.912 | 1.506 → 1.211 |
| `1c4d3bb` | epoch12s | recent_num_epoch | 31 | 0.816 → 0.795 | 1.117 → 1.094 |
| | epoch12s | old_num_epoch | 31 | 0.820 → 0.797 | 1.109 → 1.085 |
| `2806ce0` | weekday13 | t_isodow | 35 | 1.518 → 1.093 | 1.828 → 1.383 |
| | weekday13 | weekday | 35 | 2.353 → 1.947 | 2.697 → 2.271 |

### What the experiments changed

* **Calendar fields.** The Gregorian calendar repeats every 400 years.
  One cycle covers PostgreSQL's entire date range through modular
  arithmetic. Offsets for 401 January boundaries and
  common and leap month/day tables use 3,068 bytes before alignment per
  backend. They initialize on first calendar binding. Dividing the day
  in a cycle by 365 gives the year or one year too many. One comparison
  corrects it. The first prototype (`cal1`, s1) slowed date weekday by
  5.2%. Keeping the weekday test in a separate inline wrapper (`cal2`,
  s2) brought it back to 1.093 ms against 1.099 ms.
* **ISO fields.** The Thursday of each week determines its ISO year.
  Dividing that Thursday's zero-based day of year by seven gives the
  zero-based week. This saves a round trip through year, month and day
  and repeated conversions of January dates.
* **Clock fields.** pg_vexec counts microseconds from Julian day zero
  using unsigned arithmetic. Every finite timestamp fits,
  and the required unit divides the day. A signed remainder with a
  conditional correction (`clock`, s5) saved only 5.1% on mixed-sign
  seconds. A bit mask (`mask`, s6) improved that but cost 7.1% against
  s5 on recent seconds. The unsigned version saved 42.0% on mixed
  seconds and 13.2% on recent seconds against s3. Floating-point seconds
  and milliseconds still use PostgreSQL's order of operations.
* **Unix epoch.** pg_vexec now binds a separate epoch function and
  chooses numeric or floating output once per batch.
  The first split (`epochs`, s10) left the result type test inside the
  loop and raised recent numeric epoch time by 0.1%.
  Choosing once (`epoch12s`, s12) saved 2.6%. Large numeric results still
  fall back to PostgreSQL. The split also isolates this operation from
  changes to the weekday code.
* **Weekdays.** Julian day zero is Monday. Adding one before taking
  the remainder modulo seven gives Sunday zero. Adding one after the
  remainder gives ISO Sunday seven. The early trial (`dow`,
  s4) helped weekdays but added 3–4% to clock fields. After the clock
  change, three weekday variants (`weekday`, `dow9`, `dow11`) increased
  timestamp epoch time by 7.5–8.5%. With the epoch split in place, the
  same two direct expressions saved 28.0% on ISO weekday and 1.1% on
  epoch in the parent comparison.

## Combined query controls

The [driver](../2026-12-12-expressions-and-aggregates/paired.py)
compares results and node names, warms up three pairs, alternates
execution order on one pinned CPU and collects EXPLAIN ANALYZE execution
time with node timing disabled. JIT and parallel query were off. CSV
times follow socket order, so on reverse runs a negative reduction
usually favors the candidate. The [summary](summarize.py) corrects the
direction before taking the median of the candidate/baseline ratios.

| Workload | Rows | Pairs | Baseline first | Candidate first |
|---|---:|---:|---:|---:|
| 63 temporal queries and controls | 200,000 | 41 | 0.6081 | 0.6491 |
| 36 recent, old and exact-minute queries | 200,000 | 31 | 0.8017 | 0.8345 |
| 382 general controls, both auto | 150,000 | 27 | 0.9980 | 0.9961 |
| 9 spatial queries | 150,000 | 71 | 0.9988 | 0.9948 |

In [bench.py](bench.py), `d` and `t` sample dates and timestamps within
about 200 years of the PostgreSQL epoch. `wide` samples the finite date
range, `seq` covers a cycle in order, `nt` includes NULLs and `z` holds UTC
timestamptz values. [clock.py](clock.py) separates timestamps with
predictable signs from those in the mixed sample.

The initial 13-pair `self` run compared two sessions on the same build.
The `million` run repeated 14 queries in PostgreSQL auto. The combined
runs shared the machine with release and correctness checks. Absolute
timings vary with machine load. Planning, data generation and one-time
initialization costs are outside the warm execution timings.

Only `series_down` was over 1.5% slower in both general sweeps. It took
0.075 → 0.081 ms and 0.075 → 0.085 ms. The 101-pair repeats gave
0.084 → 0.079 ms and 0.083 → 0.083 ms. With one million rows and
151 pairs the results were 0.512 → 0.513 and 0.516 → 0.515 ms.

For spatial queries, another 81 pairs with reversed build order gave
ratios of 1.0040 in auto and 1.0011 in Arrow force. One query deserves
a separate check. `sum(ST_Area(g)),sum(ST_NPoints(g))` on 150,000
envelopes repeatedly ran about 2–3% slower on the original pair of
servers. On CPU 10, the two auto comparisons took 77.716 → 79.852 ms
and 77.171 → 78.908 ms. The plan used the PostGIS pack and decoded each
geometry once. It did not execute any changed datetime function.

To separate the build from the server instance, I initialized four more
clusters with the same configuration, two per build. The following are
61-pair auto runs on CPU 4. Numbers in socket names identify the build.
In these measurements the slowdown followed the original server pair.
The comparison between two instances of the final build also varied
by 3%. I cannot rule out a small spatial slowdown on other machines.

| First server | Second server | First, ms | Second, ms |
|---|---|---:|---:|
| x0 | x13 | 78.624 | 78.798 |
| y13 | y0 | 76.549 | 76.455 |
| x13 | y13 | 75.867 | 78.117 |
| x0 | y0 | 75.802 | 75.959 |
| x0 | y13 | 75.733 | 75.886 |
| x13 | y0 | 71.578 | 71.793 |
| s0 | s13 | 71.711 | 73.305 |

## Release suites

Each sample is a full run. Round zero warmed both installations and
is excluded. The middle half is the inclusive interquartile range of
paired changes. Positive means slower. Median times by build and the
median of within-pair ratios are different statistics.

| Suite | Mode | Pairs | Before, s | After, s | Paired change | Middle half |
|---|---|---:|---:|---:|---:|---:|
| PostgreSQL | auto | 16 | 4.805 | 4.740 | +0.17% | −0.59% to +1.10% |
| PostgreSQL | force | 16 | 5.040 | 4.984 | +0.05% | −0.95% to +1.90% |
| PostgreSQL | off | 8 | 4.730 | 4.819 | +0.42% | −0.36% to +1.00% |
| PostGIS | auto | 8 | 7.682 | 7.757 | −0.99% | −2.30% to +2.18% |
| PostGIS | force | 8 | 8.079 | 8.041 | +0.58% | −0.12% to +1.73% |
| PostGIS | off | 1 | 8.452 | 8.575 | +1.45% | — |

The [first PostgreSQL pass](pg13.csv) had paired changes of +0.54%
in auto and +1.09% in force. [Reversing the starting order](pgrepeat.csv)
gave −0.70% and −0.75%. The PostGIS runs in [auto](auto13.csv),
[force](force13.csv) and [off](off13.csv) include the client,
database creation, uninstall checks and cleanup. One force pair
was 19.64% slower. The single off pair is a correctness control.

### PostGIS repeats

I used fresh instances and the [active time driver](../2026-12-13-duckdb-comparisons/active.py)
to measure time in the test database, including DDL and planning.
This runs the uninstall checks and delays the database drop until
after the statistics query. Its wall times exclude the statistics query
and final drop. The first repeat shared the machine with other checks.
The second reversed the starting order and ran without other benchmarks.

| Run | Pairs | Wall change | Active change | Middle half of active changes |
|---|---:|---:|---:|---:|
| [Auto, shared](activeauto.csv) | 6 | +0.50% | +0.46% | +0.27% to +1.00% |
| [Auto, quiet](quietauto.csv) | 6 | −0.22% | −0.24% | −0.42% to +0.09% |
| Auto, pooled | 12 | +0.28% | +0.21% | −0.20% to +0.47% |
| [Force, shared](activeforce.csv) | 6 | +0.44% | +0.43% | −0.25% to +1.11% |
| [Force, quiet](quietforce.csv) | 6 | −0.09% | −0.18% | −0.24% to −0.12% |
| Force, pooled | 12 | −0.03% | −0.14% | −0.30% to +0.38% |

Neither release suite showed a slowdown that persisted across the
repeats in the enabled modes. The spread of the measurements leaves
small regressions possible.

## Correctness and scope

* [Test logs](tests.txt) cover 50 pg_vexec tests, 12 metamorphic cases,
  14 vexec_postgis pack tests and 243 PostgreSQL tests in each of
  installed, off and explain modes. All passed. The clean PGXS build and
  timed library had identical executable text. The pack used the two
  empty version update scripts described in
  [pack.sh](../../../modules/vexec_postgis/test/pack.sh).
* [check.py](check.py) ran 80 ordered comparisons against the native
  executor with 1,024 and 4,096 row batches, PostgreSQL and Arrow formats.
  It required a vector scan with kernel steps and no fallback steps in
  the plan. Inputs included every day of a 400-year cycle, the date
  limits, BC dates, infinities, NULLs and sparse selections. The existing
  date and text driver passed another 266 comparisons.
* The [output checks](outputs13.csv) covered all 243 PostgreSQL and
  137 PostGIS files on every pair, including warmups. Every baseline
  and candidate pair matched byte for byte. The repeat PostgreSQL
  driver also compared the actual bytes. PostgreSQL differed from its
  upstream expected files on the same 31 tests in auto and 86 in force
  on both versions. Both builds had 3 PostGIS differences in auto
  and 9 in force. Replacing only the vector sequential and bitmap heap
  scan names with their native forms made PostGIS match off.
* The separate differential runner exited nonzero at seed 191213 on
  both builds. Against off, PostgreSQL, Arrow and randomized layouts
  each showed the same eight differences on both revisions, listed in
  the log. The baseline also recorded one connection termination
  (SQLSTATE 57P01) for tablespace in its off run. Within each layout,
  the 243 PostgreSQL output files were identical across builds. Both
  pg_vexec differential tests matched off for every layout.
* PostGIS 3.7.0 ran its configured core SQL files and two uninstall
  checks. This excludes raster, topology, SFCGAL, protobuf, interrupts,
  loader/dumper, upgrades and slow tests.

## Reproduction

The machine was an AMD Ryzen 9 9955HX3D with GCC 14.2. Use PostgreSQL
`origin/REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`
with ICU 76, libxml2, LZ4 and Zstd, without readline or assertions.
Build its regression directory and contrib/dblink. Use the [PostGIS
3.7.0 core build options](../2026-12-12-osm-refinement/README.md#reproduction)
with GEOS 3.13.1 and PROJ 9.6.0. The archive had SHA256
`c22525edf5d3c838469430f7b74afcbca94c881472915692f127e8491365facd`.

Use separate installation prefixes p0, p2, p3, p7, p12 and p13 for
`d175626`, `64c0614`, `0157c94`, `c471d56`, `1c4d3bb` and `2806ce0`.
Use the same PostgreSQL executable and build pg_vexec via
[build.sh](../../../test/vexec/build.sh) with the matching PG_CONFIG,
VEXEC_SRC and VEXEC_BUILD. Skip vexec_flight and vexec_parquet. For
each prefix start an independent disposable cluster with a private
socket s0, s2 and so on. Use C locale, UTF8, 256 MB shared_buffers,
384 MB temp_buffers, autovacuum and fsync off, checkpoint_timeout 1h,
max_wal_size 4GB and max_parallel_workers_per_gather zero. Preload
`vexec_postgis,vexec` and create vexec, postgis and vexec_postgis.

Run from this directory with the matching psql on PATH and permission
to set CPU affinity for the backends. These commands rerun the full
temporal query sets. The original parent runs sometimes selected a
subset using `--queries`. Filter the CSV by run to see the exact list.

```sh
export PGUSER=postgres PGDATABASE=postgres
compare_queries() {
    python3 "$1" /tmp/s"$2" /tmp/s"$3" --rows 200000 --cpu 4 --pairs "$4" --modes auto
    python3 "$1" /tmp/s"$3" /tmp/s"$2" --rows 200000 --cpu 7 --pairs "$4" --modes force --layout arrow
}
compare_queries bench.py 0 2 31
compare_queries bench.py 2 3 31
compare_queries bench.py 3 7 35
compare_queries clock.py 3 7 31
compare_queries bench.py 7 12 27
compare_queries clock.py 7 12 31
compare_queries bench.py 12 13 35
compare_queries bench.py 0 13 41
compare_queries clock.py 0 13 31
python3 bench.py /tmp/s0 /tmp/s13 --cpu 4 --rows 1000000 --pairs 21 --modes auto \
    --queries d_year t_year d_week t_week d_doy t_doy t_hour t_minute t_second t_epoch weekday by_month by_week by_hour
python3 check.py /tmp/s13
python3 ../2026-12-12-datetime-and-text/check.py /tmp/s13
g=../2026-12-12-aggregate-kernels/bench.py
prev=../2026-12-13-duckdb-in
python3 "$g" /tmp/s0 /tmp/s13 --cpu 4 --pairs 27 --modes auto
python3 "$g" /tmp/s13 /tmp/s0 --cpu 7 --pairs 27 --modes auto
python3 "$prev/spatial.py" /tmp/s0 /tmp/s13 --cpu 4 --pairs 71 --modes auto
python3 "$prev/spatial.py" /tmp/s13 /tmp/s0 --cpu 7 --pairs 71 --modes force --layout arrow
python3 summarize.py
```

For the release tests, set PG_REGRESS_SUITE to the built
`src/test/regress` and gis to the configured PostGIS source tree.
Use separate socket directories r0 and r13 with postmasters pinned
to CPU 10, then fresh j0 and j13 on CPU 5. The first drivers print
their output directories on stderr. Set pgdir, offdir, autodir and
forcedir to those paths for the byte comparison. PostgreSQL and
PostGIS ran on disjoint cores but shared the machine.

```sh
taskset -c 0-3,8,9,12-15 python3 "$prev/postgres.py" "$PG_REGRESS_SUITE" /tmp/p0 /tmp/p13 --pairs 8
taskset -c 0-3,8,9,12-15 python3 recheck.py "$PG_REGRESS_SUITE" /tmp/p13 /tmp/p0 --pairs 8
for mode in auto force off; do
    pairs=8
    if [ "$mode" = off ]; then pairs=1; fi
    taskset -c 11 python3 ../2026-12-12-osm-refinement/postgis.py "$gis" /tmp/r0 /tmp/r13 --mode "$mode" --pairs "$pairs"
done
python3 "$prev/compare.py" "$pgdir" "$offdir" "$autodir" "$forcedir" --after 13
for mode in force auto; do
    taskset -c 6 python3 ../2026-12-13-duckdb-comparisons/active.py "$gis" /tmp/j13 /tmp/j0 --mode "$mode" --pairs 6
done
```

For the quiet run, repeat the last loop in order auto, force, with
`/tmp/j0 /tmp/j13` on an otherwise idle host. To reproduce the spatial
follow-up, run the same spatial driver with the socket pairs in the
table and `--cpu 4 --pairs 61 --modes auto --queries metrics modulo short`.
The measurements file combines driver CSVs, adding the run name at the
start of each row.
