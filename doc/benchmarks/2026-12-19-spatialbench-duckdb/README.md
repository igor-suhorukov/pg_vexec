# Apache Sedona SpatialBench SF1 on DuckDB storage and PostgreSQL heap

With pg_vexec in auto mode, PostgreSQL took **31.052 s on native DuckDB
geometry storage** and **6.857 s on heap** across all 12 queries.
Heap was 4.53× faster. DuckDB used 39.6% less space for the three
tables being compared. It finished Q4 and Q7 faster than heap.

PostgreSQL 19 and PostGIS 3.7.0 executed every query. Both layouts exposed
the same PostGIS `geometry` columns in planar SRID 4326. The
[DuckDB table access method](../../../modules/vexec_duckdb/README.md#postgis-columns)
stored them as DuckDB 2.0.1 `GEOMETRY` with per-row SRIDs. A read-only inspection with
DuckDB verified that all 12,176,095 geometries used native storage, with
SRID 4326 in the companion columns. No shape required the EWKB fallback.

## Per-query timings

All values are median client milliseconds except the ratio, which divides
DuckDB auto time by heap auto time. Totals sum the per-query medians.

| Query | Heap off | DuckDB off | Heap auto | DuckDB auto | DuckDB / heap auto |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q1 Pickup radius | 121.337 | 274.004 | 120.651 | 271.286 | 2.25× |
| Q2 County count | 94.178 | 229.433 | 89.422 | 227.984 | 2.55× |
| Q3 Monthly trip statistics | 147.973 | 314.470 | 147.676 | 310.958 | 2.11× |
| Q4 Top tips by zone | 181.531 | 313.124 | 173.747 | 156.800 | 0.90× |
| Q5 Customer travel hulls | 3,364.384 | 3,563.254 | 960.943 | 981.969 | 1.02× |
| Q6 Regional pickups | 146.291 | 1,125.552 | 141.942 | 1,153.809 | 8.13× |
| Q7 Detour ratios | 182.649 | 349.467 | 185.544 | 164.242 | 0.89× |
| Q8 Pickups near buildings | 47.971 | 275.765 | 34.545 | 269.247 | 7.79× |
| Q9 Building overlaps | 29.412 | 145.176 | 28.923 | 141.636 | 4.90× |
| Q10 Trip statistics by zone | 5,304.242 | 26,548.862 | 1,593.769 | 9,076.192 | 5.69× |
| Q11 Cross-zone trips | 10,553.688 | 53,871.470 | 3,204.262 | 17,997.772 | 5.62× |
| Q12 Five nearest buildings | 430.200 | 466.891 | 175.242 | 300.247 | 1.71× |
| **Total** | **20,603.856** | **87,477.468** | **6,856.666** | **31,052.142** | **4.53×** |

## Where the time went

Q10 and Q11 accounted for **92.1% of the auto gap**. They scanned
156,095 zones and probed shared GiST indexes on trip locations. Q11 did
this twice. Both auto plans used prepared spatial rechecks. PostgreSQL
launched eight workers, but the DuckDB access method
[assigns ranges](../../../modules/vexec_duckdb/scan.c) of
[122,880 rows](../../../modules/vexec_duckdb/engine.h). The single zone
file had two ranges of 122,880 and 33,215 rows. Only two processes scanned
zones on each pass, compared with the leader and all eight workers on
heap. Q8 and Q9 had just one range for 20,000 buildings.

The other ten queries together took 3.978 s on DuckDB and
2.059 s on heap in auto mode. Q5 used parallel vector
aggregation on both and finished within 2.2% of heap.

### Effect of the new type mapping

An [earlier run in the same session](ewkb-summary.csv) on `56276e9` used
`bytea` columns and views calling `ST_GeomFromEWKB`. DuckDB auto took
85.561 s. The new typed layout took 31.052 s, **63.7% less time**.
The PostgreSQL plans changed too. Q5 moved from a sorted aggregate to
parallel vector aggregation. Q10 and Q11 gained prepared spatial rechecks.
The earlier run also measured heap using the identical EWKB views
(30.699 s in auto) and ordinary PostGIS heap (6.512 s). The two runs
were sequential, so use the fresh paired heap times above to compare storage.

## Data and checks

Only the scanned trip, zone and building relations changed. All layouts
shared the same indexed heap relations under `idx` for join lookups, as in
the [repository's SF1 fixture](../2026-12-16-spatialbench-containment/sf1-measurements.tar.gz).
The total excludes those shared tables and indexes (2,904,686,592 bytes).
Heap sizes include TOAST. DuckDB sizes come from its manifest and omit
the PostgreSQL manifest itself. Each DuckDB table used one file.

| Scanned table | Rows | Heap bytes | DuckDB bytes |
| --- | ---: | ---: | ---: |
| trip | 6,000,000 | 894,189,568 | 220,213,248 |
| zone | 156,095 | 1,494,097,920 | 1,221,865,472 |
| building | 20,000 | 3,686,400 | 2,633,728 |
| **Total** | | **2,391,973,888** | **1,444,712,448** |

Full serial binary exports of all three tables matched heap byte for byte,
including row order. The shared customer table had 30,000 rows. All **144
timed results** from the typed comparison matched the published SF1
answers, including order, after timestamp, duration and floating-point
normalization. All 216 earlier results passed the same checks. Q11 returned
176,391 cross-zone trips.

## Protocol and files

* Apache Sedona SpatialBench v0.1.0 SF1. The 12 SQL files match the
  repository archive byte for byte, including inline Q11 and Q12's cell
  bound with exact nearest-neighbor probes.
* pg_accel `56276e9` with the archived type changes, PostgreSQL 19.0,
  PostGIS 3.7.0, GEOS 3.13.1, Arrow C++ 26.0.0 and DuckDB 2.0.1.
  The server ran in a network-isolated container on an AMD Ryzen 9 9955HX3D.
* Shared buffers 1 GB, work memory 128 MB, eight parallel workers total
  and per Gather, and eight vexec pool workers. The server used Arrow
  batches with JIT disabled.
  Tables were analyzed after loading.
* Auto ran first, then off. One persistent local psql session per layout
  ran queries sequentially. Each query and layout had one EXPLAIN ANALYZE
  warmup with node timing disabled and three timed executions. Layouts
  alternated first place across rounds and queries. Loading, indexes,
  warmups and result validation are excluded from the medians.

[Summary](summary.csv) · [Individual timings](timings.csv) ·
[Plan index](plans.csv) · [Storage](sizes.csv) ·
[Measurements and reproduction scripts](measurements.tar.gz)

The archive contains SQL, actual plans, result rows, reference answers,
settings, source changes and verification scripts for both runs. After
extraction, run `python3 -B summarize-typed.py typed` to recheck the
primary results. See `reproduce.md` for details. The separate read-only
GiST experiment under `prototype/` was excluded from both comparisons.
