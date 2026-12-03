-- SPDX-License-Identifier: Apache-2.0
-- psql -X -f bench.sql < points.csv
-- Two CSV columns without a header: a bigint key and a hex WKB point.
-- The caller's database has postgis and vexec installed and the pack preloaded.
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL jit = off;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE points (id bigint, geom geometry(Point));
\copy points FROM PSTDIN WITH (FORMAT csv)
ANALYZE points;
WITH extent AS (SELECT ST_Extent(geom) AS b FROM points)
SELECT ST_Buffer(ST_Centroid(b::geometry), (ST_XMax(b)-ST_XMin(b))/4, 64)::text AS poly
FROM extent \gset
CREATE TEMP VIEW hits AS SELECT id FROM points WHERE ST_Intersects(geom, :'poly'::geometry);
CREATE TEMP TABLE reference AS SELECT * FROM hits;
SET LOCAL vexec.mode = force;
CREATE TEMP TABLE accelerated AS SELECT * FROM hits;
SET LOCAL vexec.mode = auto;
CREATE TEMP TABLE automatic AS SELECT * FROM hits;
SELECT NOT EXISTS (
  (TABLE reference EXCEPT ALL TABLE accelerated)
  UNION ALL
  (TABLE accelerated EXCEPT ALL TABLE reference)
  UNION ALL
  (TABLE reference EXCEPT ALL TABLE automatic)
  UNION ALL
  (TABLE automatic EXCEPT ALL TABLE reference)
) AS agrees \gset
\if :agrees
SELECT count(*) AS matching_points FROM accelerated;
\else
DO $$ BEGIN RAISE EXCEPTION 'prepared predicate changed the result'; END $$;
\endif
-- Warm the plans before alternating five measured executions of each.
SET LOCAL vexec.mode = off;
SELECT count(*) FROM hits;
SET LOCAL vexec.mode = force;
SELECT count(*) FROM hits;
SET LOCAL vexec.mode = auto;
SELECT count(*) FROM hits;
SELECT format('SET LOCAL vexec.mode = %L; EXPLAIN (ANALYZE, TIMING OFF, BUFFERS) SELECT count(*) FROM hits', mode)
FROM generate_series(1,5) n CROSS JOIN (VALUES (1,'off'), (2,'auto'), (3,'force')) m(pos,mode)
ORDER BY n,pos \gexec
-- Pass -v joins=1 to measure polygon joins over buffered sample points.
\if :{?joins}
SELECT (ST_XMax(ST_Extent(geom))-ST_XMin(ST_Extent(geom)))/40 AS radius FROM points \gset
CREATE TEMP TABLE bench_build ON COMMIT DROP AS
SELECT id,ST_Buffer(geom, :radius, 32) AS geom FROM points ORDER BY id LIMIT 48;
CREATE TEMP TABLE bench_probe ON COMMIT DROP AS
SELECT id,ST_Buffer(geom, :radius/3, 16) AS geom FROM points ORDER BY id LIMIT 512;
\ir join_bench.sql
\endif
ROLLBACK;
