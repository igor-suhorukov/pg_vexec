-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS postgis;
SET jit = off;
SET vexec.min_rows = 1;
SET max_parallel_workers_per_gather = 0;
CREATE TEMP TABLE segments(id int, g geometry(LineString,4326));
CREATE TEMP TABLE regions(id int, g geometry(Geometry,4326));
INSERT INTO segments
SELECT i % 400, ST_SetSRID(ST_MakeLine(ST_Point(i % 50,i / 50),
                                        ST_Point(i % 50 + 1,i / 50 + 1)),4326)
FROM generate_series(1,2000) i;
INSERT INTO regions
SELECT i, ST_MakeEnvelope(i % 50,i / 50,i % 50 + 1,i / 50 + 1,4326)
FROM generate_series(1,2000) i;
-- Duplicates, shared vertices, a hole, NULL, empty, toasted and curved inputs.
INSERT INTO segments SELECT * FROM segments WHERE id = 1;
INSERT INTO segments VALUES (0,NULL), (0,'SRID=4326;LINESTRING EMPTY');
INSERT INTO regions VALUES (0,NULL), (0,'SRID=4326;POLYGON EMPTY'),
  (0,'SRID=4326;POLYGON((0 0,8 0,8 8,0 8,0 0),(2 2,2 6,6 6,6 2,2 2))'),
  (0,ST_Buffer('SRID=4326;POINT(10 10)'::geometry,3,512)),
  (0,'SRID=4326;CURVEPOLYGON(CIRCULARSTRING(1 1,2 2,3 1,2 0,1 1))');
-- Project wide rows from either build orientation to exercise temporary storage.
ALTER TABLE segments ADD COLUMN payload text;
ALTER TABLE regions ADD COLUMN payload text;
UPDATE segments SET payload = repeat(id::text,256);
UPDATE regions SET payload = repeat(id::text,256);
ANALYZE segments;
ANALYZE regions;
CREATE TEMP VIEW spatial_pairs AS
SELECT s.id AS sid,r.id AS rid,md5(s.payload || r.payload) AS payload_hash
FROM segments s JOIN regions r ON ST_Intersects(r.g,s.g);
CREATE FUNCTION pg_temp.spatial_plan(q text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
  RETURN p::text LIKE '%SpatialBoxJoin%';
END $$;
SET vexec.mode = off;
CREATE TEMP TABLE expected_pairs AS TABLE spatial_pairs;
SELECT pg_temp.spatial_plan('TABLE spatial_pairs') AS off_uses_tree;
SET vexec.mode = auto;
-- The build takes multiple blocks at PostgreSQL's minimum work_mem.
SET work_mem = '64kB';
SELECT pg_temp.spatial_plan('TABLE spatial_pairs') AS auto_uses_tree;
CREATE TEMP TABLE got_pairs AS TABLE spatial_pairs;
SELECT NOT EXISTS ((TABLE expected_pairs EXCEPT ALL TABLE got_pairs)
  UNION ALL (TABLE got_pairs EXCEPT ALL TABLE expected_pairs)) AS same_multiset;
CREATE FUNCTION pg_temp.spatial_storage(OUT multiple_blocks boolean, OUT spilled boolean)
LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE spatial_pairs' INTO p;
  multiple_blocks := (jsonb_path_query_first(p, '$.**."Build Blocks"'))::integer > 1;
  spilled := (jsonb_path_query_first(p, '$.**."Spilled Rows"'))::integer > 0;
END $$;
SELECT * FROM pg_temp.spatial_storage();
CREATE INDEX ON regions USING gist(g);
CREATE TEMP TABLE one_segment AS SELECT * FROM segments LIMIT 1;
ANALYZE one_segment;
SELECT pg_temp.spatial_plan('SELECT * FROM one_segment s JOIN regions r ON ST_Intersects(s.g,r.g)')
  AS single_probe_uses_tree;
-- Positive equal SRIDs are required even when the boxes are disjoint.
CREATE TEMP TABLE untyped AS SELECT id,g::geometry AS g FROM regions;
SELECT pg_temp.spatial_plan('SELECT * FROM untyped r JOIN segments s ON ST_Intersects(r.g,s.g)')
  AS unconstrained_uses_tree;
CREATE TEMP TABLE other_srid(id int, g geometry(Geometry,3857));
SELECT pg_temp.spatial_plan('SELECT * FROM other_srid r JOIN segments s ON ST_Intersects(r.g,s.g)')
  AS mixed_srid_uses_tree;
-- An outer join must retain its unmatched row.
SELECT pg_temp.spatial_plan('SELECT * FROM segments s LEFT JOIN regions r ON ST_Intersects(s.g,r.g)')
  AS left_join_uses_tree;
