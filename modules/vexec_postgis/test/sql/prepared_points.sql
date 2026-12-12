-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS postgis;
RESET client_min_messages;
CREATE FUNCTION pip_answer(q text,mode text,fmt text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE result text;
BEGIN
  PERFORM set_config('vexec.mode',mode,true);
  PERFORM set_config('vexec.batch_format',fmt,true);
  BEGIN
    EXECUTE format('SELECT md5(coalesce(string_agg(x::text,'','' ORDER BY x::text COLLATE "C"),'''')) FROM (%s)x',q) INTO result;
  EXCEPTION WHEN OTHERS THEN result:=SQLSTATE||': '||SQLERRM;
  END;
  RETURN result;
END $$;
CREATE TABLE pip_inputs(id int,g geometry);
INSERT INTO pip_inputs SELECT id,ST_SetSRID(g,4326) FROM geoms
 WHERE GeometryType(g) IN ('POINT','MULTIPOINT','GEOMETRYCOLLECTION');
INSERT INTO pip_inputs VALUES
 (1001,NULL),(1002,'SRID=4326;POINT(1 1)'),(1003,'SRID=4326;POINT(3 3)'),
 (1004,'SRID=4326;POINT(0 4)'),(1005,'SRID=4326;POINT(2 3)'),(1006,'SRID=4326;POINT(8 8)'),
 (1007,'SRID=4326;MULTIPOINT((1 1),(7 7))'),
 (1008,'SRID=4326;MULTIPOINT((1 1),(3 3))'),
 (1009,'SRID=4326;MULTIPOINT((1 1),(0 4))'),
 (1010,'SRID=4326;MULTIPOINT((0 4),(8 8))'),
 (1011,'SRID=4326;MULTIPOINT(EMPTY,(1 1))'),
 (1012,'SRID=4326;GEOMETRYCOLLECTION(POINT EMPTY,POINT(1 1),MULTIPOINT((7 7),(1 1)))'),
 (1013,'SRID=4326;GEOMETRYCOLLECTION(POINT(1 1),GEOMETRYCOLLECTION(POINT(7 7)))'),
 (1014,'SRID=4326;GEOMETRYCOLLECTION(POINT(1 1),GEOMETRYCOLLECTION EMPTY)'),
 (1015,'SRID=4326;GEOMETRYCOLLECTION(POINT(1 1),LINESTRING(3 3,4 4))'),
 (1016,'SRID=4326;MULTIPOINT(EMPTY,EMPTY)'),
 (1017,'SRID=4326;POINT(1 1.000000000000001)'),
 (1018,'SRID=4326;POINT Z (1 1 NaN)'),
 (1019,'SRID=4326;MULTIPOINT ZM ((1 1 7 11),(7 7 8 12))');
-- The XY grid, all dimensional variants, holes and outside points.
INSERT INTO pip_inputs SELECT 10000+i,ST_SetSRID(ST_Point((i%21)*0.5,(i/21)*0.5),4326)
FROM generate_series(0,440)i;
INSERT INTO pip_inputs SELECT id+20000,ST_Force3DZ(g,7) FROM pip_inputs WHERE id BETWEEN 10000 AND 10440;
INSERT INTO pip_inputs SELECT id+40000,ST_Force3DM(g,11) FROM pip_inputs WHERE id BETWEEN 10000 AND 10440;
INSERT INTO pip_inputs SELECT id+60000,ST_Force4D(g,7,11) FROM pip_inputs WHERE id BETWEEN 10000 AND 10440;
-- Toasted point sets, including a late outside member.
INSERT INTO pip_inputs SELECT 90001,ST_SetSRID(ST_Collect(array_agg(ST_Point(1+i*1e-6,1+i*1e-6))),4326)
 FROM generate_series(1,1500)i;
INSERT INTO pip_inputs SELECT 90002,ST_SetSRID(ST_Collect(array_agg(ST_Point(CASE WHEN i=1500 THEN 30 ELSE 1+i*1e-6 END,1+i*1e-6))),4326)
 FROM generate_series(1,1500)i;
ANALYZE pip_inputs;
WITH polys(g) AS (VALUES
 ('SRID=4326;POLYGON((0 0,8 0,8 8,0 8,0 0),(2 2,2 6,6 6,6 2,2 2))'::geometry),
 ('SRID=4326;MULTIPOLYGON(((0 0,8 0,8 8,0 8,0 0),(2 2,2 6,6 6,6 2,2 2)),((20 20,28 20,28 28,20 28,20 20)))'),
 ('SRID=4326;POLYGON((0 0,8 8,0 8,8 0,0 0))')),
 dims(g) AS (SELECT g FROM polys UNION ALL SELECT ST_Force3DZ(g,7) FROM polys
 UNION ALL SELECT ST_Force3DM(g,11) FROM polys UNION ALL SELECT ST_Force4D(g,7,11) FROM polys),
 queries(q) AS (
 SELECT format('SELECT id,ST_Intersects(g,%1$L::geometry),ST_Disjoint(g,%1$L::geometry),ST_Contains(%1$L::geometry,g),ST_Within(g,%1$L::geometry),ST_Covers(%1$L::geometry,g),ST_CoveredBy(g,%1$L::geometry) FROM pip_inputs',ST_AsEWKT(g)) FROM dims)
SELECT bool_and(pip_answer(q,'off','postgres')=pip_answer(q,'force','postgres')) AS pg_same,
       bool_and(pip_answer(q,'off','postgres')=pip_answer(q,'force','arrow')) AS arrow_same FROM queries;
-- Positive SRID typmods allow spatial pruning and prepared joins for Z/M
-- point and multipoint inputs too. Boundaries retain original predicates.
CREATE TABLE pip_areas(id int,g geometry(PolygonZM,4326));
CREATE TABLE pip_samples(id int,g geometry(MultiPointZM,4326));
INSERT INTO pip_areas VALUES (1,'SRID=4326;POLYGON ZM ((0 0 1 1,8 0 1 1,8 8 1 1,0 8 1 1,0 0 1 1))');
INSERT INTO pip_areas SELECT i+1,ST_Force4D(ST_MakeEnvelope(i*20,0,i*20+8,8,4326),7,11)
 FROM generate_series(1,64)i;
INSERT INTO pip_samples SELECT i,ST_Force4D(ST_SetSRID(ST_Collect(ST_Point(1,1),ST_Point(1.25,1.5)),4326),7,11)
 FROM generate_series(1,4097)i;
INSERT INTO pip_samples VALUES (5000,'SRID=4326;MULTIPOINT ZM ((1 1 0 0),(0 4 0 0))'),
 (5001,'SRID=4326;MULTIPOINT ZM ((0 4 0 0),(8 8 0 0))');
ANALYZE pip_areas; ANALYZE pip_samples;
SET vexec.min_rows=0;
WITH query(q) AS (VALUES ('SELECT a.id,p.id FROM pip_areas a JOIN pip_samples p ON ST_Contains(a.g,p.g)'))
SELECT pip_answer(q,'off','postgres')=pip_answer(q,'auto','postgres') AS join_same FROM query;
CREATE FUNCTION pip_join_prepared() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
 SET LOCAL vexec.mode=auto;
 EXECUTE 'EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) SELECT a.id,p.id FROM pip_areas a JOIN pip_samples p ON ST_Contains(a.g,p.g)' INTO p;
 RETURN p::text LIKE '%SpatialBoxJoin%' AND
        jsonb_path_exists(p,'$.**."Prepared Predicate Tests" ? (@ > 0)');
END $$;
SELECT pip_join_prepared() AS prepared_zm_join;
CREATE FUNCTION pip_prepared() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
 SET LOCAL vexec.mode=force;
 EXECUTE $q$EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON)
 SELECT id FROM pip_samples WHERE id<5000 AND ST_Contains('SRID=4326;POLYGON ZM ((0 0 1 1,8 0 1 1,8 8 1 1,0 8 1 1,0 0 1 1))'::geometry,g)$q$ INTO p;
 RETURN jsonb_path_exists(p,'$.**."Rows Through Declared Calls" ? (@ >= 4097)') AND
        NOT jsonb_path_exists(p,'$.**."Rows Sent to PostgreSQL" ? (@ > 0)');
END $$;
SELECT pip_prepared() AS prepared_zm_multipoints;
RESET vexec.min_rows;
-- Mixed SRID must raise even for an outside point set.
INSERT INTO pip_inputs VALUES (99999,'SRID=3857;MULTIPOINT((100 100),(101 101))');
WITH queries(q) AS (VALUES
 ('SELECT id,ST_Contains(''SRID=4326;POLYGON((0 0,8 0,8 8,0 8,0 0))''::geometry,g) FROM pip_inputs WHERE id=99999'),
 ('SELECT id,ST_Contains(''SRID=4326;POLYGON((0 0,8 0,8 8,0 8,0 0))''::geometry,g) FROM pip_inputs WHERE id<99999 LIMIT 1'))
SELECT bool_and(pip_answer(q,'off','postgres')=pip_answer(q,'force','arrow')) AS srid_same FROM queries;
-- A polygon literal can see a mix of lines and points in either argument order.
-- Include closed lines, boundary contacts, a hole and a toasted input.
\pset format unaligned
CREATE TEMP TABLE region_ways(id int,g geometry);
INSERT INTO region_ways
SELECT i, 'SRID=4326;LINESTRING(2 3,6 7)' FROM generate_series(1,2048)i;
INSERT INTO region_ways VALUES
 (0,'SRID=4326;LINESTRING(-1 4,5 4,-1 4)'),(0,'SRID=4326;LINESTRING(2 2,2 2)'),
 (1,'SRID=4326;LINESTRING(0 0,0 8)'),(2,'SRID=4326;LINESTRING(-1 4,10 4)'),
 (3,'SRID=4326;LINESTRING Z(1 1 3,2 2 4)'),(4,'SRID=4326;LINESTRING EMPTY'),
 (5,'SRID=4326;POINT(4 4)'),(6,'SRID=4326;MULTIPOINT(0 0,1 4)'),(7,NULL),
 (8,ST_Segmentize('SRID=4326;LINESTRING(1 1,9 9)'::geometry,0.002));
WITH queries(q) AS (VALUES
 ('SELECT id,ST_Intersects(g,ST_MakeEnvelope(0,0,8,8,4326)) FROM region_ways'),
 ('SELECT id FROM region_ways WHERE ST_Intersects(ST_MakeEnvelope(0,0,8,8,4326),g)'),
 ('SELECT id FROM region_ways WHERE ST_Intersects(g,''SRID=4326;POLYGON((0 0,0 8,8 8,8 0,0 0),(1 1,7 1,7 7,1 7,1 1))''::geometry)'))
SELECT bool_and(pip_answer(q,'off','postgres')=pip_answer(q,'force',fmt)) AS region_agrees
FROM queries CROSS JOIN (VALUES ('postgres'),('arrow')) f(fmt);
CREATE FUNCTION pg_temp.region_prepared() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON)
    SELECT id FROM region_ways WHERE ST_Intersects(g,ST_MakeEnvelope(0,0,8,8,4326))' INTO p;
  RETURN jsonb_path_exists(p,'$.**."Rows Through Declared Calls" ? (@ >= 2048)') AND
         jsonb_path_exists(p,'$.**."Rows Sent to PostgreSQL" ? (@ > 0)');
END $$;
SELECT pg_temp.region_prepared() AS lines_and_rechecks;
INSERT INTO region_ways VALUES (9,'SRID=3857;LINESTRING(1 2,3 4)');
WITH q(s) AS (VALUES ('SELECT id FROM region_ways WHERE ST_Intersects(g,ST_MakeEnvelope(0,0,8,8,4326))'))
SELECT pip_answer(s,'off','postgres')=pip_answer(s,'force','arrow') AS line_srid_same FROM q;
-- The sloping left edge lies strictly to the right of both short ways.
-- XY and diagonal projections alone overlap. The second way is closed.
CREATE TEMP TABLE box_ways(id int,g geometry(LineString,4326));
INSERT INTO box_ways SELECT i,CASE WHEN i%2=0
  THEN 'SRID=4326;LINESTRING(1.5 3,1.75 3.2)'::geometry
  ELSE 'SRID=4326;LINESTRING(1.5 3,1.75 3.2,1.5 3)'::geometry END
  FROM generate_series(1,2048)i;
CREATE TEMP VIEW box_hits AS SELECT id FROM box_ways WHERE ST_Intersects(
  ST_Segmentize('SRID=4326;POLYGON((0 0,8 0,6 8,0 0))'::geometry,0.2),g);
CREATE FUNCTION pg_temp.box_prepared() RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) TABLE box_hits' INTO p;
  RETURN jsonb_path_exists(p,'$.**."Rows Through Declared Calls" ? (@ >= 2048)') AND
         NOT jsonb_path_exists(p,'$.**."Rows Sent to PostgreSQL" ? (@ > 0)');
END $$;
SELECT pg_temp.box_prepared() AS box_misses;
-- The envelope touches an edge, crosses the triangle, or contains it.
INSERT INTO box_ways VALUES
  (1,'SRID=4326;LINESTRING(1 4,3 4)'),(2,'SRID=4326;LINESTRING(-1 4,9 4)'),
  (3,'SRID=4326;LINESTRING(-1 9,9 9,9 -1)'),(4,'SRID=4326;LINESTRING(3 4,3 6)');
SELECT bool_and(pip_answer('TABLE box_hits','off','postgres')=
                pip_answer('TABLE box_hits','force',fmt)) AS box_agrees
  FROM (VALUES ('postgres'),('arrow')) v(fmt);
DROP TABLE pip_inputs,pip_areas,pip_samples;
DROP FUNCTION pip_answer(text,text,text),pip_prepared(),pip_join_prepared();
