# SpatialBench single-node plan selection

SpatialBench SF1 Q5 groups six million trips by customer and pickup month, filters groups by count, and ranks the survivors by convex-hull area. The old planner used the estimated rows after `HAVING` to price a hash aggregate and credited its bounded sort with skipping the projection that calculates the rank key. Correcting the rank credit alone repaired the zero-cost sort estimate and left the spilling plan selected. Using the pre-`HAVING` estimate for every candidate made the serial query slower. The shipped correction uses that estimate only when the cheapest native grouping reads from a Gather or Gather Merge. One intermediate build still chose the slower serial sort at the default two-worker limit. It took 6.57 s against 5.49 s for the baseline. The final build keeps the vector hash aggregate at that limit.

The catalog's SedonaDB `convex_hull_agg` entry describes computing partial hulls and merging their vertices. PostGIS 3.7.0's `ST_Collect(geometry)` in Q5 uses an internal state and has no combine function. The tested planner change lets workers prepare sorted input before PostgreSQL performs the aggregate. A separate partial hull aggregate would require its own correctness and timing study. [SedonaDB catalog implementation](https://github.com/apache/sedona-db/blob/fafee86cb611b5d309a458b031695c404e17033d/rust/sedona-geo/src/st_convexhull_agg.rs)

## Q5 results

| Allowed gather workers | Baseline median | Candidate median | Median paired change |
| ---: | ---: | ---: | ---: |
| 0 | 9,041.7 ms | 10,534.8 ms | +0.12% |
| 2 | 5,391.5 ms | 5,436.0 ms | +0.84% |
| 8 | 5,105.0 ms | 3,570.8 ms | −30.49% |

Each row uses five alternating pairs after two warmup pairs. Paired change is the median of the five candidate-to-baseline time ratios. The zero-worker timings varied substantially between pairs. Both arms used the serial VecHashJoin and VecAgg at zero and two allowed workers. At eight, the candidate launched five workers and eliminated 38,570 written temporary blocks in the representative plan.

The ordered 100-row result matched byte for byte between builds. The published SF1 result matched the customer, pickup month, rank and count for all 100 rows. The largest absolute difference in hull area was `7.28e-12`.

## Q11 join direction

When Q11 scans trips and probes the zone GiST for each trip, try the [zone-driven query](q11-directed.sql). It starts with 156,095 zones and uses the pickup and dropoff GiST indexes on the six million trips. The lateral subqueries keep those lookups parameterized by each zone. Both lookups still apply `ST_Within`, and the final join counts the same cross-zone membership pairs.

On this fixture the original materialized membership query reached a 180 s statement timeout in screening. The zone-driven query returned the published count of 176,391 and took 48.36 s median across three warm runs at 48.36, 48.36 and 71.70 s. The speedup is specific to fixtures where the planner chooses the trip-driven direction.

## Regression checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL parallel schedule wall time | +1.76% | −0.51% | +0.04% |
| PostGIS core suite wall time | +1.15% | +0.40% | −5.54% |
| PostGIS database active time | +0.37% | +0.64% | −5.01% |
| ClickBench 10M sum of query medians | | −0.39% | +0.79% |
| ClickBench with build positions swapped | | −0.17% | −0.27% |

The release figures are medians of three paired time ratios. The ClickBench figures sum the per-query medians from four pairs per build order. All 43 deterministic ClickBench answers and plan shapes matched in both enabled modes. Ten extra pairs on the slower individual queries gave median changes from −4.94% to +1.71%. The same-binary control on those queries ranged from −6.71% to +4.14%.

All 243 PostgreSQL output files matched byte for byte per mode. The 137 PostGIS core outputs also matched per mode, and both uninstall checks completed. The enabled PostGIS modes showed the same expected-output differences on both builds. The pg_vexec installcheck passed 52 tests and 12 metamorphic cases, and the PostGIS pack passed 16 tests. The release timing runs preceded the defensive null check in the committed build. A separate run confirmed the same PostgreSQL and PostGIS outputs on the committed binary. Q5 and ClickBench timings use the committed binary.

The [measurement archive](measurements.zip) contains the raw timings, representative plans, result hashes, regression output manifests and the timing driver. Extract it and run `python3 summarize.py` to calculate the paired results.

## Reproduction

The input is the Apache Sedona v0.1.0 SF1 heap fixture from the [previous SpatialBench study](../2026-12-15-spatialbench-jackpine/README.md#reproduction). The six million trip rows and the customer, zone and building tables were shared logically across both arms. Both read private copies made from the same PostgreSQL backup. The baseline is pg_vexec `48603c3`. PostgreSQL is `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, with PostGIS 3.7.0, GEOS 3.13.1 and PROJ 9.6.0.

Extract the measurement archive. With the two warmed heaps on private sockets, run `PGOPTIONS="-c work_mem=128MB" WORKERS=8 PSQL=/path/to/psql python3 measure.py 5 /path/to/baseline-socket /path/to/candidate-socket q5` from the archive’s `queries` directory. Repeat with `WORKERS=0` and `WORKERS=2`. The driver sets UTC, disables JIT, uses `vexec.mode=auto`, captures the ordered answers and alternates the build order within each pair. The `pair` values below zero are warmups. Times come from `EXPLAIN (ANALYZE, TIMING OFF, BUFFERS, FORMAT JSON)`. The Q11 run used both trip GiST indexes from the fixture setup, the same work memory, eight allowed gather workers and a 180 s statement timeout.

The [PostgreSQL schedule driver](../2026-12-13-duckdb-in/postgres.py) and [PostGIS active-time driver](../2026-12-13-duckdb-comparisons/active.py) run the matching release sources. ClickBench uses the [existing 10M Parquet fixture](../2026-12-14-clickbench-parquet/README.md#reproduction), Arrow batches and 16 workers. The timing runs use the original ClickBench queries. Separate answer checks add deterministic tie breakers to queries with ties at their limit.
