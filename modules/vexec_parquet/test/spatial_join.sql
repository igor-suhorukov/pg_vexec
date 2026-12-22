-- SPDX-License-Identifier: Apache-2.0
-- Run with psql and VPQ_TEST_DATA after test/data/make_files.py on a
-- server with vexec, vexec_postgis and vexec_parquet preloaded.
\set ON_ERROR_STOP on
\getenv data VPQ_TEST_DATA
SELECT :'data' || '/geo/distance.parquet' AS points \gset
BEGIN;
CREATE EXTENSION IF NOT EXISTS postgis;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_postgis;
CREATE EXTENSION IF NOT EXISTS vexec_parquet;
SET LOCAL vexec.min_rows = 1;
SET LOCAL max_parallel_workers_per_gather = 0;
CREATE TEMP TABLE spatial_events(id bigint, g geometry(Point,4326))
  USING vexec_parquet WITH (location=:'points');
CREATE TEMP TABLE spatial_regions(id int, g geometry(Geometry,4326));
INSERT INTO spatial_regions SELECT i, ST_MakeEnvelope(-1,-1,1,1,4326) FROM generate_series(1,3) i;
INSERT INTO spatial_regions VALUES (4,NULL), (5,'SRID=4326;POLYGON EMPTY');
ANALYZE spatial_regions;
SET LOCAL vexec.mode=off;
SELECT count(g) FROM spatial_events;
CREATE TEMP VIEW joined AS
  SELECT a.id AS region, b.id AS event FROM spatial_regions a
  LEFT JOIN spatial_events b ON ST_Within(b.g,a.g);
CREATE TEMP TABLE baseline AS TABLE joined;
SET LOCAL vexec.mode=force;
CREATE FUNCTION pg_temp.check_regions(expect_skip boolean) RETURNS void LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE joined' INTO p;
  IF NOT jsonb_path_exists(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")')
     OR jsonb_path_exists(p,'$.**."Spatial Probe Units Skipped" ? (@ > 0)') <> expect_skip THEN
    RAISE EXCEPTION 'unexpected spatial plan %',p;
  END IF;
  IF EXISTS ((TABLE baseline EXCEPT ALL TABLE joined) UNION ALL (TABLE joined EXCEPT ALL TABLE baseline)) THEN
    RAISE EXCEPTION 'spatial join changed result';
  END IF;
END $$;
SELECT pg_temp.check_regions(true);
SET LOCAL vexec.enable_source_join_keys=off;
SELECT pg_temp.check_regions(false);
SET LOCAL vexec.enable_source_join_keys=on;
-- Widen the tree on the last row. Its root overlaps both groups.
INSERT INTO spatial_regions SELECT i, ST_MakeEnvelope(-1,-1,1,1,4326) FROM generate_series(7,50) i;
SET LOCAL vexec.mode=off;
TRUNCATE baseline;
INSERT INTO baseline TABLE joined;
SET LOCAL vexec.mode=force;
SELECT pg_temp.check_regions(true);
INSERT INTO spatial_regions VALUES (6,ST_MakeEnvelope(19,19,22,22,4326));
SET LOCAL vexec.mode=off;
TRUNCATE baseline;
INSERT INTO baseline TABLE joined;
SET LOCAL vexec.mode=force;
SELECT pg_temp.check_regions(false);
-- Both groups are now inside the root, but the second is in a gap.
INSERT INTO spatial_regions VALUES (51,ST_MakeEnvelope(40,40,41,41,4326));
DELETE FROM spatial_regions WHERE id = 6;
SET LOCAL vexec.mode=off;
TRUNCATE baseline;
INSERT INTO baseline TABLE joined;
SET LOCAL vexec.mode=force;
SELECT pg_temp.check_regions(true);
-- The probe restriction and the join both remain in effect.
CREATE OR REPLACE TEMP VIEW joined AS
  SELECT a.id AS region, b.id AS event FROM spatial_regions a
  LEFT JOIN spatial_events b ON ST_Within(b.g,a.g) AND b.id >= 1::bigint;
SET LOCAL vexec.mode=off;
TRUNCATE baseline;
INSERT INTO baseline TABLE joined;
SET LOCAL vexec.mode=force;
SELECT pg_temp.check_regions(true);
ROLLBACK;
