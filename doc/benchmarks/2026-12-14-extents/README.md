# Grouped extents for dispersed PostGIS imports

Use [the grouped filter](../../../modules/vexec_postgis/README.md#pruning-an-indexed-join-before-analyze) when a few distant rows make one batch rectangle cover most of an indexed table. For compact batches keep the single extent. For one way keep the original index probe. This is an explicit psql option. The change has no planner or server hooks.

The helper generates an array subquery for a geometry column with declared SRID 4326. Supply valid WGS84 longitudes and latitudes. Use the same source rows as the inner join, a 2D overlap index and the exact intersection check.

```sql
\set extent_relation staged
\set extent_column linestring
\i modules/vexec_postgis/batch_extent.sql
SELECT w.id, h.id FROM staged w JOIN h3_3_bounds_complex h
  ON h.bounds && ANY (:batch_extents)
 AND ST_Intersects(w.linestring, h.bounds);
```

The two-character geohash groups nearby geometries. The group rectangle encloses every member's full shape, even across cell boundaries. The subquery uses the statement snapshot and skips empty extents. An overlapping polygon passes the filter once regardless of how many rectangles it intersects. A long geometry or a batch distributed over many cells may still prune poorly.

## Measurements

These are median wall milliseconds for the complete assignment CTAS, including helper resolution and construction of the grouped, ordered output arrays. Each series rotated four arms for 17 rounds after three warmups. The local setting disabled nested loops for one arm. Native results were checked at the first warmup and the first and last timed rounds of each arm.

| Batch | work_mem | Original | Local nested loops off | Single extent | Grouped | Repeat, single → grouped |
|---|---:|---:|---:|---:|---:|---:|
| 12,710 Thailand ways | 128 MB | 179.914 | 88.051 | 51.119 | 55.544 | 46.982 → 50.258 |
| Two distant outliers | 128 MB | 163.969 | 87.155 | 94.410 | 59.173 | 84.907 → 51.494 |
| Two clusters | 128 MB | 126.828 | 77.390 | 57.221 | 55.673 | 50.253 → 48.779 |
| One way | 128 MB | 0.594 | 3.918 | 0.856 | 0.882 | 0.826 → 0.863 |
| 12,710 Thailand ways | 4 MB | 183.479 | 207.148 | 56.104 | 60.220 | 47.905 → 52.091 |
| Two distant outliers | 4 MB | 186.158 | 205.749 | 207.263 | 59.951 | 190.202 → 52.735 |
| Two clusters | 4 MB | 186.049 | 353.742 | 255.051 | 93.708 | 128.472 → 52.902 |
| One way | 4 MB | 0.617 | 7.039 | 0.906 | 0.941 | 0.838 → 0.869 |

Two synthetic outliers replaced the first and last lines. The grouped filter beat a single extent in all 68 paired outlier measurements. Eleven boxes reduced the polygons entering SpatialBoxJoin from 34,065 to 653 of 41,380. At 4 MB, temporary blocks written fell from 6,157 to zero in both captured plans. With half the ways translated into a second cluster, polygons fell from 6,366 to 813. At 128 MB the first cluster run won just 6 of 17 pairs. At 4 MB the change avoided 970 temporary blocks and won every pair in both runs.

Other benchmarks shared the host and overlapped the first low-memory run on CPU 7. The repeat used CPU 5. The compact case shows the cost of computing geohashes even though fewer polygons reach the join. These fixtures do not establish a universal geohash precision or automatic selection rule.

## Reproduction

Use the [hash comparison environment](../2026-12-14-hash/README.md) and the [loader setup and input checksums](../2026-12-12-osm-spatial/README.md#reproduction) at loader commit `6c8e5223c23890c8680d633040079e70cd85a101`. The test mounted the two inputs at /input and substituted that directory in the setup SQL. Run [extents.py](extents.py) here with the matching psql on PATH, PGUSER and PGDATABASE set to postgres. The driver uses a private disposable database, server-side COPY FREEZE and the same backend PID namespace. The socket is /tmp/s1. The parallel workers inherited the server's CPU set 4–7.

```sh
python3 extents.py /tmp/s1 --inputs /input --cpu 5 --plans full.json > full.csv
python3 extents.py /tmp/s1 --inputs /input --cpu 7 --reverse --memory 4 --plans low.json > low.csv
mkdir -p recheck
for name in low full; do
    mb=4
    if [ "$name" = full ]; then mb=128; fi
    python3 extents.py /tmp/s1 --inputs /input --cpu 5 --reverse --memory "$mb" \
        --plans "recheck/$name.json" > "recheck/$name.csv"
done
python3 summarize.py
```

The [archive](measurements.zip) includes the per-round CSVs, representative JSON plans and all 15 passing vexec_postgis installchecks. The [regression test](../../../modules/vexec_postgis/test/sql/batch_extent.sql) also checks empty input, quoted identifiers, crossing lines, duplicate suppression, prepared statement reuse and clearing the WGS84 variable for projected input. The helper runs only when explicitly included. The underlying binaries are the ones tested in the paired PostgreSQL and PostGIS release runs.
