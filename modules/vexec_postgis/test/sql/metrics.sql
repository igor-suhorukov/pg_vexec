-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP 1
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS postgis;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TABLE metric_geoms(i int,g geometry);
INSERT INTO metric_geoms SELECT ordinality,g::geometry FROM unnest(ARRAY[
 'POINT EMPTY','LINESTRING EMPTY','POLYGON EMPTY','MULTIPOLYGON EMPTY',
 'POINT ZM(1 2 3 4)','LINESTRING(0 0,10 10,20 0)',
 'POLYGON((0 0,10 0,10 10,0 10,0 0),(1 1,2 1,2 2,1 1))',
 'POLYGON((0 0,1e308 0,1e308 1e308,0 1e308,0 0))',
 'POLYGON((0 0,1e-150 0,1e-150 1e-150,0 1e-150,0 0))',
 'POLYGON((0 0,NaN 0,10 10,0 10,0 0))',
 'CIRCULARSTRING(0 0,1 1,2 0)',
 'CURVEPOLYGON(CIRCULARSTRING(0 0,1 1,2 0,1 -1,0 0))',
 'GEOMETRYCOLLECTION(POINT(1 2),POLYGON((0 0,10 0,0 10,0 0)))',
 'TRIANGLE((0 0,10 0,0 10,0 0))',
 'TIN(((0 0,10 0,0 10,0 0)))',
 'POLYHEDRALSURFACE(((0 0 0,10 0 0,0 10 0,0 0 0)))'
]) WITH ORDINALITY t(g,ordinality);
INSERT INTO metric_geoms VALUES(99,NULL);
INSERT INTO metric_geoms SELECT 98,ST_MakePoint('Infinity'::float8,'-Infinity'::float8);
-- Large, toasted values and nonintegral rings exercise shared detoast/count.
INSERT INTO metric_geoms SELECT i+100,ST_Buffer(ST_Point(i,i),500,256) FROM generate_series(1,40) i;
INSERT INTO metric_geoms SELECT 200,ST_Collect(ST_Point(i,i)) FROM generate_series(1,10000) i;
CREATE FUNCTION metric_result(q text,m text,f text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
 PERFORM set_config('vexec.mode',m,true);
 PERFORM set_config('vexec.batch_format',f,true);
 EXECUTE 'SELECT string_agg(t::text,'','' ORDER BY t::text COLLATE "C") FROM ('||q||') t' INTO r;
 RETURN r;
EXCEPTION WHEN OTHERS THEN RETURN SQLSTATE||':'||SQLERRM;
END $$;
DO $$
DECLARE q text;f text;m text;p jsonb;
BEGIN
 IF (SELECT count(*) FROM metric_geoms)<>59 THEN RAISE EXCEPTION 'incomplete metrics corpus'; END IF;
 FOREACH q IN ARRAY ARRAY[
  'SELECT i,encode(float8send(ST_Area(g)),''hex'') a,ST_NPoints(g) n FROM metric_geoms',
  'SELECT i,ST_NPoints(g) n,encode(float8send(ST_Area(g)),''hex'') a FROM metric_geoms',
  'WITH m AS MATERIALIZED (SELECT i,ST_Area(g) a,ST_NPoints(g) n FROM metric_geoms) SELECT i,encode(float8send(a),''hex'') a,n FROM m',
  'WITH m AS MATERIALIZED (SELECT i,ST_Area(g) a,ST_NPoints(g) n FROM metric_geoms WHERE i>=100) SELECT i,encode(float8send(a),''hex'') a,n FROM m',
  'SELECT i,ST_NPoints(g) FROM metric_geoms',
  'SELECT i,ST_Area(g) FROM metric_geoms WHERE ST_NPoints(g)>10 LIMIT 3',
  'SELECT sum(ST_Area(g)),max(ST_NPoints(g)) FROM metric_geoms WHERE i>=100',
  'SELECT i,CASE WHEN ST_NPoints(g)>0 THEN ST_Area(g) END FROM metric_geoms',
  'SELECT i,CASE WHEN i%2=0 THEN ST_Area(g) END,CASE WHEN i%3=0 THEN ST_NPoints(g) END,ST_Area(g),ST_NPoints(g) FROM metric_geoms'] LOOP
  FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
   FOREACH m IN ARRAY ARRAY['auto','force'] LOOP
    IF metric_result(q,'off',f) IS DISTINCT FROM metric_result(q,m,f) THEN
     RAISE EXCEPTION 'metrics mismatch: %, %, %',q,m,f;
    END IF;
   END LOOP;
  END LOOP;
 END LOOP;
 SET LOCAL vexec.mode=force;
 EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT sum(ST_Area(g)),max(ST_NPoints(g)) FROM metric_geoms WHERE i>=100' INTO p;
 IF coalesce((p->0->'Plan'->>'Values Decoded')::int,0)<>41 OR
    coalesce((p->0->'Plan'->>'Decoded Values Reused')::int,0)<>41 OR
    p::text NOT LIKE '%st_area%' THEN RAISE EXCEPTION 'missing shared metrics: %',p; END IF;
END $$;

INSERT INTO metric_geoms VALUES
 (201, 'MULTILINESTRING((0 0,3 4),(1 1,1 1,7 9))'),
 (202, 'MULTILINESTRING EMPTY'),
 (203, 'LINESTRING Z(0 0 0,3 4 12)'),
 (204, 'LINESTRING M(0 0 2,3 4 9)'),
 (205, 'LINESTRING(1e308 0,-1e308 1)'),
 (206, 'LINESTRING(NaN 0,1 2)');
INSERT INTO metric_geoms
SELECT 207, ST_MakeLine(ST_MakePoint(n, sin(n)) ORDER BY n)
FROM generate_series(1, 4096) AS gs(n);

DO $$
DECLARE
 q text := 'SELECT i, encode(float8send(ST_Length(g)),''hex'') FROM metric_geoms';
 f text;
 p jsonb;
BEGIN
 FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
  IF metric_result(q,'off',f) IS DISTINCT FROM metric_result(q,'force',f) THEN
   RAISE EXCEPTION 'line length mismatch in %', f;
  END IF;
  SET LOCAL vexec.mode = force;
  PERFORM set_config('vexec.batch_format',f,true);
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON)
           SELECT sum(ST_Length(g)) FROM metric_geoms' INTO p;
  IF p::text NOT LIKE '%st_length%' OR p::text NOT LIKE '%Values Decoded%' THEN
   RAISE EXCEPTION 'missing decoded line length in %: %', f, p;
  END IF;
 END LOOP;
END $$;


CREATE TABLE metric_points(i int, a geometry(Point,4326), b geometry(Point,4326));
INSERT INTO metric_points VALUES
 (1, 'SRID=4326;POINT(0 0)', 'SRID=4326;POINT(3 4)'),
 (2, 'SRID=4326;POINT(1 2)', 'SRID=4326;POINT(1 2)'),
 (3, 'SRID=4326;POINT EMPTY', 'SRID=4326;POINT(3 4)'),
 (4, 'SRID=4326;POINT(0 0)', 'SRID=4326;POINT EMPTY'),
 (5, 'SRID=4326;POINT EMPTY', 'SRID=4326;POINT EMPTY'),
 (6, NULL, 'SRID=4326;POINT(3 4)'),
 (7, 'SRID=4326;POINT(0 0)', NULL),
 (8, 'SRID=4326;POINT(-1e308 0)', 'SRID=4326;POINT(1e308 0)'),
 (9, 'SRID=4326;POINT(0 0)', 'SRID=4326;POINT(1e-162 1e-162)'),
 (10, 'SRID=4326;POINT(0 0)', ST_SetSRID(ST_MakePoint('Infinity'::float8, 1), 4326));
DO $$
DECLARE
 q text := 'SELECT i, encode(float8send(ST_Length(ST_MakeLine(a,b))),''hex'') FROM metric_points';
 f text;
 p jsonb;
BEGIN
 FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
  IF metric_result(q,'off',f) IS DISTINCT FROM metric_result(q,'force',f) THEN
   RAISE EXCEPTION 'point pair length mismatch in %', f;
  END IF;
  SET LOCAL vexec.mode = force;
  PERFORM set_config('vexec.batch_format',f,true);
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON)
           SELECT ST_Length(ST_MakeLine(a,b)) FROM metric_points' INTO p;
  IF p::text NOT LIKE '%"Kernel Steps": 1%' THEN
   RAISE EXCEPTION 'missing point pair length kernel in %: %', f, p;
  END IF;
 END LOOP;
END $$;
DROP TABLE metric_points;

-- Reject mismatched types and SRIDs in SPI, then subdivide through CTAS.
-- Compare binary results to preserve duplicate pieces and exact coordinates.
CREATE TEMP TABLE metric_polys(g geometry(Polygon,4326));
DO $$
DECLARE
 m text;
 bad text;
 native bytea[];
 pieces bytea[];
 p jsonb;
BEGIN
 FOREACH m IN ARRAY ARRAY['off','auto','force'] LOOP
  PERFORM set_config('vexec.mode',m,true);
  SET LOCAL vexec.min_rows=10000;
  TRUNCATE metric_polys;
  FOREACH bad IN ARRAY ARRAY['SRID=4326;POINT(0 0)','SRID=3857;POLYGON EMPTY'] LOOP
   BEGIN
    EXECUTE format('INSERT INTO metric_polys VALUES (%L)',bad);
    RAISE EXCEPTION 'accepted mismatched geometry in %',m;
   EXCEPTION WHEN invalid_parameter_value THEN NULL;
   END;
  END LOOP;
  INSERT INTO metric_polys VALUES (ST_Buffer('SRID=4326;POINT(0 0)'::geometry,1,16));
  INSERT INTO metric_polys SELECT g FROM metric_polys;
  INSERT INTO metric_polys VALUES (NULL);
  EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON,TIMING OFF) CREATE TEMP TABLE metric_parts AS
           SELECT ST_Subdivide(g,10) AS g FROM metric_polys' INTO p;
  IF p->0->'Plan'->>'Node Type' IS DISTINCT FROM 'ProjectSet' OR
     (m='force' AND p::text NOT LIKE '%VecScan%') THEN
   RAISE EXCEPTION 'unexpected subdivision plan in %: %',m,p;
  END IF;
  SELECT array_agg(ST_AsEWKB(g) ORDER BY ST_AsEWKB(g)) INTO pieces FROM metric_parts;
  IF m='off' THEN
   native := pieces;
   IF coalesce(cardinality(native),0)<=2 THEN RAISE EXCEPTION 'missing pieces'; END IF;
  ELSIF pieces IS DISTINCT FROM native THEN
   RAISE EXCEPTION 'subdivision results differ in %',m;
  END IF;
  DROP TABLE metric_parts;
 END LOOP;
END $$;
DROP TABLE metric_polys;
DROP FUNCTION metric_result(text,text,text);
DROP TABLE metric_geoms;
RESET vexec.mode;
RESET vexec.batch_format;
