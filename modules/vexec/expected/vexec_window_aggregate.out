-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE SCHEMA vu_win;
SET search_path = vu_win, public;
CREATE TABLE w AS SELECT i, (i/3)%4 k, nullif(i%5,1) x FROM generate_series(1,48) i;
DO $$
BEGIN
  IF EXISTS (SELECT FROM
    (SELECT i, vexec.window_aggregate(NULL::bigint,'sum(integer)',true,'{}',k<>1,x)
      OVER (ORDER BY i ROWS BETWEEN 6 PRECEDING AND 1 PRECEDING) AS val FROM w) got
    WHERE val IS DISTINCT FROM (SELECT sum(DISTINCT x) FROM w WHERE i BETWEEN got.i-6 AND got.i-1 AND k<>1))
    THEN RAISE EXCEPTION 'wrong DISTINCT frame'; END IF;
  IF EXISTS (SELECT FROM
    (SELECT i, vexec.window_aggregate(NULL::int[],'array_agg(anynonarray)',false,'{-2}',true,x,i)
      OVER (PARTITION BY k ORDER BY i RANGE BETWEEN 8 PRECEDING AND CURRENT ROW EXCLUDE CURRENT ROW) AS val FROM w) got
    JOIN w a USING(i) WHERE val IS DISTINCT FROM (SELECT array_agg(x ORDER BY i DESC) FROM w
      WHERE k=a.k AND i BETWEEN got.i-8 AND got.i-1))
    THEN RAISE EXCEPTION 'wrong ordered frame'; END IF;
  IF EXISTS (SELECT FROM (SELECT i, vexec.window_aggregate(NULL::int[],'array_agg(anynonarray)',
      false,ARRAY[[1,1],[-2,0]],true,x,i) OVER (ORDER BY i ROWS 6 PRECEDING) val FROM w) got
    WHERE val IS DISTINCT FROM (SELECT array_agg(x ORDER BY x ASC NULLS FIRST,i DESC NULLS LAST)
      FROM w WHERE i BETWEEN got.i-6 AND got.i))
    THEN RAISE EXCEPTION 'wrong NULL placement'; END IF;
  PERFORM vexec.window_aggregate(NULL::bigint,'sum(integer)',false,'{}',false,1/(i-i)) OVER () FROM w;
  BEGIN
    PERFORM vexec.window_aggregate(NULL::integer,'sum(integer)',false,'{}',true,i) OVER () FROM w;
    RAISE EXCEPTION 'wrong result type accepted';
  EXCEPTION WHEN datatype_mismatch THEN NULL; END;
END $$;
CREATE FUNCTION poly_step(n bigint,x anycompatible,y anycompatible) RETURNS bigint
LANGUAGE SQL IMMUTABLE AS 'SELECT n+1';
CREATE AGGREGATE poly(anycompatible,anycompatible)(SFUNC=poly_step,STYPE=bigint,INITCOND='0');
DO $$ BEGIN
  PERFORM vexec.window_aggregate(NULL::bigint,'poly(anycompatible,anycompatible)',false,'{}',true,i,i::numeric)
    OVER () FROM w;
  RAISE EXCEPTION 'implicit polymorphic coercion accepted';
EXCEPTION WHEN datatype_mismatch THEN NULL; END $$;
CREATE SEQUENCE inverse_calls;
CREATE SEQUENCE forward_batches;
CREATE FUNCTION add_batch(s bigint, xs int[]) RETURNS bigint LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF cardinality(xs)>1 THEN PERFORM nextval('forward_batches'); END IF;
  RETURN s+(SELECT sum(x) FROM unnest(xs) x);
END $$;
CREATE FUNCTION add_one(s bigint,x int) RETURNS bigint LANGUAGE SQL IMMUTABLE STRICT
RETURN vexec.batch_state(add_batch(s,ARRAY[x]));
CREATE FUNCTION drop_batch(s bigint,xs int[]) RETURNS bigint LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  PERFORM nextval('inverse_calls');
  IF 3=ANY(xs) THEN RETURN NULL; END IF;
  RETURN s-(SELECT sum(x) FROM unnest(xs) x);
END $$;
CREATE FUNCTION drop_one(s bigint,x int) RETURNS bigint LANGUAGE SQL IMMUTABLE STRICT
RETURN vexec.batch_state(drop_batch(s,ARRAY[x]));
CREATE AGGREGATE moving_sum(integer) (SFUNC=pg_catalog.int4_sum, STYPE=bigint, INITCOND='0',
  MSFUNC=add_one, MINVFUNC=drop_one, MSTYPE=bigint, MINITCOND='0');
SET vexec.mode = force;
DO $$
DECLARE q text; p jsonb;
BEGIN
  q := 'SELECT i,k,x,moving_sum(x) FILTER (WHERE i%4<>0) OVER win AS got,
    coalesce(sum(x) FILTER (WHERE i%4<>0) OVER win,0) AS want FROM w
    WINDOW win AS (PARTITION BY k ORDER BY i RANGE BETWEEN 12 PRECEDING AND 3 FOLLOWING)';
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||q INTO p;
  IF position('window_aggregate' in p::text)=0 THEN RAISE EXCEPTION 'missing window reducer %',p; END IF;
  EXECUTE 'CREATE TEMP TABLE results AS '||q;
  IF EXISTS(SELECT FROM results WHERE got IS DISTINCT FROM want)
    OR NOT (SELECT is_called FROM inverse_calls) OR NOT (SELECT is_called FROM forward_batches)
    THEN RAISE EXCEPTION 'moving batch transition, inverse or restart failed'; END IF;
END $$;
DROP SCHEMA vu_win CASCADE;
