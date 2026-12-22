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
-- Favor temporary I/O so this fixture exercises routing of crossing boxes.
SET seq_page_cost = 0.01;
SELECT pg_temp.spatial_plan('TABLE spatial_pairs') AS auto_uses_tree;
CREATE TEMP TABLE got_pairs AS TABLE spatial_pairs;
SELECT NOT EXISTS ((TABLE expected_pairs EXCEPT ALL TABLE got_pairs)
  UNION ALL (TABLE got_pairs EXCEPT ALL TABLE expected_pairs)) AS same_multiset;
CREATE FUNCTION pg_temp.spatial_storage(OUT multiple_blocks boolean, OUT spilled boolean, OUT routed_once boolean)
LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE spatial_pairs' INTO p;
  multiple_blocks := (jsonb_path_query_first(p, '$.**."Build Blocks"'))::integer > 1;
  spilled := (jsonb_path_query_first(p, '$.**."Spilled Rows"'))::integer > 0;
  p := jsonb_path_query_first(p, '$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  routed_once := (p->>'Spatial Partitions')::int >= 2 AND (p->>'Routed Probe Tuples')::int > 0
                 AND (p->'Plans'->0->>'Actual Loops')::int = 1;
END $$;
SELECT * FROM pg_temp.spatial_storage();
RESET seq_page_cost;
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

-- The first probe matches the entire preserved block. Eager routing must
-- not evaluate the division in a later probe that the anti join never reads.
CREATE TEMP TABLE anti_keys(g geometry(Point,4326));
CREATE TEMP TABLE anti_probes(id int,g geometry(Point,4326));
INSERT INTO anti_keys SELECT ST_SetSRID(ST_Point(1,1),4326) FROM generate_series(1,2000);
INSERT INTO anti_probes SELECT (i=1)::int,ST_SetSRID(ST_Point(1,1),4326) FROM generate_series(1,2000) i;
ANALYZE anti_keys;
ANALYZE anti_probes;
CREATE TEMP VIEW early_anti AS SELECT FROM anti_keys a WHERE NOT EXISTS (
  SELECT FROM anti_probes p WHERE 10 / p.id > 0 AND ST_Intersects(a.g,p.g));
SELECT pg_temp.spatial_plan('TABLE early_anti') AS uses_tree, count(*) AS unmatched FROM early_anti;
-- Typed containment and constant-radius joins. Keep polygons small in
-- number so that the point-in-polygon join can prepare the polygon side.
SET work_mem = '4MB';
CREATE TEMP TABLE areas(id int, g geometry(Polygon,4326));
CREATE TEMP TABLE samples(id int, g geometry(Point,4326));
INSERT INTO areas VALUES (0,'SRID=4326;POLYGON((0 0,8 0,8 8,0 8,0 0),(2 2,2 6,6 6,6 2,2 2))'),
  (-1,NULL),(-2,'SRID=4326;POLYGON EMPTY');
INSERT INTO areas SELECT i,ST_MakeEnvelope(i*20,0,i*20+8,8,4326) FROM generate_series(1,64) i;
INSERT INTO samples SELECT id,ST_SetSRID(ST_Point(x,y),4326)
FROM (VALUES (1,1,1),(1,1,1),(2,0,4),(3,8,8),(4,2,3),(5,3,3),(6,11,12),(7,12,12)) v(id,x,y);
INSERT INTO samples VALUES (-1,NULL),(-2,'SRID=4326;POINT EMPTY');
INSERT INTO samples SELECT 10+i,ST_SetSRID(ST_Point(20*(1+i%64)+4,4),4326) FROM generate_series(1,600) i;
ANALYZE areas;
ANALYZE samples;
CREATE FUNCTION pg_temp.check_pairs(q text, OUT tree boolean, OUT prepared boolean,
  OUT checks bigint, OUT agrees boolean) LANGUAGE plpgsql AS $$
DECLARE plan jsonb;
BEGIN
  SET LOCAL vexec.mode = off;
  EXECUTE 'CREATE TEMP TABLE native_hits ON COMMIT DROP AS ' || q;
  SET LOCAL vexec.mode = auto;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) ' || q INTO plan;
  tree := plan::text LIKE '%SpatialBoxJoin%';
  prepared := jsonb_path_exists(plan,'$.**."Prepared Predicate Tests" ? (@ > 0)');
  checks := (jsonb_path_query_first(plan,'$.**."Exact Predicate Tests"'))::bigint;
  EXECUTE 'CREATE TEMP TABLE auto_hits ON COMMIT DROP AS ' || q;
  SELECT NOT EXISTS ((TABLE native_hits EXCEPT ALL TABLE auto_hits)
    UNION ALL (TABLE auto_hits EXCEPT ALL TABLE native_hits)) INTO agrees;
  DROP TABLE native_hits, auto_hits;
END $$;
SELECT name, tree, prepared, checks > 0 AS rechecked, agrees
FROM (VALUES ('contains','ST_Contains(a.g,p.g)'),('covers','ST_Covers(a.g,p.g)'),
             ('reverse','ST_Contains(p.g,a.g)'),('reverse covers','ST_Covers(p.g,a.g)'),
             ('within','ST_Within(p.g,a.g)'),('covered by','ST_CoveredBy(p.g,a.g)'),
             ('reverse within','ST_Within(a.g,p.g)'),('reverse covered by','ST_CoveredBy(a.g,p.g)')) preds(name,onclause),
LATERAL pg_temp.check_pairs('SELECT p.id AS pid,a.id AS aid FROM samples p JOIN areas a ON ' || onclause)
ORDER BY name;
-- Each matching pair survives, including duplicate points and duplicated
-- areas. Emit each empty or unmatched area once, even across spilled blocks.
CREATE TEMP TABLE mixed_areas(id int, g geometry(Geometry,4326));
INSERT INTO mixed_areas SELECT * FROM areas;
INSERT INTO mixed_areas SELECT * FROM areas WHERE id IN (0,-1);
INSERT INTO mixed_areas VALUES (70,'SRID=4326;MULTIPOLYGON(((0 0,8 0,8 8,0 8,0 0)))'),
  (71,'SRID=4326;LINESTRING(0 0,8 8)');
INSERT INTO mixed_areas SELECT i, ST_MakeEnvelope(i,0,i+1,1,4326) FROM generate_series(2001,2800) i;
ANALYZE mixed_areas;
SET work_mem = '64kB';
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT a.id AS aid, p.id AS pid, p.g FROM mixed_areas a LEFT JOIN samples p ON ST_Within(p.g,a.g)');
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT a.id AS aid, p.id AS pid FROM mixed_areas a LEFT JOIN samples p ON ST_Covers(a.g,p.g) WHERE p.id IS NULL');
SET work_mem = '4MB';
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT a.id AS aid, p.id AS pid FROM areas a LEFT JOIN samples p ON ST_Contains(a.g,p.g)');
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT a.id AS aid, p.id AS pid FROM samples p LEFT JOIN mixed_areas a ON ST_Within(p.g,a.g)');
-- Keep every pair of zone memberships, even with identical route IDs.
CREATE TEMP TABLE routes AS SELECT id, g AS pickup, g AS dropoff FROM samples;
UPDATE routes SET dropoff=ST_Translate(dropoff,20,0) WHERE id>10;
ANALYZE routes;
CREATE TEMP VIEW memberships AS
  SELECT p.id AS pid, d.id AS did, r.id FROM routes r
  JOIN mixed_areas p ON ST_Within(r.pickup,p.g)
  JOIN areas d ON ST_Contains(d.g,r.dropoff);
CREATE FUNCTION pg_temp.two_trees() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) TABLE memberships' INTO p;
  RETURN jsonb_array_length(jsonb_path_query_array(p,
    'strict $.**."Custom Plan Provider" ? (@ == "SpatialBoxJoin")', '{}', true))=2;
END $$;
SELECT pg_temp.two_trees() AS chained, agrees FROM pg_temp.check_pairs('TABLE memberships');
SET work_mem = '64kB';
SELECT agrees FROM pg_temp.check_pairs('TABLE memberships');
SET work_mem = '4MB';
-- Boundary of the exterior, its vertex and boundary of the hole.
SELECT array_agg(p.id ORDER BY p.id) AS covered FROM samples p JOIN areas a ON ST_Covers(a.g,p.g) WHERE a.id=0;
SELECT array_agg(p.id ORDER BY p.id) AS contained FROM samples p JOIN areas a ON ST_Contains(a.g,p.g) WHERE a.id=0;
-- The anti join packs the preserved outer input: exercise both build orientations.
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT p.id FROM samples p WHERE NOT EXISTS (SELECT FROM areas a WHERE ST_Covers(a.g,p.g))');
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT a.id FROM areas a WHERE NOT EXISTS (SELECT FROM samples p WHERE ST_Contains(a.g,p.g))');
-- 11,12 is exactly five units from the corner. 12,12 passes the expanded
-- box but fails the exact distance. Zero is a valid radius.
SELECT radius, tree, checks BETWEEN 1 AND 10000 AS pruned_and_rechecked, agrees
FROM (VALUES (0),(5)) r(radius), LATERAL pg_temp.check_pairs(format(
  'SELECT p.id AS pid,a.id AS aid FROM areas a JOIN samples p ON ST_DWithin(p.g,a.g,%s)',radius))
ORDER BY radius;
SELECT array_agg(p.id ORDER BY p.id) AS near FROM samples p JOIN areas a ON ST_DWithin(a.g,p.g,5) WHERE a.id=0;
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT p.id FROM samples p WHERE NOT EXISTS (SELECT FROM areas a WHERE ST_DWithin(a.g,p.g,5))');
-- Rounding of a distance can include a point just beyond x - radius.
INSERT INTO samples VALUES (-3,'SRID=4326;POINT(-1e-20 0)'),(-4,'SRID=4326;POINT(1 0)');
SET work_mem = '64kB';
SET seq_page_cost = 0.01;
SELECT tree, agrees FROM pg_temp.check_pairs(
  'SELECT p.id AS pid,q.id AS qid FROM samples p JOIN samples q ON ST_DWithin(p.g,q.g,1)');
RESET seq_page_cost;
SET work_mem = '4MB';
-- Only typed equal SRIDs, and only a finite nonnegative float8 constant.
SELECT expr, pg_temp.spatial_plan('SELECT FROM samples p JOIN areas a ON ' || expr) AS uses_tree
FROM (VALUES ('ST_DWithin(p.g,a.g,p.id)'),('ST_DWithin(p.g,a.g,-1)'),
             ('ST_DWithin(p.g,a.g,1e100)'),
             ('ST_DWithin(p.g,a.g,''Infinity'')'),('ST_DWithin(p.g,a.g,''NaN'')')) v(expr) ORDER BY expr;
SELECT pg_temp.spatial_plan('SELECT FROM samples p JOIN untyped a ON ST_Covers(a.g,p.g)') AS unconstrained,
       pg_temp.spatial_plan('SELECT FROM samples p JOIN other_srid a ON ST_DWithin(p.g,a.g,1)') AS mixed;
CREATE TEMP TABLE islands(id int,g geometry(MultiPolygon,4326));
INSERT INTO islands SELECT id,ST_Multi(g) FROM areas;
ANALYZE islands;
SELECT tree,agrees FROM pg_temp.check_pairs(
  'SELECT p.id AS pid,a.id AS aid FROM samples p JOIN islands a ON a.g && p.g AND ST_Covers(a.g,p.g)');
CREATE TEMP TABLE geog(id int,g geography(Point,4326));
SELECT pg_temp.spatial_plan('SELECT FROM geog a JOIN geog b ON ST_DWithin(a.g,b.g,5)') AS geodetic;
SET plan_cache_mode = force_generic_plan;
PREPARE radius_join(float8) AS SELECT FROM samples p JOIN areas a ON ST_DWithin(p.g,a.g,$1);
SELECT pg_temp.spatial_plan('EXECUTE radius_join(5)') AS generic_radius;
DEALLOCATE radius_join;
-- More than one candidate batch per probe. Most lines lie inside a hole.
CREATE TEMP TABLE rings (g geometry(Polygon,4326));
CREATE TEMP TABLE lines (g geometry(LineString,4326));
INSERT INTO rings SELECT g FROM areas CROSS JOIN generate_series(1,130) WHERE id=0;
INSERT INTO lines SELECT ST_SetSRID(ST_MakeLine(ST_Point(3,3),
  ST_Point(CASE WHEN i%10=0 THEN 8 ELSE 4 END,4)),4326) FROM generate_series(1,150) i;
ANALYZE rings;
ANALYZE lines;
CREATE FUNCTION pg_temp.batched_join(OUT batched boolean, OUT late boolean)
LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON)
    SELECT * FROM lines l JOIN rings r ON ST_Intersects(l.g,r.g)' INTO p;
  p := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  batched := (p->>'Box Candidates')::int = 19500 AND (p->>'Candidate Batches')::int > 150;
  late := (p->>'Exact Predicate Tests')::int = 19500 AND (p->>'Joined Tuples Formed')::int = 1950;
END $$;
SELECT * FROM pg_temp.batched_join();
-- Reuse the large polygon across consecutive exact line intersections.
CREATE TEMP TABLE probe_cells(g geometry(Polygon,3857));
CREATE TEMP TABLE build_lines(g geometry(LineString,3857));
INSERT INTO probe_cells SELECT ST_Buffer(ST_SetSRID(ST_Point((i%7)*0.05,0),3857),10,64)
  FROM generate_series(1,512) i;
INSERT INTO build_lines SELECT ST_SetSRID(ST_MakeLine(ST_Point(x,y),ST_Point(x+0.12,y+0.18)),3857)
  FROM generate_series(-9,9,2) x, generate_series(-9,9,2) y;
ALTER TABLE probe_cells ALTER g SET STATISTICS 1;
ALTER TABLE build_lines ALTER g SET STATISTICS 1;
ANALYZE probe_cells;
ANALYZE build_lines;
CREATE FUNCTION pg_temp.reuses_polygon() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT count(*) FROM build_lines l JOIN probe_cells c
    ON ST_Intersects(l.g,c.g)' INTO p;
  RETURN jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")')
    ->'Plans'->0->>'Relation Name' = 'probe_cells';
END $$;
SELECT pg_temp.reuses_polygon() AS polygon_probe;
-- Spilled projected rows can fail the exact test using just a retained key.
ALTER TABLE lines ADD COLUMN payload text;
ALTER TABLE rings ADD COLUMN payload text;
UPDATE lines SET payload = repeat('l',1200);
UPDATE rings SET payload = repeat('r',1200);
ANALYZE lines;
ANALYZE rings;
SET work_mem = '64kB';
CREATE TEMP VIEW spill_pairs AS SELECT md5(l.payload || r.payload) AS payload
  FROM lines l JOIN rings r ON ST_Intersects(l.g,r.g);
CREATE FUNCTION pg_temp.spill_reads() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE spill_pairs' INTO p;
  p := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  RETURN (p->>'Spilled Key Rechecks')::int > 0 AND (p->>'Spill Payload Reads')::int > 0
    AND (p->>'Spill Payload Reads')::int < (p->>'Exact Predicate Tests')::int / 2;
END $$;
SELECT pg_temp.spill_reads() AS deferred_reads, agrees FROM pg_temp.check_pairs('TABLE spill_pairs');
-- The inverse predicates delegate the edge and vertex cases to PostGIS.
SELECT array_agg(p.id ORDER BY p.id) FILTER (WHERE ST_Within(p.g,a.g)) AS within,
       array_agg(p.id ORDER BY p.id) AS covered_by
FROM samples p JOIN areas a ON ST_CoveredBy(p.g,a.g) WHERE a.id=0;
SELECT tree,agrees FROM pg_temp.check_pairs(
  'SELECT p.id FROM samples p WHERE NOT EXISTS (SELECT FROM islands a WHERE ST_CoveredBy(p.g,a.g))');
SELECT tree,agrees FROM pg_temp.check_pairs(
  'SELECT a.id FROM islands a WHERE NOT EXISTS (SELECT FROM samples p WHERE ST_Within(p.g,a.g))');
SELECT pg_temp.spatial_plan('SELECT FROM samples p JOIN untyped a ON ST_CoveredBy(p.g,a.g)') AS unconstrained,
       pg_temp.spatial_plan('SELECT FROM samples p JOIN other_srid a ON ST_Within(p.g,a.g)') AS mixed;
-- One hit on every rectangle, followed by many hits on one polygon.
SET work_mem='4MB';
CREATE TEMP TABLE prep_points(g geometry(Point,4326));
INSERT INTO prep_points SELECT ST_SetSRID(ST_Point(i*20+1,1),4326) FROM generate_series(0,64) i;
INSERT INTO prep_points SELECT 'SRID=4326;POINT(1 1)' FROM generate_series(1,640);
ANALYZE prep_points;
CREATE FUNCTION pg_temp.hot_polygon() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON)
    SELECT a.id FROM areas a JOIN prep_points p ON ST_Covers(a.g,p.g)' INTO p;
  p := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  RETURN (p->>'Prepared Build Rows')::int = 1 AND (p->>'Prepared Bytes')::bigint > 0
    AND (p->>'Prepared Predicate Tests')::int = 640 AND (p->>'Exact Predicate Tests')::int = 65;
END $$;
SELECT pg_temp.hot_polygon() AS prepares_reused_polygon;
-- Repeat endpoint, crossing line, shared edge and overlapping polygon cases
-- at separated sites so that each topology predicate rejects most box pairs.
CREATE TEMP TABLE topo_left(id int,g geometry(Geometry,4326));
CREATE TEMP TABLE topo_right(id int,g geometry(Geometry,4326));
INSERT INTO topo_left SELECT id,ST_Translate(g,20*i,0) FROM generate_series(1,32)i,
  (VALUES (1,'SRID=4326;LINESTRING(0 0,4 0)'::geometry),
          (2,ST_MakeEnvelope(0,10,4,14,4326))) v(id,g);
INSERT INTO topo_right SELECT id,ST_Translate(g,20*i,0) FROM generate_series(1,32)i,
  (VALUES (1,'SRID=4326;LINESTRING(4 0,5 1)'::geometry),
          (2,'SRID=4326;LINESTRING(2 -1,2 1)'::geometry),
          (3,ST_MakeEnvelope(4,10,6,14,4326)),(4,ST_MakeEnvelope(2,10,6,14,4326))) v(id,g);
INSERT INTO topo_right VALUES (5,NULL),(6,'SRID=4326;LINESTRING EMPTY');
ANALYZE topo_left;
ANALYZE topo_right;
SELECT pred,tree,checks BETWEEN 1 AND 500 AS rechecked,agrees
FROM (VALUES ('ST_Touches'),('ST_Crosses'),('ST_Overlaps')) v(pred),
LATERAL pg_temp.check_pairs(format('SELECT a.id AS aid,b.id AS bid FROM topo_left a
  JOIN topo_right b ON %s(a.g,b.g)',pred)) ORDER BY pred;
SELECT pg_temp.spatial_plan('SELECT FROM topo_left a JOIN untyped b ON ST_Touches(a.g,b.g)') AS untyped,
       pg_temp.spatial_plan('SELECT FROM topo_left a JOIN other_srid b ON ST_Crosses(a.g,b.g)') AS mixed;
CREATE TEMP TABLE topo_z(g geometry(LineStringZ,4326));
SELECT pg_temp.spatial_plan('SELECT FROM topo_z a JOIN topo_right b ON ST_Overlaps(a.g,b.g)') AS uses_z;
-- Duplicate preserved rows and crossing probe boxes, in a spilled semi join.
SET work_mem='64kB';
SET seq_page_cost=0.01;
CREATE TEMP TABLE semi_rows(id int,g geometry(Point,4326),payload text);
CREATE TEMP TABLE semi_shapes(g geometry(Geometry,4326));
INSERT INTO semi_rows SELECT i%250,ST_SetSRID(ST_Point(i%500,0),4326),repeat((i%17)::text,600)
  FROM generate_series(1,2000)i;
INSERT INTO semi_rows VALUES (-1,NULL,'null'),(-1,'SRID=4326;POINT EMPTY','empty');
INSERT INTO semi_shapes SELECT g FROM semi_rows WHERE id%3=0;
INSERT INTO semi_shapes SELECT ST_MakeEnvelope(80,-1,420,1,4326) FROM generate_series(1,4);
ANALYZE semi_rows;
ANALYZE semi_shapes;
CREATE TEMP VIEW semi_hits AS SELECT a.id,md5(a.payload) AS h FROM semi_rows a WHERE EXISTS
  (SELECT FROM semi_shapes b WHERE ST_Intersects(a.g,b.g));
SELECT tree,agrees FROM pg_temp.check_pairs('TABLE semi_hits');
CREATE FUNCTION pg_temp.semi_strategy() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE semi_hits' INTO p;
  p := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  RETURN p->>'Join Type'='Semi' AND (p->>'Spatial Partitions')::int > 1 AND (p->>'Spilled Rows')::int > 0
    AND (p->>'Exact Predicate Tests')::int = 1580 AND (p->>'Box Candidates')::int > 1580;
END $$;
SELECT pg_temp.semi_strategy() AS semi_stops_after_match;
TRUNCATE semi_shapes;
SELECT count(*) AS empty_inner FROM semi_hits;
-- After the first probe matches the block, later probes would divide by zero.
CREATE TEMP VIEW early_semi AS SELECT FROM anti_keys a WHERE EXISTS (
  SELECT FROM anti_probes p WHERE 10 / p.id > 0 AND ST_Intersects(a.g,p.g));
SELECT pg_temp.spatial_plan('TABLE early_semi') AS uses_tree, count(*) AS matched FROM early_semi;
-- LIMIT also stops before a later preserved row's filter would raise.
SELECT 1 AS first_match FROM anti_probes p WHERE 10 / p.id > 0 AND EXISTS
  (SELECT FROM anti_keys a WHERE ST_Intersects(a.g,p.g)) LIMIT 1;
RESET seq_page_cost;
-- A strictly interior endpoint of an open XY line proves a hit.
-- Repeat keys in both directions, with duplicates and scalar rechecks.
SET work_mem='16MB';
CREATE TEMP TABLE roads(id int, g geometry(LineString,4326));
INSERT INTO roads
SELECT i,ST_SetSRID(ST_MakeLine(ST_Point(20*(1+i%64)+1,1),ST_Point(20*(1+i%64)+9,9)),4326)
FROM generate_series(1,2000) i;
INSERT INTO roads VALUES
  (-1,NULL),(-2,'SRID=4326;LINESTRING EMPTY'),
  (-3,'SRID=4326;LINESTRING(19 4,29 4)'), -- passes through
  (-4,'SRID=4326;LINESTRING(19 0,20 0)'), -- vertex
  (-5,'SRID=4326;LINESTRING(19 9,20 8,20.5 8)'), -- edge
  (-6,'SRID=4326;LINESTRING(19 7.5,20.1 9)'), -- boxes only
  (-7,'SRID=4326;LINESTRING(19 7,21 7,19 7)'),
  (-8,'SRID=4326;LINESTRING(19 0,21 1)'),
  (-8,'SRID=4326;LINESTRING(19 0,21 1)');
INSERT INTO roads SELECT 0,'SRID=4326;LINESTRING(3 3,4 4)' FROM generate_series(1,32);
INSERT INTO roads SELECT 1,ST_Segmentize('SRID=4326;LINESTRING(21 1,29 9)'::geometry,0.005);
ANALYZE roads;
SELECT tree,prepared,checks>0 AS rechecked,agrees FROM pg_temp.check_pairs(
  'SELECT a.id AS aid,r.id AS rid FROM areas a JOIN roads r ON ST_Intersects(a.g,r.g)');
SET vexec.batch_format=arrow;
SELECT tree,prepared,checks>0 AS rechecked,agrees FROM pg_temp.check_pairs(
  'SELECT a.id AS aid,r.id AS rid FROM areas a JOIN roads r ON ST_Intersects(r.g,a.g)');
RESET vexec.batch_format;
-- A semi join packs the roads. Each of two cells spans several batches.
-- A third probe has one candidate outside its triangle. It must not use
-- an earlier cell's test. A hole in areas also requires native evaluation.
INSERT INTO roads SELECT i,'SRID=4326;LINESTRING(21 1,22 2)' FROM generate_series(1,300) i;
INSERT INTO roads SELECT i,'SRID=4326;LINESTRING(41 1,42 2)' FROM generate_series(1,300) i;
INSERT INTO areas VALUES (100,'SRID=4326;POLYGON((0 10,0 12,2 10,0 10))');
INSERT INTO roads VALUES (100,'SRID=4326;LINESTRING(1.5 11.5,2 12)');
ANALYZE roads;
ANALYZE areas;
CREATE TEMP VIEW road_hits AS SELECT r.id FROM roads r WHERE EXISTS
  (SELECT FROM areas a WHERE ST_Intersects(r.g,a.g));
SELECT tree,prepared,checks>0 AS rechecked,agrees FROM pg_temp.check_pairs('TABLE road_hits');
CREATE FUNCTION pg_temp.probe_batches() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE road_hits' INTO p;
  p := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  RETURN (p->>'Prepared Probe Rows')::int >= 2 AND (p->>'Prepared Predicate Tests')::int >= 600;
END $$;
SELECT pg_temp.probe_batches() AS reused_probes;
-- Limit a global polygon index to the current line extent. Statistics
-- predate an outlying line. Its far endpoint and both duplicates matter.
CREATE TEMP TABLE local_lines (id int, g geometry(LineString,4326));
INSERT INTO local_lines SELECT i,ST_SetSRID(ST_MakeLine(ST_Point(i%5+0.1,0.2),
  ST_Point(i%5+0.9,0.8)),4326) FROM generate_series(1,4096) i;
ANALYZE local_lines;
INSERT INTO local_lines VALUES (0,'SRID=4326;LINESTRING(4 0.1,16 0.2)'),
  (0,'SRID=4326;LINESTRING(4 0.1,16 0.2)'),(-1,NULL),(-2,'SRID=4326;LINESTRING EMPTY');
CREATE TEMP VIEW local_pairs AS SELECT l.id AS lid,c.id AS cid
  FROM local_lines l JOIN extent_cell c ON ST_Intersects(l.g,c.g);
CREATE FUNCTION pg_temp.line_extent() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE local_pairs' INTO p;
  RETURN jsonb_path_exists(p,'$.** ? (@."Custom Plan Provider" == "SpatialExtentFilter" && @."Extent Index Searches" == 1)');
END $$;
SELECT pg_temp.line_extent() AS indexed_extent;
SELECT tree,prepared,agrees FROM pg_temp.check_pairs('TABLE local_pairs');
-- A full batch of local lines can prune a larger indexed relation.
SET vexec.min_rows=10000;
SELECT pg_temp.line_extent() AS below_threshold;
SET vexec.min_rows=20000;
SELECT pg_temp.line_extent() AS both_small;
SET vexec.min_rows=1;
SET work_mem='1MB';
SELECT pg_temp.line_extent() AS tight_budget;
SET work_mem='16MB';
-- Require the same 2-D operator in the chosen index. Neither a partial
-- index nor an ND overlap can supply this unrestricted runtime search.
DROP INDEX extent_cell_g_idx;
CREATE INDEX partial_cell ON extent_cell USING spgist(g) WHERE id < 0;
CREATE INDEX nd_cell ON extent_cell USING spgist(g spgist_geometry_ops_nd);
SELECT pg_temp.line_extent() AS unsuitable_index;
CREATE INDEX sp_cell ON extent_cell USING spgist(g);
SELECT pg_temp.line_extent() AS spgist_extent;
SELECT tree,prepared,agrees FROM pg_temp.check_pairs('TABLE local_pairs');
SET vexec.mode=off;
CREATE TEMP TABLE sp_reference AS TABLE regional_counts;
SET vexec.mode=auto;
SELECT NOT EXISTS ((TABLE regional_counts EXCEPT ALL TABLE sp_reference)
  UNION ALL (TABLE sp_reference EXCEPT ALL TABLE regional_counts)) AS spgist_points;
SET work_mem='1MB';
SELECT pg_temp.line_extent() AS spgist_tight_budget;
RESET work_mem;
-- One interval per four-vertex triangle, plus a component with split ranges.
SET work_mem='16MB';
TRUNCATE islands;
INSERT INTO islands
SELECT i,ST_Translate(ST_Collect(g),100*i,0) FROM generate_series(1,64) i,
 (SELECT ST_Translate('SRID=4326;POLYGON((0 0,0 1,1 0,0 0))'::geometry,2*j,0) g
    FROM generate_series(0,31) j
  UNION ALL SELECT ST_Buffer('SRID=4326;POINT(70 0)'::geometry,2,9)) s GROUP BY i;
CREATE TEMP TABLE island_points(id int,g geometry(Point,4326));
INSERT INTO island_points SELECT j,ST_SetSRID(ST_Point(100*i+j*2+0.25,0.25),4326)
  FROM generate_series(1,64)i,generate_series(0,36) j;
ANALYZE islands;
ANALYZE island_points;
SELECT tree,prepared,agrees FROM pg_temp.check_pairs(
  'SELECT a.id AS aid,p.id AS pid FROM islands a JOIN island_points p ON ST_Contains(a.g,p.g)');
-- No open line has an interior endpoint. Exercise middle and quarter
-- vertices, repeated closing vertices, a collapsed line and a boundary.
TRUNCATE roads;
INSERT INTO roads
SELECT j,ST_Translate(ST_SetSRID(wkt::geometry,4326),20*i,0)
  FROM generate_series(1,64)i,generate_series(1,8) j,
  (VALUES ('LINESTRING(-1 2,4 2,9 2)'),
          ('LINESTRING(-1 3,2 4,-1 4,-1 6,-1 7)'),
          ('LINESTRING(-1 3,-1 4,-1 5,2 6,-1 3)'),
          ('LINESTRING(3 4,-1 5,-1 3,3 4,3 4)'),
          ('LINESTRING(1 1,1 1,1 1)'),
          ('LINESTRING(-1 0,0 0,-1 0)')) v(wkt);
ANALYZE roads;
SELECT tree,prepared,checks BETWEEN 1024 AND 1300 AS rechecked,agrees
FROM pg_temp.check_pairs('SELECT a.id AS aid,r.id AS rid FROM areas a
  JOIN roads r ON ST_Intersects(r.g,a.g)');
-- All boxes overlap these diamonds. Prove misses along a diagonal,
-- around a corner and on a path that needs two different axes.
-- Opposite outside vertices, edge contact and rounded ties require care.
TRUNCATE areas,roads;
INSERT INTO areas SELECT i,
  ST_Translate('SRID=4326;POLYGON((0 4,4 8,8 4,4 0,0 4))'::geometry,20*i,0)
  FROM generate_series(1,64) i;
INSERT INTO roads
SELECT j,ST_Translate(ST_SetSRID(wkt::geometry,4326),20*i,0)
  FROM generate_series(1,64)i,generate_series(1,8) j,
  (VALUES ('LINESTRING(0 1,1 2)'), ('LINESTRING(-1 3,-1 0,1 1)'),
          ('LINESTRING(-1 6,-1 9,6 9)'), ('LINESTRING(0 1,8 7)'),
          ('LINESTRING(0 1,8 7,0 1)'), ('LINESTRING(0 1,1 3)'),
          ('LINESTRING(0 1,1 2.9999999999999996)')) v(wkt);
ANALYZE areas;
ANALYZE roads;
SELECT tree,prepared,checks BETWEEN 1500 AND 2300 AS rechecked,agrees
FROM pg_temp.check_pairs('SELECT a.id AS aid,r.id AS rid FROM areas a
  JOIN roads r ON ST_Intersects(a.g,r.g)');
SET vexec.batch_format=arrow;
SELECT tree,prepared,agrees FROM pg_temp.check_pairs('SELECT r.id FROM roads r
  WHERE NOT EXISTS (SELECT FROM areas a WHERE ST_Intersects(r.g,a.g))');
RESET vexec.batch_format;
-- Split chains cross the ray at a shared Y, in both ring directions.
-- The large translation puts several vertices in one float interval.
TRUNCATE areas,roads;
INSERT INTO areas
SELECT i,ST_Translate(CASE WHEN i%2=0 THEN g ELSE ST_Reverse(g) END,
  CASE WHEN i>32 THEN 1e9 ELSE 0 END+20*i,0)
FROM generate_series(1,64) i,
  (SELECT ST_Segmentize('SRID=4326;POLYGON((0 4,4 8,8 4,4 0,0 4))'::geometry,0.2) g) q;
INSERT INTO roads
SELECT j,ST_Translate(ST_SetSRID(wkt::geometry,4326),
  CASE WHEN i>32 THEN 1e9 ELSE 0 END+20*i,0)
FROM generate_series(1,64) i,generate_series(1,8) j,
  (VALUES ('LINESTRING(2 4,3 4)'),('LINESTRING(1 1,1 2)'),
          ('LINESTRING(4 8,4 9)'),('LINESTRING(2 6,3 7)'),
          ('LINESTRING(0 5,1 5.00000001)'),('LINESTRING(0 5,1 4.99999999)')) v(wkt);
ANALYZE areas;
ANALYZE roads;
SELECT tree,prepared,checks>0 AS rechecked,agrees
FROM pg_temp.check_pairs('SELECT a.id AS aid,r.id AS rid FROM areas a
  JOIN roads r ON ST_Intersects(r.g,a.g)');
-- Reuse each toasted line across two candidate batches. Alternate cached
-- and inline probes, including boundary rechecks and rows with no hits.
TRUNCATE areas,roads;
ALTER TABLE roads ALTER COLUMN g SET STORAGE EXTERNAL;
INSERT INTO areas SELECT i,ST_MakeEnvelope(0,0,8,8,4326)
  FROM generate_series(1,70)i;
INSERT INTO roads SELECT i,ST_SetSRID(
  CASE i%5 WHEN 2 THEN ST_Segmentize('LINESTRING(1 2,7 2)'::geometry,0.01)
           WHEN 1 THEN 'LINESTRING(1 3,2 3)'::geometry
           WHEN 0 THEN ST_Segmentize('LINESTRING(-1 0,9 0)'::geometry,0.01)
           WHEN 3 THEN 'LINESTRING(-4 0,-2 1)'::geometry
           ELSE NULL END,4326) FROM generate_series(1,250)i;
ANALYZE areas;
ANALYZE roads;
CREATE TEMP VIEW toasted_pairs AS SELECT a.id AS aid,r.id AS rid,ST_NPoints(r.g) AS n
  FROM areas a JOIN roads r ON ST_Intersects(a.g,r.g);
CREATE FUNCTION pg_temp.probe_reuse() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE toasted_pairs' INTO p;
  p := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  RETURN (p->>'Detoasted Probe Rows')::int=100 AND (p->>'Candidate Batches')::int=300;
END $$;
SELECT pg_temp.probe_reuse() AS once_per_probe;
SELECT tree,prepared,checks>0 AS rechecked,agrees FROM pg_temp.check_pairs('TABLE toasted_pairs');
SET vexec.batch_format=arrow;
SELECT tree,prepared,agrees FROM pg_temp.check_pairs('TABLE toasted_pairs');
RESET vexec.batch_format;
RESET work_mem;
