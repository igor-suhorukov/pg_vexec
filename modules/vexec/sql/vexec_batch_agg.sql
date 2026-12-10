-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = off;
CREATE SCHEMA va;
CREATE TABLE va.input AS
SELECT i, (i-1)/500 AS g, CASE WHEN i%17<>0 THEN i END AS x,
       CASE WHEN i%23<>0 THEN i%19 END AS y FROM generate_series(1,4113) i;
CREATE FUNCTION va.weighted(s bigint, xs int[], ys int[]) RETURNS bigint
LANGUAGE SQL IMMUTABLE PARALLEL SAFE
RETURN s + (SELECT coalesce(sum(coalesce(x,2)*coalesce(y,-1)),0) FROM unnest(xs,ys) t(x,y));
CREATE FUNCTION va.step(s bigint, x int, y int) RETURNS bigint
LANGUAGE SQL IMMUTABLE PARALLEL SAFE
RETURN vexec.batch_state(va.weighted(s,ARRAY[x],ARRAY[y]));
CREATE FUNCTION va.finish(s bigint) RETURNS text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE RETURN 'total=' || s;
CREATE AGGREGATE va.total(int,int)
(SFUNC=va.step, STYPE=bigint, INITCOND='0', COMBINEFUNC=int8pl, FINALFUNC=va.finish, PARALLEL=SAFE);
-- A strict transition with a by-reference state, no INITCOND, and order-sensitive results.
CREATE FUNCTION va.cat_batch(s text, xs text[]) RETURNS text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE RETURN s || ',' || array_to_string(xs,',');
CREATE FUNCTION va.cat_step(s text, x text) RETURNS text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE RETURN vexec.batch_state(va.cat_batch(s,ARRAY[x]));
CREATE AGGREGATE va.cat(text) (SFUNC=va.cat_step, STYPE=text);
CREATE TEMP TABLE va_text AS SELECT i, i%3 AS g, x::text AS label FROM va.input;
CREATE TEMP TABLE va_reference AS SELECT g,va.total(x,y) FILTER (WHERE i%5<>1) AS v
FROM va.input GROUP BY g;
CREATE TEMP TABLE va_order AS SELECT g, va.cat(label) AS v FROM va_text GROUP BY g;
SET vexec.mode = force;
SET vexec.batch_rows = 1024;
DO $$
DECLARE fmt text; p jsonb; q text; calls int; rows int;
BEGIN
  q := 'SELECT g,va.total(x,y) FILTER (WHERE i%5<>1) AS v FROM va.input GROUP BY g';
  FOREACH fmt IN ARRAY ARRAY['arrow','postgres'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    calls := (p->0->'Plan'->>'Batch SFUNC Calls')::int;
    rows := (p->0->'Plan'->>'Batch SFUNC Rows')::int;
    IF calls IS NULL OR calls<9 OR calls>30 OR rows IS DISTINCT FROM 3290 THEN
      RAISE EXCEPTION 'missing grouped batches: %',p;
    END IF;
    EXECUTE 'CREATE TEMP TABLE va_got AS '||q;
    IF EXISTS ((TABLE va_got EXCEPT ALL TABLE va_reference) UNION ALL
               (TABLE va_reference EXCEPT ALL TABLE va_got)) THEN
      RAISE EXCEPTION 'weighted aggregate mismatch';
    END IF;
    DROP TABLE va_got;
    IF EXISTS (SELECT 1 FROM (SELECT g, va.cat(label) AS v FROM va_text GROUP BY g) a
               FULL JOIN va_order b USING (g) WHERE a.v IS DISTINCT FROM b.v) THEN
      RAISE EXCEPTION 'strict ordered state mismatch';
    END IF;
  END LOOP;
END $$;
SELECT va.total(x,y), va.cat(x::text) IS NULL FROM va.input WHERE i<0;
SELECT va.total(x,y) FILTER (WHERE i%3=1), count(*) FROM va.input;
-- ORDER BY, DISTINCT and windows retain PostgreSQL's aggregate semantics.
SELECT va.cat(DISTINCT x::text ORDER BY x::text) FROM va.input WHERE i<=12;
SELECT i, va.total(x,y) OVER (ORDER BY i ROWS BETWEEN 1 PRECEDING AND CURRENT ROW)
FROM va.input WHERE i<=3 ORDER BY i;
-- Two reducers over interleaved keys, including different FILTERs, share one scan.
DO $$
DECLARE p jsonb; calls int; q text;
BEGIN
  q := 'SELECT g, va.cat(label) a, va.cat(label) FILTER (WHERE i%5=0) b FROM va_text GROUP BY g';
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
  calls := (p->0->'Plan'->>'Batch SFUNC Calls')::int;
  IF calls IS NULL OR calls NOT BETWEEN 20 AND 30 THEN RAISE EXCEPTION 'missing shared batches: %',p; END IF;
  EXECUTE 'CREATE TEMP TABLE va_multi AS '||q;
  PERFORM set_config('vexec.mode','off',true);
  IF EXISTS (SELECT 1 FROM va_multi a FULL JOIN
             (SELECT g,string_agg(label,',' ORDER BY i) a,
                     string_agg(label,',' ORDER BY i) FILTER (WHERE i%5=0) b FROM va_text GROUP BY g) r USING(g)
             WHERE (a.a,a.b) IS DISTINCT FROM (r.a,r.b)) THEN RAISE EXCEPTION 'interleaved state mismatch'; END IF;
END $$;
-- A batch-only exception retries untouched group states. Row errors retain input order.
CREATE FUNCTION va.checked(s bigint, xs int[]) RETURNS bigint LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF cardinality(xs)>1 THEN RAISE EXCEPTION 'retry singleton'; END IF;
  IF xs[1]<0 THEN RAISE EXCEPTION 'invalid value %',xs[1]; END IF;
  RETURN coalesce(s,0) + coalesce(xs[1],0);
END $$;
CREATE FUNCTION va.checked_step(s bigint, x int) RETURNS bigint LANGUAGE SQL IMMUTABLE
RETURN vexec.batch_state(va.checked(s,ARRAY[x]));
CREATE AGGREGATE va.checked_sum(int) (SFUNC=va.checked_step, STYPE=bigint);
SELECT va.checked_sum(x) = sum(x) FROM va.input;
SELECT bool_and(actual=expected) FROM
 (SELECT i%3,va.checked_sum(x) actual,sum(x) expected FROM va.input GROUP BY 1) grouped;
DO $$
BEGIN
  PERFORM va.checked_sum(CASE WHEN i IN (31,36) THEN -i ELSE i END) FROM va.input GROUP BY i%3;
  RAISE EXCEPTION 'missing row error';
EXCEPTION WHEN raise_exception THEN
  IF SQLERRM <> 'invalid value -31' THEN RAISE; END IF;
END $$;
-- Keep PostgreSQL's opaque internal state and its parallel wire format.
CREATE FUNCTION va.native(internal,bigint) RETURNS internal
AS 'int8_avg_accum' LANGUAGE internal IMMUTABLE PARALLEL SAFE SUPPORT vexec.batch_aggregate;
CREATE FUNCTION va.native(internal,bigint[]) RETURNS internal
AS '$libdir/vexec_test','vexec_test_int8_batch' LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE AGGREGATE va.native_sum(bigint)
(SFUNC=va.native, STYPE=internal, COMBINEFUNC=int8_avg_combine, FINALFUNC=numeric_poly_sum,
 SERIALFUNC=int8_avg_serialize, DESERIALFUNC=int8_avg_deserialize, PARALLEL=SAFE);
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT va.native_sum(x::bigint) FROM va.input' INTO p;
  IF (p->0->'Plan'->>'Batch SFUNC Rows')::int IS DISTINCT FROM 4113 THEN RAISE EXCEPTION 'missing native batches: %',p; END IF;
END $$;
ALTER TABLE va.input SET (parallel_workers=2);
ANALYZE va.input;
SET max_parallel_workers_per_gather=2;
SET min_parallel_table_scan_size=0;
SET parallel_setup_cost=0;
SET parallel_tuple_cost=0;
DO $$
DECLARE plan_line text; partial boolean := false; final boolean := false;
BEGIN
  FOR plan_line IN EXECUTE 'EXPLAIN (COSTS OFF) SELECT va.native_sum(x::bigint) FROM va.input' LOOP
    partial := partial OR plan_line LIKE '%Vec Partial Aggregate%';
    final := final OR plan_line LIKE '%Vec Finalize Aggregate%';
  END LOOP;
  IF NOT (partial AND final) THEN RAISE EXCEPTION 'expected partial/final plan'; END IF;
END $$;
SELECT va.native_sum(x::bigint) FROM va.input;
RESET min_parallel_table_scan_size;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
SET max_parallel_workers_per_gather=0;
-- A dropped native companion leaves the aggregate's ordinary SFUNC available.
DROP FUNCTION va.native(internal,bigint[]);
SELECT va.native_sum(x::bigint) FROM va.input;
-- Recheck the reducer's attributes even on a previously prepared plan.
PREPARE va_plain AS SELECT va.total(x,y) FROM va.input;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) EXECUTE va_plain' INTO p;
  IF (p->0->'Plan'->>'Batch SFUNC Calls')::int IS DISTINCT FROM 5 THEN
    RAISE EXCEPTION 'missing plain batches: %',p;
  END IF;
END $$;
ALTER FUNCTION va.weighted(bigint,int[],int[]) VOLATILE;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) EXECUTE va_plain' INTO p;
  IF (p->0->'Plan') ? 'Batch SFUNC Calls' THEN RAISE EXCEPTION 'used volatile reducer'; END IF;
END $$;
ALTER FUNCTION va.weighted(bigint,int[],int[]) IMMUTABLE;
-- A wrapper cannot grant execution of its reducer to its callers.
CREATE ROLE va_reader;
GRANT USAGE ON SCHEMA va TO va_reader;
GRANT SELECT ON va.input TO va_reader;
REVOKE EXECUTE ON FUNCTION va.weighted(bigint,int[],int[]) FROM PUBLIC;
SET ROLE va_reader;
DO $$
BEGIN
  EXECUTE 'EXECUTE va_plain';
  RAISE EXCEPTION 'reducer access was not checked';
EXCEPTION WHEN insufficient_privilege THEN NULL;
END $$;
RESET ROLE;
DEALLOCATE va_plain;
REVOKE SELECT ON va.input FROM va_reader;
REVOKE USAGE ON SCHEMA va FROM va_reader;
DROP ROLE va_reader;
SET client_min_messages = warning;
DROP SCHEMA va CASCADE;
RESET client_min_messages;
RESET vexec.mode;
RESET vexec.batch_rows;
RESET max_parallel_workers_per_gather;
