# SpatialBench Q12 bounds and Jackpine street lookups

On single-node SpatialBench Q12, run the [cell-bounded query](q12-cell-bounds.sql) when its input uses the benchmark’s planar WGS84 pickup points and building footprints. It counts six million pickups in 1,965 occupied 4-degree cells, performs one five-neighbor GiST search per cell center, and uses the bounds to keep four cells. The pickup GiST retrieves 455 rows for exact nearest-building searches. The previous indexed query performs six million searches. The two queries returned identical ordered top-100 results. [Apache SpatialBench Q12](https://sedona.apache.org/spatialbench/queries/#q12-rank-trip-pickups-by-average-distance-to-their-five-nearest-buildings-knn-join)

Let the score of a point be its mean distance to its five nearest buildings. Distance to any footprint changes by at most the displacement of the point. The score is the minimum of the mean distances over all sets of five buildings, so it has the same bound. A cell center is at most four degrees from each of its pickups by the Manhattan bound, which conservatively bounds planar Euclidean displacement. The query weights each center’s lower bound by its cell’s pickup count to obtain a lower bound on the 100th score. It keeps cells whose upper bound reaches that threshold, including equality. The original distance and trip-key ordering selects the final results. The pickup index’s closed envelopes can touch, so the integer cell check assigns boundary points once.

The local catalog’s `sedona-db.knn` and `sedona-db.knn_ties` describe bounds, exact distance refinement, and tie handling. Here the bounds apply to the outer top-100 ranking, and the existing GiST scans do the exact local searches. At a single full-scale screen, 1-degree cells required 28,905 center searches and 201 pickup searches in 1.94 s. Four-degree cells reduced the center searches enough to run in about 0.94 s. Sixteen-degree cells ran in 0.90 s on that screen and refined 2,078 pickups. The checked-in query uses four degrees to keep the refinement workload smaller. [SedonaDB spatial join source at the catalog revision](https://github.com/apache/sedona-db/tree/fafee86cb611b5d309a458b031695c404e17033d/rust/sedona-spatial-join)

For Jackpine street reverse geocoding, use the street geometry `<->` search point to order GiST results. Keep the road flag, exact window intersection and strict `ST_Distance < 0.1` predicate in the lookup. The plan retrieves the nearest qualifying road and returns its exact distance. The feature ID supplies a deterministic order for equal distances. The smaller Jackpine city lookup already used nearest-neighbor ordering in the first study. [Street query](knn-jackpine-street.sql) · [PostGIS geometry distance operator](https://postgis.net/docs/manual-3.7/en/geometry_distance_knn.html)

| Case | Baseline | Candidate |
|---|---:|---:|
| SpatialBench Q12, six million pickups | 190.0 s | 0.936 s |
| SpatialBench Q12, 100,000 pickups | 3.197 s | 3.203 s |
| Jackpine street, 200 centered Austin windows | 184.61 ms | 8.27 ms |
| Jackpine street, 200 offset windows | 158.65 ms | 8.04 ms |

The full Q12 baseline was retimed on the current branch and the candidate was measured five times around it. The earlier full baseline took 222.5 s. The 100,000-pickup sample uses every trip whose key is divisible by 60. The paired sample and street trials discard two warmup pairs. The sample retained all 1,908 occupied cells and performed 100,000 pickup searches in both arms. Keep the plain indexed query when the cell bounds retain most pickups. Both Jackpine series returned the same selected roads and distances.

For the final bounded Q12 query, `auto` used VecAgg for cell counts and took 965 ms, down from 1,258 ms in `off` over five measured pairs.

A separate Q5 test moved the repeat-customer filter ahead of collecting geometries. It returned the same results and increased paired execution time by 24% on SF1. The second trip scan and join outweighed the geometry work it avoided.

## Regression checks

These two changes are opt-in SQL. The test arms used identical pg_vexec, Parquet, and PostGIS pack binaries. The current build passed all 52 pg_vexec tests, 12 metamorphic cases, and 16 PostGIS pack tests.

The PostgreSQL parallel schedule checked all 243 outputs in each arm and mode. One auto-mode warmup ordered equal rows differently after CLUSTER in three `ORDER BY ctid` result blocks in `tuplesort.out`. The rows in those blocks matched as multisets. All other captures, including the reversed-order auto repeat, matched byte for byte. The first PostgreSQL median paired timings changed by −0.59% in off, −1.41% in auto, and −0.94% in force. The reversed auto repeat changed by +2.13%.

PostGIS matched all 137 core output files and completed both uninstall checks. The first auto series showed a +5.22% median paired wall-time change. In the reversed auto repeat, wall time changed by +0.41% and database active time by −0.70%. The first off and force comparisons changed by +0.12% and +0.65% in wall time. All 43 ClickBench plan signatures matched on the exact 10M Parquet input. The sum of the per-query medians changed from 2,788 to 2,814 ms across five pairs.

## Reproduce the comparison

The engine build uses pg_vexec `6819c9f`, PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, and PostGIS 3.7.0. Use the [loaded data and isolated-server setup](README.md#reproduction) from the first study. Both Q12 arms share the GiST indexes on `building(b_boundary)` and `trip(t_pickuploc)`. Both Jackpine arms share the GiST on `edges_merge(geom)`. The full and sampled runs used warm heap reads, `vexec.mode=auto`, `work_mem=128MB`, JIT disabled, and zero parallel gather workers.

Run `q12-full-baseline-plan.sql` and `q12-full-candidate-plan.sql` against the loaded database to capture server execution times. The sample setup and pair driver are recorded in `full-q12.sh` and the preceding study’s archive. The [follow-up archive](follow-up-measurements.zip) includes the measured SQL, raw PostgreSQL timings, captured JSON plans, regression comparison manifests, and the exact full Q12 result. Run `python3 followup-summary.py` in the extracted directory. The verified cases include pickups on negative and positive cell boundaries, ties at the cutoff, fewer than five buildings, fewer than 100 pickups, and empty inputs.
