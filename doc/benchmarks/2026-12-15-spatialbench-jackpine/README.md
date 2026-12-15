# Single-node SpatialBench and Jackpine

The follow-up measures [cell-bounded Q12 and GiST street reverse geocoding](follow-up.md) on the same data.
The [indexed Q7 ranking and Jackpine disjoint count](indexed-queries.md) add two single-node query optimizations.

Use a GiST nearest-neighbor scan when the query needs only a few neighbors. On the official SpatialBench scale-factor-1 input, Q12's full distance sort took 4,783 ms for 1,000 sampled pickups. The indexed search took 31.6 ms and returned the same ordered top 100. The indexed full run took 222.5 s across six million pickups. All 100 trip IDs matched Apache's published answer and the largest absolute distance difference was 1.42 × 10⁻¹⁴. The equivalent Jackpine city lookup ran 200 searches in 3.38 ms, down from 100.6 ms. The PostgreSQL queries use the geometry distance operator `<->` to request index ordering and calculate `ST_Distance` for the selected rows. The indexed input must use matching SRIDs and planar distance. [SpatialBench SQL](knn-spatialbench.sql) · [Jackpine SQL](knn-jackpine.sql)

Use a B-tree to select the ordered input before the spatial join. In Q4, PostgreSQL read 1,000 trips in tip order through the B-tree, then performed 1,000 lookups through the existing GiST on zones. Jackpine's longest-line query read one entry from a 2.55 MiB expression index. The measured B-tree builds took 3.17 s for the trip index and 135 ms for the road index. PostgreSQL maintains both indexes on writes. [SpatialBench SQL](top-n-spatialbench.sql) · [Jackpine SQL](top-n-jackpine.sql)

For Q7 on a changing trip table, compute the distance between its two nonempty, finite XY points directly. The six million SF1 rows all produced the same binary distance as the length of the constructed two-point line. For repeated reads from a batch-loaded table, materialize the benchmark's exact segment length and refresh when publishing a new trip snapshot. Building the view took 2.83 s and materialized 299 MiB. [Live SQL](q7-distance.sql) · [Materialized SQL](q7-materialized.sql)

The PostGIS pack's XY length kernel speeds up the original Jackpine aggregate without a schema change. It reads the serialized line coordinates and preserves the segment order within each line and member order within each MultiLineString. PostGIS evaluates other dimensions and types and handles nonfinite results. The query returned bit-identical individual lengths for all 117,705 edges. Comparing whole-table floating aggregates across the native and vector scan showed a last-digit difference, so the aggregate answer check compares to ten decimal places.

| Query | Baseline median | Candidate median | Paired time change |
|---|---:|---:|---:|
| SpatialBench Q12, 1,000 pickups × 20,000 buildings | 4,783 ms | 31.6 ms | −99.35% |
| Jackpine reverse geocoding, 200 city lookups | 100.6 ms | 3.38 ms | −96.66% |
| SpatialBench Q4, indexed top 1,000 | 509.8 ms | 161.9 ms | −65.10% |
| Jackpine longest line, expression index | 84.4 ms | 0.023 ms | −99.97% |
| SpatialBench Q7, direct point distance | 1,672 ms | 1,325 ms | −20.90% |
| SpatialBench Q7, materialized route projection | 1,674 ms | 478 ms | −71.40% |
| Jackpine total length, XY kernel in auto | 22.29 ms | 18.37 ms | −23.46% |
| Jackpine longest line, XY kernel in auto | 34.91 ms | 32.84 ms | −7.44% |

The deltas are medians of candidate-to-baseline time ratios within each pair. The paired runs used five to nine trials after two warmups. The Jackpine index and kernel rows are independent comparisons with their own baseline series. The Jackpine index series overlapped other work. The plan shows that it avoids the full road scan and top-N sort.

Keep the existing radius filter and sort on SpatialBench Q1. With the pickup GiST already in place, adding nearest-neighbor ordering increased the median from 0.088 to 0.134 ms. For Q2 the pickup GiST and indexed county lookup took 2.27 ms, while subdividing the county inside the query took 85.4 ms after subdivision and duplicate removal. Both candidates returned the reference answer. Existing GiST plans for Q6, Q8, and Q9 were within 1.5% of native PostgreSQL in the off/auto comparison. The Q10 lateral aggregate saved about 8% on 1,560 zones and changed some floating-point averages in their last digit.

## Inputs and execution

SpatialBench uses the Apache Sedona v0.1.0 published SF1 Parquet data. The PostgreSQL port loads WKB columns once into `geometry`, retaining the original coordinates and giving all these planar inputs SRID 4326. Both arms use the same geometry columns. The input has six million trips, 20,000 building footprints, and 156,095 zones. Q4 and Q7 also matched the published SF1 answers. The Q12 paired sample is every trip whose key is divisible by 6,000, exactly 1,000 pickups. Jackpine uses the local PostgreSQL dialect at `3a616c3d82c07a270fd4974197b43bb9c672dbba` with TIGER/Line 2025 Travis County edges and water and Texas place points in NAD83. This is a fixture for the named Jackpine SQL queries. [Apache SpatialBench queries](https://sedona.apache.org/spatialbench/queries/) · [TIGER/Line 2025 files](https://www2.census.gov/geo/tiger/TIGER2025/)

The catalog entries `sedona-db.knn` and `sedona-db.knn_ties` describe index bounds, exact distance refinement, and bounded top-k. The `packed_index_build` and `dwithin_join` entries describe building an R-tree and finding a conservative set of candidates before refinement. pg_vexec already exposes a query-local `SpatialBoxJoin` with a packed index for supported SQL. These trials keep the native GiST paths where they are faster. [SedonaDB source at the catalog revision](https://github.com/apache/sedona-db/tree/fafee86cb611b5d309a458b031695c404e17033d/rust/sedona-spatial-join) · [pg_vexec spatial joins](../../../modules/vexec_postgis/README.md#spatial-joins)

PostgreSQL was built from `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, with PostGIS 3.7.0, GEOS 3.13.1, and PROJ 9.6.0. The base was pg_vexec `98de61d` and the candidate binary change was `c1ae890`. The spatial timings used warm heap reads, `work_mem=128MB`, JIT disabled, zero parallel gather workers, and `vexec.mode=auto` unless stated. The ClickBench guard used Arrow batches and 16 parallel workers. The database is local in every case.

## Regression checks

The candidate passed all 52 pg_vexec installchecks, 12 metamorphic cases, and 16 PostGIS pack installchecks. Baseline and candidate output files matched byte for byte in `off`, `auto`, and `force` across the 243-test PostgreSQL parallel schedule and the 137 PostGIS 3.7.0 core output files. PostGIS also ran two uninstall checks. The enabled-mode differences from expected upstream plan output were the same in both builds. The PostGIS run covers core and uninstall tests.

| Reversed-order guard | Off | Auto | Force |
|---|---:|---:|---:|
| PostgreSQL wall time | +3.22% | −0.11% | +0.13% |
| PostGIS wall time | +0.87% | +0.81% | +0.36% |
| PostGIS database active time | +0.83% | +0.96% | +0.39% |

The table reports median paired changes after warmup. The first series overlapped benchmark workloads and had wider timing variation. The reversed-order follow-up uses three PostgreSQL pairs per mode and four PostGIS pairs per mode on fresh PostGIS clusters. PostgreSQL loaded identical vexec binaries. PostGIS enabled-mode runtime differences stayed under 1% in the follow-up.

All 43 ClickBench queries used identical operator signatures on the 10M Parquet input in all three series. The sum of per-query medians changed by +0.89%, +2.60%, and −0.90% with the starting build reversed in the third series. The loaded vexec and Parquet libraries had identical hashes in both installations. Only the PostGIS pack binary differed.

## Reproduction

Run `python3 verify.py` from this directory to check the saved comparisons. [The measurement archive](measurements.zip) contains the measured SQL, alternating-pair driver, raw execution and planning times, representative JSON plans, input hashes, release-test manifests, and the full Q12 answer check.

- Build PostgreSQL and PostGIS 3.7.0 using the [previous release procedure](../2026-12-14-clickbench-parquet/README.md#reproduction). Use clean pg_vexec revisions `98de61d` and `c1ae890`. Place the contents of the archive’s `scripts/` directory in `/study`. Start the two installations with `bash /study/spatial-server.sh 0 s 18` and `bash /study/spatial-server.sh 1 s 18`. The CPU numbers can be adjusted for the host. These run in a disposable container and create private socket directories. The regression comparison uses the geometry pack on both PostGIS servers.
- For SpatialBench, put the SF1 trip, building, customer, and zone Parquet files in `/study/data` using the filenames shown in `input-checksums.txt`. In the baseline installation create the `spatial` database, install PostGIS and vexec_postgis, then run `python3 /study/load.py trip building customer zone`. This loader uses PyArrow. Run the archived `spatial-prep.sql`, `zone-index.sql`, and `materialized-prep.sql` in that database. Pass `spatial.json` to `measure.py` with an output directory and a pair count, followed by the case names reported in the timing files. Run `spatial-q12-full.sql` separately for the full indexed result.
- For Jackpine, extract the TIGER/Line shapefiles into `/study/tiger-shape` and create the `jackpine` database with PostGIS and vexec_postgis on the baseline server. Run `bash /study/load-jack.sh` and restore a dump of that database on the candidate server. The archived `jack.json` includes the total-length and longest-line comparisons. Run `jack-index.sql` to add the separate expression-index arm. `measure.py` checks results before timing.
- Run the [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) and [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py) with the same built release sources, and use the [release comparator](../2026-12-13-duckdb-in/compare.py) on their saved outputs. The ClickBench scripts are from the [10M Parquet comparison](../2026-12-14-clickbench-parquet/README.md#reproduction).
