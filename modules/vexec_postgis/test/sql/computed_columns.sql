-- SPDX-License-Identifier: Apache-2.0
-- A computed geometry is evaluated as a native index runtime key already.
-- Its use in the residual exact predicate can borrow that same value.
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS postgis;
RESET client_min_messages;
CREATE TABLE cc_points(id int,g geometry);
CREATE TABLE cc_lines(id int,g geometry);
INSERT INTO cc_points SELECT i,ST_Point(i%50,i/50) FROM generate_series(1,500) i;
INSERT INTO cc_points VALUES (501,NULL),(502,'POINT EMPTY');
INSERT INTO cc_lines SELECT i,ST_MakeLine(ST_Point(i%50,i/50),ST_Point(i%50+0.25,i/50+0.5))
FROM generate_series(1,1000) i;
INSERT INTO cc_lines VALUES (1001,NULL),(1002,'LINESTRING EMPTY');
ALTER TABLE cc_points ADD buffered geometry(Polygon) GENERATED ALWAYS AS (ST_Buffer(g,2)) STORED;
CREATE INDEX cc_lines_idx ON cc_lines USING gist(g);
ANALYZE cc_points; ANALYZE cc_lines;
CREATE FUNCTION cc_answer(q text,mode text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE result text;
BEGIN
  PERFORM set_config('vexec.mode',mode,true);
  BEGIN
    EXECUTE format('SELECT md5(coalesce(string_agg(x::text, '','' ORDER BY x::text COLLATE "C"),'''')) FROM (%s) x',q) INTO result;
  EXCEPTION WHEN OTHERS THEN result:=SQLSTATE||': '||SQLERRM;
  END;
  RETURN result;
END $$;
CREATE FUNCTION cc_plan(q text,mode text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  PERFORM set_config('vexec.mode',mode,true);
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) '||q INTO p;
  RETURN p;
END $$;
WITH queries(q) AS (VALUES
 ('SELECT p.id,s.id FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,2),s.g)'),
 ('SELECT p.id,s.id FROM cc_points p JOIN cc_lines s ON ST_Contains(p.buffered,s.g)'))
SELECT bool_and(cc_answer(q,'off')=cc_answer(q,'auto')) AS auto_same,
       bool_and(cc_answer(q,'off')=cc_answer(q,'force')) AS force_same FROM queries;
WITH query(q) AS (VALUES ('SELECT count(*) FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,2),s.g)'))
SELECT cc_plan(q,'auto')::text LIKE '%IndexRuntimeKeyReuse%' AS runtime_key,
       jsonb_path_exists(cc_plan(q,'force'),'$.**."Runtime Key Reuses" ? (@ > 0)') AS reused FROM query;
-- Runtime keys are refreshed on each rescan and generic execution.
SET plan_cache_mode=force_generic_plan;
PREPARE cc_query(float8) AS SELECT count(*) FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,$1),s.g);
SET vexec.mode=force;
EXECUTE cc_query(0);
EXECUTE cc_query(NULL);
EXECUTE cc_query(1);
EXECUTE cc_query(2);
DEALLOCATE cc_query;
RESET plan_cache_mode;
RESET vexec.mode;
WITH query(q) AS (VALUES ('SELECT p.id,s.id FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,2),s.g) LIMIT 11'))
SELECT cc_answer(q,'off')=cc_answer(q,'force') AS limit_same FROM query;
-- Errors remain at the original runtime-key evaluation; LIMIT 0 does not
-- evaluate an invalid buffer parameter. Compare SQLSTATE and message too.
WITH queries(q) AS (VALUES
 ('SELECT count(*) FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,2,''endcap=invalid''),s.g)'),
 ('SELECT count(*) FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,2,''endcap=invalid''),s.g) LIMIT 0'))
SELECT bool_and(cc_answer(q,'off') IS NOT DISTINCT FROM cc_answer(q,'force')) AS errors_same FROM queries;
DO $$
DECLARE c SCROLL CURSOR FOR SELECT count(*) FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,2),s.g);
        first_count bigint; last_count bigint;
BEGIN
  SET LOCAL vexec.mode=force;
  OPEN c;
  FETCH FIRST FROM c INTO first_count;
  FETCH LAST FROM c INTO last_count;
  IF first_count IS DISTINCT FROM last_count THEN RAISE EXCEPTION 'scroll changed result'; END IF;
  CLOSE c;
END $$;
SET jit=on;
SET jit_above_cost=0;
WITH query(q) AS (VALUES ('SELECT count(*) FROM cc_points p JOIN cc_lines s ON ST_Contains(ST_Buffer(p.g,2),s.g)'))
SELECT cc_answer(q,'off')=cc_answer(q,'force') AS jit_same FROM query;
RESET jit;
RESET jit_above_cost;
DROP TABLE cc_points,cc_lines;

CREATE TABLE cc_pickups(id int, g geometry(Point,4326));
INSERT INTO cc_pickups
SELECT i, ST_SetSRID(ST_Point((i%250)*0.25,(i/250)*0.25),4326)
FROM generate_series(1,60000) i;
INSERT INTO cc_pickups VALUES (60001,NULL),(60002,'SRID=4326;POINT EMPTY');
CREATE INDEX ON cc_pickups USING gist(g);
CREATE TABLE cc_zones(id int, g geometry(Geometry,4326));
INSERT INTO cc_zones VALUES
  (1,ST_MakeEnvelope(1,1,2,2,4326)),
  (1,ST_MakeEnvelope(10,10,12,12,4326)),
  (2,'SRID=4326;POLYGON((3 3,6 3,6 6,3 6,3 3),(4 4,4 5,5 5,5 4,4 4))'),
  (3,'SRID=4326;LINESTRING(7 7,9 9)'),
  (4,'SRID=4326;POLYGON EMPTY'),
  (5,NULL);
ANALYZE cc_pickups; ANALYZE cc_zones;
SET enable_bitmapscan=off;
-- Each rescan owns its prepared key, even when zone IDs repeat. Test
-- boundary and hole points, a nonpolygon fallback, and unmatched zones.
\pset format unaligned
WITH query(q) AS (VALUES
  ('SELECT z.id AS zone_id, p.id AS pickup_id
      FROM cc_zones z LEFT JOIN cc_pickups p ON ST_Within(p.g,z.g)'))
SELECT cc_answer(q,'off') = cc_answer(q,'auto') AS prepared_same,
       jsonb_path_exists(cc_plan(q,'auto'),'$.**."Prepared Rechecks" ? (@ > 0)') AS reused
FROM query;
RESET enable_bitmapscan;
DROP TABLE cc_pickups,cc_zones;
DROP FUNCTION cc_answer(text,text),cc_plan(text,text);
