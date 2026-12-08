-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS postgis;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TABLE box3d_a AS
 SELECT i id,CASE i%4 WHEN 0 THEN ST_MakePoint(i%19,i%23,i%7)
 WHEN 1 THEN ST_MakePointM(i%19,i%23,i%5)
 WHEN 2 THEN ST_GeomFromText('LINESTRING Z (1000000000 0 1,1000000000.1 1 2)')
 ELSE ST_GeomFromText('POLYGON Z ((0 0 1,10 0 2,10 10 3,0 0 1))') END g
 FROM generate_series(1,257) i;
INSERT INTO box3d_a VALUES
 (3000,NULL),(3001,'POINT(0.0000005 0)'),(3002,'POINT(0.000002 0)'),
 (3003,'GEOMETRYCOLLECTION Z (POINT(1 2 3),LINESTRING(4 5 6,7 8 9))'),
 (3004,'POLYGON((0 0,10 0,10 10,0 0),(1 1,2 1,2 2,1 1))'),
 (3005,'POLYGON Z ((0 0 0,10 0 0,10 10 0,0 0 0),(1 1 100,2 1 100,2 2 100,1 1 100))'),
 (3006,'POLYGON((0 0,1 0,1 1,0 0),(100 100,101 100,101 101,100 100))');
CREATE TABLE box3d_b AS SELECT * FROM box3d_a;
ANALYZE box3d_a; ANALYZE box3d_b;
CREATE FUNCTION box3d_answer(q text,m text,f text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
 PERFORM set_config('vexec.mode',m,true);
 PERFORM set_config('vexec.batch_format',f,true);
 BEGIN
  EXECUTE 'SELECT string_agg(x::text,'','' ORDER BY x::text COLLATE "C") FROM ('||q||') x' INTO r;
 EXCEPTION WHEN OTHERS THEN r:=SQLSTATE||': '||SQLERRM;
 END;
 RETURN r;
END $$;
DO $$
DECLARE op text; q text; f text; m text; p jsonb;
BEGIN
 FOREACH op IN ARRAY ARRAY['&/&','@>>','<<@','~=='] LOOP
  FOREACH q IN ARRAY ARRAY[
    format('SELECT count(*) FROM box3d_a a,box3d_b b WHERE a.g %s b.g',op),
    format('SELECT a.id,b.id,a.g %s b.g FROM box3d_a a,box3d_b b WHERE a.id<4 AND b.id>3000',op),
    format('SELECT count(*) FROM box3d_b b,box3d_a a WHERE b.g %s a.g',op)] LOOP
   FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
    FOREACH m IN ARRAY ARRAY['auto','force'] LOOP
     IF box3d_answer(q,'off',f) IS DISTINCT FROM box3d_answer(q,m,f) THEN
      RAISE EXCEPTION 'BOX3D mismatch %, %, %',q,m,f;
     END IF;
    END LOOP;
   END LOOP;
  END LOOP;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) '||format('SELECT count(*) FROM box3d_a a,box3d_b b WHERE a.g %s b.g',op) INTO p;
  IF p::text NOT LIKE '%SpatialPairCount%' OR (p->0->'Plan'->>'Pairs Rechecked')::int<>0 THEN
   RAISE EXCEPTION 'BOX3D not fused: %',p;
  END IF;
 END LOOP;
END $$;
-- Unknown/curved values replay the native nested loop, including its errors.
INSERT INTO box3d_b VALUES (4000,'CIRCULARSTRING Z (0 0 1,1 1 2,2 0 3)');
SET work_mem='64kB';
WITH q(q) AS (SELECT format('SELECT count(*) FROM box3d_a a,box3d_b b WHERE a.g %s b.g',op)
 FROM unnest(ARRAY['&/&','@>>','<<@','~==']) op)
SELECT bool_and(box3d_answer(q,'off','postgres')=box3d_answer(q,'force','arrow')) AS curved_same FROM q;
INSERT INTO box3d_b VALUES (4001,'POINT EMPTY');
WITH q(q) AS (SELECT format('SELECT count(*) FROM box3d_a a,box3d_b b WHERE a.g %s b.g',op)
 FROM unnest(ARRAY['&/&','@>>','<<@','~==']) op)
SELECT bool_and(box3d_answer(q,'off','postgres')=box3d_answer(q,'force','arrow')) AS error_same FROM q;
TRUNCATE box3d_a;
SELECT box3d_answer('SELECT count(*) FROM box3d_a a,box3d_b b WHERE a.g &/& b.g','off','postgres')=
       box3d_answer('SELECT count(*) FROM box3d_a a,box3d_b b WHERE a.g &/& b.g','force','arrow') AS empty_same;
DROP FUNCTION box3d_answer(text,text,text);
DROP TABLE box3d_a,box3d_b;
RESET work_mem;
RESET vexec.mode;
RESET vexec.batch_format;
