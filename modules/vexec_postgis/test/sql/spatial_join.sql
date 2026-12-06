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
-- CTAS drops the shape typmod. The verified overlap operator guards
-- the exact recheck, and each input still evaluates its own filters.
CREATE TEMP VIEW filtered_pairs AS
SELECT s.id AS sid, r.id AS rid FROM segments s JOIN untyped r
  ON s.g && r.g AND ST_Intersects(r.g,s.g)
WHERE s.id IN (1,2,3,4) AND r.id > 0;
ANALYZE untyped;
SET vexec.mode = off;
CREATE TEMP TABLE filtered_reference AS TABLE filtered_pairs;
SET vexec.mode = auto;
SELECT pg_temp.spatial_plan('TABLE filtered_pairs') AS filtered_uses_tree;
SELECT NOT EXISTS ((TABLE filtered_reference EXCEPT ALL TABLE filtered_pairs)
  UNION ALL (TABLE filtered_pairs EXCEPT ALL TABLE filtered_reference)) AS filtered_agrees;
-- A false overlap guard skips mixed SRIDs. An overlapping mixed-SRID
-- pair must still raise the PostGIS error, even for an untyped CTAS column.
CREATE FUNCTION pg_temp.filtered_status() RETURNS text LANGUAGE plpgsql AS $$
BEGIN
  PERFORM * FROM filtered_pairs;
  RETURN 'ok';
EXCEPTION WHEN OTHERS THEN RETURN SQLSTATE;
END $$;
INSERT INTO untyped VALUES (3000,'SRID=3857;POINT(100000 100000)');
SELECT pg_temp.filtered_status() AS disjoint_mixed;
INSERT INTO untyped VALUES (3001,'SRID=3857;POINT(2 0)');
SET vexec.mode = off;
CREATE TEMP TABLE native_status AS SELECT pg_temp.filtered_status() AS state;
SET vexec.mode = auto;
SELECT state <> 'ok' AND state = pg_temp.filtered_status() AS same_mixed_error FROM native_status;
SELECT pg_temp.spatial_plan('SELECT * FROM segments s JOIN untyped r ON s.g && r.g AND ST_Intersects(s.g,r.g) WHERE s.id > random()')
  AS volatile_filter_uses_tree;
CREATE TEMP TABLE extent_point(id int, g geometry(Point,4326));
CREATE TEMP TABLE extent_cell(id int, g geometry(Polygon,4326));
INSERT INTO extent_point SELECT i, ST_SetSRID(ST_Point((i%101)*0.001,0.5+(i%7)*0.001),4326) FROM generate_series(1,18000) i;
INSERT INTO extent_cell SELECT i, ST_MakeEnvelope(i-1,0,i,1,4326) FROM generate_series(-5000,5000) i;
CREATE INDEX ON extent_point USING gist(g);
CREATE INDEX ON extent_cell USING gist(g);
ANALYZE extent_point;
ANALYZE extent_cell;
-- Insert after ANALYZE, including a shared edge and a duplicate pair.
INSERT INTO extent_point VALUES (0,'SRID=4326;POINT(4000 0.5)'),(0,'SRID=4326;POINT(4000 0.5)'),(-1,NULL),(-1,'SRID=4326;POINT EMPTY');
CREATE TEMP VIEW extent_pairs AS
SELECT p.id AS pid,c.id AS cid FROM extent_point p JOIN extent_cell c ON ST_Intersects(p.g,c.g);
CREATE FUNCTION pg_temp.extent_plan() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) TABLE extent_pairs' INTO p;
  RETURN p::text LIKE '%SpatialExtentFilter%';
END $$;
SET vexec.mode = off;
CREATE TEMP TABLE extent_reference AS TABLE extent_pairs;
SET vexec.mode = auto;
SELECT pg_temp.extent_plan() AS uses_extent;
SELECT NOT EXISTS ((TABLE extent_pairs EXCEPT ALL TABLE extent_reference)
  UNION ALL (TABLE extent_reference EXCEPT ALL TABLE extent_pairs)) AS extent_agrees;
-- A regional build needs no point index. The point added after ANALYZE is
-- on a shared edge outside the sample extent and must match both cells.
CREATE TEMP TABLE regional_points (g geometry(Point,4326));
INSERT INTO regional_points SELECT ST_SetSRID(ST_Point(0.5,0.5),4326)
FROM generate_series(1,12000);
ANALYZE regional_points;
INSERT INTO regional_points VALUES ('SRID=4326;POINT(3 0.5)'), (NULL), ('SRID=4326;POINT EMPTY');
CREATE TEMP VIEW regional_counts AS SELECT c.id,count(*) AS n
FROM extent_cell c JOIN regional_points p ON ST_Intersects(p.g,c.g) GROUP BY c.id;
SET vexec.mode = off;
CREATE TEMP TABLE regional_reference AS TABLE regional_counts;
SET vexec.mode = auto;
CREATE FUNCTION pg_temp.regional_build() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE regional_counts' INTO p;
  RETURN jsonb_path_exists(p, '$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin" && @."Build Blocks" == 1 && @."Prepared Predicate Tests" > 0).Plans[*] ? (@."Custom Plan Provider" == "SpatialExtentFilter")');
END $$;
SELECT pg_temp.regional_build() AS regional_build;
SELECT NOT EXISTS ((TABLE regional_counts EXCEPT ALL TABLE regional_reference)
  UNION ALL (TABLE regional_reference EXCEPT ALL TABLE regional_counts)) AS regional_agrees;
-- Repeated group keys, including NULL, combine counts from multiple cells.
INSERT INTO extent_cell VALUES (NULL,ST_MakeEnvelope(-1,0,0,1,4326)),
  (NULL,ST_MakeEnvelope(0,0,1,1,4326)),(1,ST_MakeEnvelope(0,0,1,1,4326));
INSERT INTO extent_cell SELECT i,ST_MakeEnvelope(-0.1,-0.1,1,1,4326) FROM generate_series(1,150) i;
ANALYZE extent_cell;
CREATE TEMP VIEW per_cell AS SELECT cid,count(*) AS n FROM extent_pairs GROUP BY cid;
SET vexec.mode = off;
CREATE TEMP TABLE reference_counts AS TABLE per_cell;
SET vexec.mode = auto;
CREATE FUNCTION pg_temp.count_strategy(OUT indexed boolean, OUT partial_count boolean)
LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE per_cell' INTO p;
  indexed := jsonb_path_exists(p, '$.**."Extent Index Searches" ? (@ > 0)');
  partial_count := p::text LIKE '%SpatialCellCount%';
END $$;
SELECT * FROM pg_temp.count_strategy();
SELECT NOT EXISTS ((TABLE per_cell EXCEPT ALL TABLE reference_counts)
  UNION ALL (TABLE reference_counts EXCEPT ALL TABLE per_cell)) AS counts_agree;
-- Anti join packs the preserved side. Every outer row must survive an
-- empty inner, including the duplicates and the NULL and empty geometries.
CREATE TEMP TABLE anti_inner AS SELECT id,g,payload FROM regions;
ANALYZE anti_inner;
CREATE TEMP VIEW uncovered AS
SELECT s.id,md5(s.payload) AS h FROM segments s WHERE NOT EXISTS (
  SELECT FROM anti_inner b WHERE s.g && b.g AND ST_Intersects(b.g,s.g) AND b.id % 3 = 0);
SET work_mem = '64kB';
SET vexec.mode = off;
CREATE TEMP TABLE anti_reference AS TABLE uncovered;
SET vexec.mode = auto;
CREATE FUNCTION pg_temp.anti_strategy(OUT anti boolean, OUT multiblock boolean)
LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE uncovered' INTO p;
  anti := jsonb_path_exists(p, '$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin" && @."Join Type" == "Anti")');
  multiblock := jsonb_path_exists(p, '$.**."Build Blocks" ? (@ > 1)');
END $$;
SELECT * FROM pg_temp.anti_strategy();
SELECT NOT EXISTS ((TABLE uncovered EXCEPT ALL TABLE anti_reference)
  UNION ALL (TABLE anti_reference EXCEPT ALL TABLE uncovered)) AS anti_agrees;
TRUNCATE anti_inner;
SELECT (SELECT count(*) FROM uncovered) = (SELECT count(*) FROM segments) AS empty_inner_agrees;
