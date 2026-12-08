-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS postgis;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
CREATE TABLE dump_native(n bigint,g geometry);
CREATE TABLE dump_batch(LIKE dump_native);
CREATE FUNCTION dump_load(target text,geometry_sql text,ndigits int,m text,f text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE q text;p jsonb;
BEGIN
 PERFORM set_config('vexec.mode',m,true);
 PERFORM set_config('vexec.batch_format',f,true);
 q:=format('INSERT INTO %I SELECT path[1],ST_AsText(geom,%s) FROM (SELECT (ST_DumpPoints(%s)).*) f',target,ndigits,geometry_sql);
 EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) '||q INTO p;
 RETURN p;
END $$;
DO $$
DECLARE g text;f text;m text;digits int;p jsonb;different int;
BEGIN
 FOREACH g IN ARRAY ARRAY[
  'ST_GeneratePoints(ST_MakeEnvelope(0,0,1000,1000),12001,654321)',
  quote_literal('SRID=4326;MULTIPOINT ZM ((0.123456789 1.987654321 3.123456789 4.987654321),(-0.0000005 0.0000005 0 0),(1000000.1234567 0 0 0))')||'::geometry',
  quote_literal('SRID=3857;MULTIPOINT M ((-0 1e-300 2),(-1e15 1e15 -1e-300),(0.9999999999999999 0.0000004999999999999999 123.999999999995))')||'::geometry',
  quote_literal('MULTIPOINT Z ((-0 -0 -0),(5e-324 -5e-324 0),(1.23456789012345 -999999999999999.9 3))')||'::geometry',
  quote_literal('MULTIPOINT EMPTY')||'::geometry',
  quote_literal('MULTIPOINT(EMPTY,(1 2))')||'::geometry',
  quote_literal('GEOMETRYCOLLECTION(POINT(1 2),LINESTRING(3 4,5 6))')||'::geometry'] LOOP
  FOR digits IN 0..15 LOOP
   TRUNCATE dump_native;
   PERFORM dump_load('dump_native',g,digits,'off','postgres');
   FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
    FOREACH m IN ARRAY ARRAY['auto','force'] LOOP
     TRUNCATE dump_batch;
     p:=dump_load('dump_batch',g,digits,m,f);
     IF g LIKE 'ST_GeneratePoints%' AND
        (p::text NOT LIKE '%VecSetProject%' OR p::text NOT LIKE '%"Batch Producer": true%' OR
         p::text NOT LIKE '%"Input": "batches"%') THEN
       RAISE EXCEPTION 'missing point batch pipeline: %',p;
     END IF;
     SET LOCAL vexec.mode=off;
     SELECT count(*) INTO different FROM (
      (SELECT n,ST_AsEWKB(d.g) FROM dump_native d EXCEPT ALL SELECT n,ST_AsEWKB(d.g) FROM dump_batch d)
      UNION ALL
      (SELECT n,ST_AsEWKB(d.g) FROM dump_batch d EXCEPT ALL SELECT n,ST_AsEWKB(d.g) FROM dump_native d)) d;
     IF different<>0 THEN RAISE EXCEPTION 'point dump differs: %, %, %, %',g,digits,m,f; END IF;
    END LOOP;
   END LOOP;
  END LOOP;
 END LOOP;
END $$;
-- The ordinary row interface (RETURNING) and repeated prepared execution.
SET vexec.mode=force;
INSERT INTO dump_batch SELECT path[1],ST_AsText(geom,6)
 FROM (SELECT (ST_DumpPoints('MULTIPOINT((0.123456789 1),(2 3))'::geometry)).*) f
 RETURNING n,ST_AsText(g);
TRUNCATE dump_batch;
PREPARE dump_prepared AS INSERT INTO dump_batch SELECT path[1],ST_AsText(geom,6)
 FROM (SELECT (ST_DumpPoints('MULTIPOINT((0.123456789 1),(2 3))'::geometry)).*) f;
EXECUTE dump_prepared;
EXECUTE dump_prepared;
SELECT count(*),sum(n),count(DISTINCT ST_AsEWKB(g)) FROM dump_batch;
DEALLOCATE dump_prepared;
-- Input values are nonraising, while target constraints keep their first row.
TRUNCATE dump_batch;
ALTER TABLE dump_batch ADD CHECK(n<2);
DO $$
DECLARE m text;state text;message text;reference text;
BEGIN
 FOREACH m IN ARRAY ARRAY['off','force'] LOOP
  PERFORM set_config('vexec.mode',m,true);
  BEGIN
   TRUNCATE dump_batch;
   INSERT INTO dump_batch SELECT path[1],ST_AsText(geom,6)
    FROM (SELECT (ST_DumpPoints('MULTIPOINT((1 2),(3 4),(5 6))'::geometry)).*) f;
  EXCEPTION WHEN OTHERS THEN
   GET STACKED DIAGNOSTICS state=RETURNED_SQLSTATE,message=MESSAGE_TEXT;
   IF m='off' THEN reference:=state||message;
   ELSIF reference IS DISTINCT FROM state||message THEN RAISE EXCEPTION 'constraint order differs'; END IF;
  END;
 END LOOP;
END $$;
DROP FUNCTION dump_load(text,text,int,text,text);
DROP TABLE dump_native,dump_batch;
RESET vexec.mode;
RESET vexec.batch_format;
