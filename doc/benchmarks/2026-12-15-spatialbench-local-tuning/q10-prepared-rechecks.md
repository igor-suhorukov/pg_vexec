# Reuse the prepared polygon in SpatialBench Q10

Q10 computes pickup statistics for every zone, including zones without
matching trips. The PostgreSQL plan uses a parallel left nested loop with
156,095 parameterized pickup GiST scans. It uses each polygon's bounding
box for candidate selection and evaluates `ST_Within` on roughly seven
million point candidates. SedonaDB's measured GeoParquet plan took
1.307 s using a spatial left join over a packed R-tree. The PostgreSQL
experiments showed that taking the exact geometry work out of repeated
fmgr calls had a larger effect than changing the access path.
[SedonaDB spatial index source](https://github.com/apache/sedona-db/blob/apache-sedona-db-0.5.0/rust/sedona-spatial-join/src/index/default_spatial_index_builder.rs)

| Screening variant | Heap | GeoParquet |
| --- | ---: | ---: |
| Original native GiST recheck | 5.425 s | 8.214 s |
| Parameterized bitmap heap scan | 5.357 s | 8.407 s |
| Lateral aggregate | 18.547 s | 30.858 s |
| Bounding-box predicate only | 1.146 s | 1.077 s |
| Prepared predicate prototype, exact | 2.395 s | 2.461 s |

The bounding-box row is a diagnostic with different containment semantics.
The exact prototype returned byte-identical Q10 answers. The screening
arms used one `EXPLAIN ANALYZE` observation after an answer execution
in each exact arm. All exact screening answers matched the reference
after normalization. The bounding-box arm ran after the other arms had
warmed the data.

The production path extends the existing `IndexRuntimeKeyReuse` executor
for a parameterized GiST scan on one PostgreSQL server. It matches a
pack-certified exact predicate to its runtime polygon parameter. It
evaluates the first candidate through the original function and prepares
the polygon within the work memory budget if a second candidate arrives.
The index lookup, visibility
checks, left-join behavior, and original fmgr evaluator for undecided
pairs stay in PostgreSQL's existing path. Prepared state is discarded on
rescan. The PostGIS pack certifies `ST_Within` rechecks of a typed point
against a geometry column with the same known SRID. The regression
fixture checks repeated zone IDs, polygon boundaries, holes, a line
geometry fallback, empty and NULL geometries, and unmatched zones.
[PostGIS 3.7.0 containment source](https://github.com/postgis/postgis/blob/3.7.0/postgis/lwgeom_geos_predicates.c)

## Final comparison

| SF1 Q10 input | Baseline median | Candidate median | Median paired time change |
| --- | ---: | ---: | ---: |
| Heap | 5.508 s | 2.459 s | −55.67% |
| GeoParquet | 8.637 s | 2.500 s | −70.89% |

Five pairs alternated build order after an answer warmup for each
storage layout and build. Timings are server execution times from
`EXPLAIN ANALYZE` with node timing disabled. Both builds used the
original Q10 SQL and the same GiST index. All four 100-row answer
files matched byte for byte and agreed with the published SF1 answer.
The candidate plans report prepared rechecks. Q11's separate
collateral check returned 176,391 in both layouts and took 6.739 s on
heap and 7.034 s on GeoParquet.

The complete SF1 rerun matched all 48 query and configuration answers.
The [README benchmark table](../../../README.md#benchmark-totals) reports
the `off` and `auto` totals from that run.

The same path also ran for Q11. A separate collateral check took
6.739 s on heap and 7.034 s on GeoParquet and returned the
published count of 176,391 in both layouts.

## Regression checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 schedule wall time | +0.54% | −0.66% | −0.91% |
| PostGIS 3.7.0 wall time | −0.17% | −5.04% | +0.23% |
| PostGIS 3.7.0 database active time | −0.19% | −4.41% | +0.05% |
| ClickBench 10M sum of query medians | | +0.60% | −0.65% |

All 243 PostgreSQL regression outputs and 137 PostGIS core outputs
matched their baseline builds in each mode. Both PostGIS uninstall
checks completed on each run. The candidate passed 52 pg_vexec
installchecks, 12 metamorphic checks, and 16 PostGIS pack installchecks,
including the prepared recheck fixture.

All 43 ClickBench query plans and answer checks matched in `auto` and
`force`. Each query had five timed pairs after one warmup. Separate
answer checks used tie-breakers when the original LIMIT allowed tied
rows. The timed SQL was the original suite.

## Reproduction

The [measurement archive](q10-prepared-rechecks-measurements.zip) contains
the unchanged Q10 SQL, diagnostic SQL and plans, five paired plans per
layout, the full SF1 rerun, and regression manifests. Extract it and
run `python3 report.py .` to recompute the paired summary. Run
`python3 verify-fixture.py full /path/to/spatialbench/benchmark/answers/sf1`
to recheck the full suite and regenerate the README totals.

The baseline is `cf5873b`, built against PostgreSQL `REL_19_STABLE`
at `29552d60514c85a069245110f3754f21ea8be32e` and PostGIS 3.7.0.
Both builds ran on CPUs 0–15 of the same Ryzen 9 9955HX3D system.
The engine and PostGIS pack libraries were switched on the same private
cluster between arms. Both builds inherited the same server settings.
The original Parquet files and indexed heap inputs are described in the
[SF1 fixture archive](../2026-12-15-spatialbench-off-auto/measurements-current.zip).
The guards use the same [ClickBench 10M setup](../2026-12-14-clickbench-parquet/README.md#reproduction)
as the Q11 experiment.
