# Heap Q5 on one PostgreSQL server

SpatialBench SF1 Q5 groups six million trips by customer and pickup month,
filters by count, and ranks the surviving groups by convex-hull area. On
this heap fixture, the cheapest native grouping reads a projection over a
merge join whose outer input is a Gather Merge. The preceding pg_vexec
costing change already considered a Gather at the aggregate input. Following
the order-preserving projection and merge join lets the planner price the
pre-HAVING groups against the native plan that uses the workers to sort.

| Query and worker ceiling | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Q5, eight gather workers | 5,560.081 ms | 3,628.963 ms | −34.19% |
| Q5, two gather workers | 5,191.201 ms | 5,149.673 ms | +0.88% |
| Q7, eight gather workers | 198.955 ms | 199.813 ms | +0.13% |

The eight-worker results use seven alternating pairs after two warmup pairs.
The two-worker result uses five pairs. The baseline wrote 36,286 temporary
blocks in the representative eight-worker plan. The candidate launched eight
workers and wrote zero temporary blocks. The zero- and two-worker plans
matched between builds. All 100 Q5 result rows matched between builds and
matched the published SF1 result after normalizing timestamps and floating
point presentation.

## Reproduction

The baseline is `9052962`. Both arms use PostgreSQL 19 at
`29552d60514c85a069245110f3754f21ea8be32e` on `REL_19_STABLE` and PostGIS
3.7.0 with GEOS 3.13.1 and PROJ 9.6.0. The two databases are copies of the
same [SF1 heap fixture](../2026-12-15-spatialbench-off-auto/measurements.zip).
The benchmark used `work_mem=128MB`, UTC, JIT disabled, and
`vexec.mode=auto`. After extracting the archive, run the driver from
`spatial` with the local PostgreSQL binaries and sockets. The timing is
reported by `EXPLAIN (ANALYZE, TIMING OFF, BUFFERS, FORMAT JSON)`.

```sh
PGOPTIONS="-c search_path=rowstore,public -c work_mem=128MB" \
  PGDATABASE=postgres WORKERS=8 PSQL=/path/to/psql \
  python3 measure.py 7 /path/to/baseline/socket /path/to/candidate/socket q5 q7
```

## Release and ClickBench checks

| Paired timing guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 parallel schedule | −1.57% | −2.45% | +1.01% |
| PostGIS 3.7.0 core, first series | +3.48% | −0.01% | +6.80% |
| PostGIS 3.7.0 core, build order reversed | +0.84% | +3.82% | +5.44% |
| PostGIS 3.7.0 core, idle-CPU repeat | | | −1.28% |
| PostGIS 3.7.0 core, same-binary idle-CPU control | | | −1.00% |
| ClickBench 10M, sum of query medians | | +0.45% | −0.06% |
| ClickBench 10M, build order reversed | | +0.01% | +1.55% |

All 243 PostgreSQL regression output files matched between builds per mode.
The same 137 PostGIS core outputs matched in all modes and both uninstall
checks completed in each arm. The 52 pg_vexec installchecks, 12 metamorphic
cases, and 16 PostGIS pack installchecks passed. The slower PostGIS
`force` timings in the initial sets ran alongside other benchmarks. The
idle-CPU repeat and same-binary control each used four alternating pairs.

For ClickBench all 43 plans and deterministic answers matched in `auto`
and `force`. The benchmark used the single-node 10M Parquet fixture with
16 workers. Per-query timing repeats, same-binary controls, and quiet repetitions with
build positions swapped are included with the suite totals. ClickBench Q11
in `auto` remained 0.34–1.22 ms slower in the two quiet series. Its plan
matched, and it has no `HAVING` clause to enter the changed pricing path.
[ClickBench fixture and harness](../2026-12-14-clickbench-parquet/README.md#reproduction)

The [measurement archive](q5-merge-gather-measurements.zip) contains the
paired timings, plan files, answer hashes, and timing guards. Extract it
and run `python3 report.py .` to compute the comparisons.
