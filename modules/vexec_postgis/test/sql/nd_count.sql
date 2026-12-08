-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS postgis;
RESET client_min_messages;

CREATE FUNCTION nd_answer(q text, mode text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  PERFORM set_config('vexec.mode',mode,true);
  BEGIN
    EXECUTE format('SELECT string_agg(x::text, '','' ORDER BY x::text COLLATE "C") FROM (%s) x', q) INTO r;
  EXCEPTION WHEN OTHERS THEN r := SQLSTATE || ': ' || SQLERRM;
  END;
  RETURN r;
END $$;
CREATE FUNCTION nd_plan(q text, mode text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  PERFORM set_config('vexec.mode',mode,true);
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) ' || q INTO p;
  RETURN p->0->'Plan';
END $$;

CREATE TABLE nd_small AS SELECT id,g FROM geoms;
INSERT INTO nd_small SELECT id+2000,g FROM geoms WHERE id <= 5;
INSERT INTO nd_small VALUES (3000,NULL),(3001,'POINT M (0 0 1)'),
 (3002,'POINT Z (0 0 9)'),(3003,'POINT ZM (0 0 9 1)'),(3004,'POINT EMPTY');
CREATE TABLE nd_large AS
SELECT i id, CASE i%4 WHEN 0 THEN ST_MakePoint(i%17,i%13)
 WHEN 1 THEN ST_MakePoint(i%17,i%13,i%7)
 WHEN 2 THEN ST_MakePointM(i%17,i%13,i%5)
 ELSE ST_MakePoint(i%17,i%13,i%7,i%5) END g
FROM generate_series(1,2049) i;
INSERT INTO nd_large VALUES (3000,NULL),(3001,'POINT EMPTY');
ANALYZE nd_small; ANALYZE nd_large;

-- Compare every ND operator, including asymmetric argument order and
-- duplicates, mixed SRIDs/dimensions, NULL, empty, toast and unknown boxes.
WITH queries AS (
 SELECT op, format('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g %s b.g',op) q
 FROM unnest(ARRAY['&&&','~~','@@','~~=']) op
 UNION ALL
 SELECT op, format('SELECT count(*) FROM nd_large b,nd_small a WHERE b.g %s a.g',op)
 FROM unnest(ARRAY['&&&','~~','@@','~~=']) op)
SELECT bool_and(nd_answer(q,'off') = nd_answer(q,'auto')) AS auto_same,
       bool_and(nd_answer(q,'off') = nd_answer(q,'force')) AS force_same,
       bool_and(nd_plan(q,'auto')::text LIKE '%SpatialPairCount%') AS fused
FROM queries;

-- More than one build block and a probe spool exceeding work_mem.
SET work_mem = '64kB';
WITH query(q) AS (VALUES ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g'))
SELECT nd_answer(q,'off') = nd_answer(q,'force') AS spill_same,
       (nd_plan(q,'force')->>'Build Blocks')::int > 1 AS blocks,
       (nd_plan(q,'force')->>'Pairs Rechecked')::int > 0 AS rechecks FROM query;
RESET work_mem;

-- Project constants and volatile expressions exactly once after counting.
CREATE SEQUENCE nd_projection_calls;
CREATE TEMP TABLE nd_projection_result(op text,n bigint,call_no bigint);
DO $$
DECLARE m text; p jsonb; got bigint; expected bigint; q text;
BEGIN
  SET LOCAL vexec.mode=off;
  SELECT count(*) INTO expected FROM nd_small a,nd_large b WHERE a.g &&& b.g;
  q := 'INSERT INTO nd_projection_result SELECT ''&&&'',count(*),nextval(''nd_projection_calls'') FROM nd_small a,nd_large b WHERE a.g &&& b.g';
  FOREACH m IN ARRAY ARRAY['off','auto','force'] LOOP
    PERFORM set_config('vexec.mode',m,true);
    ALTER SEQUENCE nd_projection_calls RESTART WITH 1;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF (p::text LIKE '%SpatialPairCount%')<>(m<>'off') THEN
      RAISE EXCEPTION 'wrong projection plan in %: %',m,p;
    END IF;
    EXECUTE q;
    SELECT n INTO got FROM nd_projection_result WHERE call_no=1;
    IF got IS DISTINCT FROM expected OR currval('nd_projection_calls')<>1 THEN
      RAISE EXCEPTION 'wrong projected count/call count in %',m;
    END IF;
    DELETE FROM nd_projection_result;
  END LOOP;
  SET LOCAL vexec.mode=force;
  q := 'SELECT count(*)+1,count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g';
  IF nd_answer(q,'off') IS DISTINCT FROM nd_answer(q,'force') OR
     nd_plan(q,'force')::text NOT LIKE '%SpatialPairCount%' THEN
    RAISE EXCEPTION 'failed repeated aggregate projection';
  END IF;
  q := 'SELECT count(*),nextval(''nd_projection_calls'') FROM nd_small a,nd_large b WHERE a.g &&& b.g AND a.id<0';
  ALTER SEQUENCE nd_projection_calls RESTART WITH 1;
  EXECUTE q INTO got;
  IF got<>0 OR currval('nd_projection_calls')<>1 THEN RAISE EXCEPTION 'empty projection'; END IF;
END $$;
DROP TABLE nd_projection_result;
DROP SEQUENCE nd_projection_calls;

-- Empty inputs still produce one row containing zero.
CREATE TABLE nd_empty (g geometry);
WITH queries(q) AS (VALUES
 ('SELECT count(*) FROM nd_empty a,nd_large b WHERE a.g &&& b.g'),
 ('SELECT count(*) FROM nd_large b,nd_empty a WHERE a.g &&& b.g'),
 ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND b.id < 0'))
SELECT bool_and(nd_answer(q,'off') = nd_answer(q,'force')) AS empty_same FROM queries;

-- Only independent read-only counts cross the UPDATE statement gate.
CREATE TABLE nd_update_result(id int,n bigint,g geometry);
INSERT INTO nd_update_result VALUES (1,0,'POINT(1 1)');
DO $$
DECLARE m text; p jsonb; expected bigint; got bigint; q text;
BEGIN
  SET LOCAL vexec.mode=off;
  SELECT count(*) INTO expected FROM nd_small a,nd_large b WHERE a.g &&& b.g;
  q := 'UPDATE nd_update_result SET n=(SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g) WHERE id=1';
  FOREACH m IN ARRAY ARRAY['off','auto','force'] LOOP
    PERFORM set_config('vexec.mode',m,true);
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF (p::text LIKE '%SpatialPairCount%')<>(m<>'off') OR
       p->0->'Plan'->>'Node Type'<>'ModifyTable' THEN
      RAISE EXCEPTION 'wrong UPDATE count plan in %: %',m,p;
    END IF;
    EXECUTE q;
    SELECT n INTO got FROM nd_update_result WHERE id=1;
    IF got IS DISTINCT FROM expected THEN RAISE EXCEPTION 'wrong UPDATE count in %',m; END IF;
  END LOOP;
  SET LOCAL vexec.mode=force;
  FOREACH q IN ARRAY ARRAY[
    'UPDATE nd_update_result r SET n=(SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND a.id=r.id)',
    'UPDATE nd_update_result SET n=(SELECT count(*) FROM nd_update_result a,nd_large b WHERE a.g &&& b.g)',
    'WITH d AS (DELETE FROM nd_empty RETURNING g) UPDATE nd_update_result SET n=(SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g)']
  LOOP
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF p::text LIKE '%SpatialPairCount%' THEN RAISE EXCEPTION 'unsafe UPDATE count: %',p; END IF;
  END LOOP;
END $$;
SET vexec.mode=force;
SET plan_cache_mode=force_generic_plan;
PREPARE nd_update_param(int) AS UPDATE nd_update_result SET n=(SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND a.id>$1);
EXECUTE nd_update_param(3000);
EXECUTE nd_update_param(99999);
DEALLOCATE nd_update_param;
RESET plan_cache_mode;
RESET vexec.mode;
DROP TABLE nd_update_result;

-- A parameterized LIMIT rescans the fused aggregate three times.
WITH query(q) AS (VALUES ('SELECT i,c.n FROM generate_series(1,3) i CROSS JOIN LATERAL (SELECT count(*) AS n FROM nd_small a,nd_large b WHERE a.g &&& b.g OFFSET i%1) c'))
SELECT nd_answer(q,'off') = nd_answer(q,'force') AS rescans_same,
       nd_plan(q,'force')::text LIKE '%SpatialPairCount%' AS fused FROM query;

-- SCROLL forces materialization above the one-row aggregate.
SET vexec.mode=force;
BEGIN;
DECLARE nd_cursor SCROLL CURSOR FOR SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g;
FETCH ALL FROM nd_cursor;
FETCH BACKWARD ALL FROM nd_cursor;
CLOSE nd_cursor;
COMMIT;
RESET vexec.mode;

-- A potentially raising base filter keeps its original execution order.
WITH query(q) AS (VALUES ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND ST_X(a.g)>0'))
SELECT nd_answer(q,'off') = nd_answer(q,'force') AS errors_same FROM query;

-- Unsupported shapes keep PostgreSQL's aggregate and join semantics.
CREATE VIEW nd_barrier WITH (security_barrier=true) AS SELECT * FROM nd_small WHERE id>0;
WITH queries(q) AS (VALUES
 ('SELECT count(a.g) FROM nd_small a,nd_large b WHERE a.g &&& b.g'),
 ('SELECT count(*) FILTER (WHERE a.id>0) FROM nd_small a,nd_large b WHERE a.g &&& b.g'),
 ('SELECT count(*) FROM nd_small a LEFT JOIN nd_large b ON a.g &&& b.g'),
 ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND a.id=b.id'),
 ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g OR a.id=b.id'),
 ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND random() < 0'),
 ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g HAVING count(*)>0'),
 ('SELECT count(*) FROM nd_barrier a,nd_large b WHERE a.g &&& b.g'))
SELECT bool_and(nd_plan(q,'force')::text NOT LIKE '%SpatialPairCount%') AS declined FROM queries;

-- An index that cheaply eliminates candidates must remain competitive.
CREATE INDEX nd_large_idx ON nd_large USING gist(g gist_geometry_ops_nd);
ANALYZE nd_large;
WITH query(q) AS (VALUES ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND a.id=1'))
SELECT nd_answer(q,'off') = nd_answer(q,'auto') AS index_same,
       nd_plan(q,'auto')::text NOT LIKE '%SpatialPairCount%' AS index_kept FROM query;
-- Another join condition may have moved inside a parameterized index scan.
CREATE INDEX nd_large_id_idx ON nd_large(id);
SET enable_hashjoin=off;
SET enable_mergejoin=off;
WITH query(q) AS (VALUES ('SELECT count(*) FROM nd_small a,nd_large b WHERE a.g &&& b.g AND a.id=b.id'))
SELECT nd_answer(q,'off') = nd_answer(q,'force') AS index_join_same,
       nd_plan(q,'force')::text NOT LIKE '%SpatialPairCount%' AS condition_kept FROM query;
RESET enable_hashjoin;
RESET enable_mergejoin;
DROP VIEW nd_barrier;
DROP TABLE nd_empty,nd_small,nd_large;
DROP FUNCTION nd_answer(text,text),nd_plan(text,text);
