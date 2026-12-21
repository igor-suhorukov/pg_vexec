-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_test;
RESET client_min_messages;
CREATE SCHEMA vv;
CREATE FUNCTION vv.tag(text) RETURNS text AS '$libdir/vexec_test','vexec_test_vector_tag'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION vv.step(bigint,bigint,int) RETURNS bigint AS '$libdir/vexec_test','vexec_test_vector_roll'
LANGUAGE C IMMUTABLE PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE FUNCTION vv.strict_step(bigint,bigint,int) RETURNS bigint AS '$libdir/vexec_test','vexec_test_vector_roll'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE SUPPORT vexec.vector_function;
CREATE AGGREGATE vv.roll(bigint,int) (SFUNC=vv.step,STYPE=bigint);
CREATE AGGREGATE vv.strict_roll(bigint,int) (SFUNC=vv.strict_step,STYPE=bigint);
CREATE FUNCTION vv.sum_step(internal,int) RETURNS internal AS '$libdir/vexec_test','vexec_test_agg_child_trans'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE FUNCTION vv.sum_final(internal) RETURNS bigint AS '$libdir/vexec_test','vexec_test_agg_child_final'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
CREATE AGGREGATE vv.internal_sum(int) (SFUNC=vv.sum_step,STYPE=internal,FINALFUNC=vv.sum_final);
SET max_parallel_workers_per_gather=0;
SET vexec.mode=off;
CREATE TABLE vv.t AS SELECT i, i%7 k, CASE WHEN i%23<>0 THEN i::bigint END AS x,
  CASE WHEN i%29<>0 THEN i%5 END y,
  CASE WHEN i%17<>0 THEN repeat('s',i%29) END s FROM generate_series(1,4103) i;
CREATE TABLE vv.dict (i int,s text) USING vexec_test_am;
INSERT INTO vv.dict SELECT i,s FROM vv.t ORDER BY i;
CREATE TEMP TABLE vv_ref AS SELECT i,vv.tag(vv.tag(s)) v FROM vv.t WHERE i%3=0;
CREATE TEMP TABLE vv_groups AS SELECT k,vv.roll(x,y) a,vv.strict_roll(x,y) b FROM vv.t GROUP BY k;
SET vexec.mode=force;
SET vexec.batch_rows=1024;
DO $$
DECLARE fmt text; layout text; p jsonb; q text; tbl text; calls int;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH layout IN ARRAY ARRAY['datum','view','offsets'] LOOP
      PERFORM set_config('vexec.batch_varlena_layout',layout,true);
      FOREACH tbl IN ARRAY ARRAY['vv.t','vv.dict'] LOOP
        PERFORM set_config('vexec_test.source_dictionaries','on',true);
        q := 'SELECT i,vv.tag(vv.tag(s)) v FROM '||tbl||' WHERE i%3=0';
        EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) '||q INTO p;
        calls := (p->0->'Plan'->>'Vector UDF Calls')::int;
        IF calls IS NULL OR calls < 2 OR (p->0->'Plan'->>'Vector UDF Rows')::int
            IS DISTINCT FROM (SELECT 2*count(v)::int FROM vv_ref) THEN
          RAISE EXCEPTION 'missing direct %/% calls on %: %',fmt,layout,tbl,p;
        END IF;
        EXECUTE 'CREATE TEMP TABLE vv_got AS '||q;
        IF EXISTS ((TABLE vv_got EXCEPT ALL TABLE vv_ref) UNION ALL (TABLE vv_ref EXCEPT ALL TABLE vv_got))
          THEN RAISE EXCEPTION 'wrong direct string result'; END IF;
        DROP TABLE vv_got;
      END LOOP;
    END LOOP;
    q := 'SELECT i%2050 k,vv.internal_sum(y) v FROM vv.t GROUP BY i%2050';
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    calls := (p->0->'Plan'->>'Vector FINALFUNC Calls')::int;
    IF calls IS NULL OR calls NOT BETWEEN 2 AND 2050 THEN RAISE EXCEPTION 'no native finalizer %',p; END IF;
    EXECUTE 'SELECT count(*) FROM ('||q||') a JOIN (SELECT i%2050 k,sum(y) v FROM vv.t GROUP BY 1) b USING(k)
      WHERE a.v IS DISTINCT FROM b.v' INTO calls;
    IF calls<>0 THEN RAISE EXCEPTION 'wrong native finalizer result'; END IF;
    q := 'SELECT i,vv.internal_sum(y) FILTER (WHERE k<>2) OVER win value,
      sum(y) FILTER (WHERE k<>2) OVER win reference FROM vv.t
      WINDOW win AS (PARTITION BY k ORDER BY i ROWS BETWEEN 4 PRECEDING AND 3 FOLLOWING)';
    EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||q INTO p;
    IF position('window_aggregate' in p::text)=0 THEN RAISE EXCEPTION 'missing native window transition'; END IF;
    EXECUTE 'SELECT count(*) FROM ('||q||') s WHERE value IS DISTINCT FROM reference' INTO calls;
    IF calls<>0 THEN RAISE EXCEPTION 'native internal window state mismatch'; END IF;
    q := 'SELECT k,vv.internal_sum(y) FILTER (WHERE i%2=0 AND k<>3) v FROM vv.t GROUP BY k';
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    IF (p->0->'Plan'->>'Vector SFUNC Calls')::int IS DISTINCT FROM 5 THEN
      RAISE EXCEPTION 'expected direct internal transition: %',p;
    END IF;
    EXECUTE 'CREATE TEMP TABLE vv_got AS '||q;
    IF EXISTS (SELECT FROM vv_got FULL JOIN
        (SELECT k,sum(y) FILTER (WHERE i%2=0 AND k<>3) s FROM vv.t GROUP BY k) ref USING(k)
        WHERE v IS DISTINCT FROM s) THEN RAISE EXCEPTION 'wrong internal state'; END IF;
    DROP TABLE vv_got;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
             SELECT k,vv.roll(x,y),vv.strict_roll(x,y) FROM vv.t GROUP BY k' INTO p;
    IF (p->0->'Plan'->>'Vector SFUNC Calls')::int IS DISTINCT FROM 10 THEN
      RAISE EXCEPTION 'expected both direct transitions: %',p;
    END IF;
    FOREACH q IN ARRAY ARRAY['vv.roll(x,y)','vv.strict_roll(x,y)'] LOOP
      EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT k,'||q||' FROM vv.t GROUP BY k' INTO p;
      IF (p->0->'Plan'->>'Vector SFUNC Calls')::int IS DISTINCT FROM 5 THEN
        RAISE EXCEPTION 'expected one scatter transition per batch: %',p;
      END IF;
      EXECUTE 'CREATE TEMP TABLE vv_got AS SELECT k,'||q||' v FROM vv.t GROUP BY k';
      IF EXISTS (SELECT FROM vv_got FULL JOIN vv_groups USING(k)
                 WHERE v IS DISTINCT FROM CASE WHEN q='vv.roll(x,y)' THEN a ELSE b END)
        THEN RAISE EXCEPTION 'wrong ordered grouped fold'; END IF;
      DROP TABLE vv_got;
    END LOOP;
  END LOOP;
END $$;
-- Selected rows with a declined transition must reach SFUNC exactly once.
SET vexec.mode=off;
CREATE TEMP TABLE vv_redo AS SELECT k,vv.roll(x,CASE WHEN i=34 THEN -1 ELSE y END) v
FROM vv.t GROUP BY k;
SET vexec.mode=force;
CREATE TEMP TABLE vv_replayed AS SELECT k,vv.roll(x,CASE WHEN i=34 THEN -1 ELSE y END) v
FROM vv.t GROUP BY k;
SELECT count(*) AS wrong_groups FROM vv_redo a FULL JOIN vv_replayed b USING(k) WHERE a.v IS DISTINCT FROM b.v;
SELECT vv.roll(x,3) FILTER (WHERE false), vv.strict_roll(x,y) FROM vv.t WHERE false;
SELECT vv.tag(CASE WHEN i=5 THEN 'redo' ELSE s END) FROM vv.t WHERE i<=6 ORDER BY i;
-- Executor binding must honor privilege and attribute changes on prepared plans.
PREPARE vv_q AS SELECT vv.tag(s) FROM vv.t WHERE i<4;
ALTER FUNCTION vv.tag(text) VOLATILE;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) EXECUTE vv_q' INTO p;
  IF p::text LIKE '%Vector UDF Calls%' THEN RAISE EXCEPTION 'called volatile vector entry'; END IF;
END $$;
ALTER FUNCTION vv.tag(text) IMMUTABLE;
CREATE ROLE vv_reader;
GRANT USAGE ON SCHEMA vv TO vv_reader;
GRANT SELECT ON vv.t TO vv_reader;
REVOKE EXECUTE ON FUNCTION vv.tag(text) FROM PUBLIC;
SET ROLE vv_reader;
DO $$ BEGIN
  EXECUTE 'EXECUTE vv_q';
  RAISE EXCEPTION 'missing EXECUTE check';
EXCEPTION WHEN insufficient_privilege THEN NULL;
END $$;
RESET ROLE;
DEALLOCATE vv_q;
REVOKE SELECT ON vv.t FROM vv_reader;
REVOKE USAGE ON SCHEMA vv FROM vv_reader;
DROP ROLE vv_reader;
SET client_min_messages=warning;
CREATE TYPE vv.pair AS (a int,b int);
CREATE FUNCTION vv.field(vv.pair) RETURNS int AS '$libdir/vexec_test','vexec_test_struct_field'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
CREATE TABLE vv.records (id int, v vv.pair) USING vexec_test_am;
INSERT INTO vv.records SELECT i, CASE WHEN i%7<>0 THEN ROW(i,nullif(i%17,0))::vv.pair END
 FROM generate_series(1,4096) i;
SET vexec.mode=force;
DO $$
DECLARE p jsonb; q text := 'SELECT vv.field(v) FROM vv.records';
BEGIN
 EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
 IF NOT EXISTS (SELECT FROM jsonb_path_query(p,'strict $.**."Vector UDF Rows"') n WHERE n::text::int>0)
   THEN RAISE EXCEPTION 'missing borrowed struct: %',p; END IF;
 IF EXISTS (SELECT FROM vv.records WHERE vv.field(v) IS DISTINCT FROM CASE WHEN id%7<>0 THEN nullif(id%17,0) END)
   THEN RAISE EXCEPTION 'incorrect borrowed composite field'; END IF;
END $$;
-- A relation/audit hook must permit scalar batching and retain execution checks.
CREATE FUNCTION vv.access_hook(oid) RETURNS void AS '$libdir/vexec_test','vexec_test_vector_access_hook'
LANGUAGE C VOLATILE;
DO $$
DECLARE fmt text; mode text; p jsonb;
BEGIN
  PERFORM vv.access_hook(0::oid);
  -- A hook wrapping Parquet's observer must still disable direct transitions.
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT k,vv.roll(x,y) FROM vv.t GROUP BY k' INTO p;
  IF p::text LIKE '%Vector SFUNC Calls%' THEN
    RAISE EXCEPTION 'direct transition with an unrecognized object hook';
  END IF;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT vv.tag(s) FROM vv.t WHERE i%3=0' INTO p;
    IF coalesce((p->0->'Plan'->>'Vector UDF Calls')::int,0)<2 THEN
      RAISE EXCEPTION 'scalar vector calls disabled by object hook: %',p;
    END IF;
  END LOOP;
  PERFORM vv.access_hook('vv.tag(text)'::regprocedure::oid);
  FOREACH mode IN ARRAY ARRAY['off','force'] LOOP
    PERFORM set_config('vexec.mode',mode,true);
    BEGIN
      EXECUTE 'SELECT vv.tag(s) FROM vv.t';
      RAISE EXCEPTION 'function execution hook was bypassed';
    EXCEPTION WHEN insufficient_privilege THEN NULL;
    END;
  END LOOP;
  PERFORM vv.access_hook(NULL);
END $$;
DROP SCHEMA vv CASCADE;
RESET client_min_messages;
RESET max_parallel_workers_per_gather;
RESET vexec.batch_rows;
RESET vexec.mode;
