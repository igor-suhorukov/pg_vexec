-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_test;
CREATE SCHEMA direct_window;
SET search_path = direct_window, public;
CREATE FUNCTION frame_size(int) RETURNS bigint
AS '$libdir/vexec_test', 'vexec_test_frame_size'
LANGUAGE C WINDOW STABLE SUPPORT vexec.vector_function;
CREATE FUNCTION selective(int) RETURNS int AS '$libdir/vexec_test','vexec_test_selective'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = off;
CREATE TABLE numbers AS SELECT i, CASE WHEN i%5<>0 THEN i%7 END k
  FROM generate_series(1,4200) i;
SET vexec.batch_rows = 1024;
DO $$
DECLARE fmt text; w text; q text; p jsonb; calls int;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    PERFORM set_config('vexec.mode','force',true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT selective(i) FROM numbers' INTO p;
    IF (p->0->'Plan'->>'Vector UDF Rows')::int IS DISTINCT FROM 4196 OR
       (p->0->'Plan'->>'Rows Sent to PostgreSQL')::int IS DISTINCT FROM 4 OR
       EXISTS (SELECT FROM numbers WHERE selective(i) IS DISTINCT FROM i)
      THEN RAISE EXCEPTION 'incorrect selective replay: %',p; END IF;
    q := 'SELECT frame_size(v) OVER (ROWS UNBOUNDED PRECEDING) n,v
            FROM (SELECT selective(i) v FROM numbers OFFSET 0) sub';
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    IF (p->0->'Plan'->>'Window Input Rows Replayed')::int IS DISTINCT FROM 4 OR
       coalesce((p->0->'Plan'->>'Borrowed Input Batches')::int,0)<5
       THEN RAISE EXCEPTION 'expected borrowed runs around replay: %',p; END IF;
    EXECUTE 'SELECT count(*) FROM ('||q||') t WHERE n IS DISTINCT FROM v' INTO calls;
    IF calls<>0 THEN RAISE EXCEPTION 'changed window order around replay'; END IF;
    -- A later failing row must stay untouched when LIMIT consumes a clean prefix.
    EXECUTE 'SELECT frame_size(v) OVER (ROWS UNBOUNDED PRECEDING)
      FROM (SELECT selective(CASE WHEN i=10 THEN -1 ELSE i END) v FROM numbers OFFSET 0) s LIMIT 1' INTO calls;
    IF calls<>1 THEN RAISE EXCEPTION 'incorrect prefix'; END IF;
    FOREACH w IN ARRAY ARRAY[
      'ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW',
      'PARTITION BY k ORDER BY i ROWS BETWEEN 4 PRECEDING AND CURRENT ROW EXCLUDE CURRENT ROW',
      'ORDER BY i RANGE BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING'] LOOP
      q := ' FROM numbers WHERE i%3<>0 WINDOW w AS (' || w || ')';
      PERFORM set_config('vexec.mode','off',true);
      EXECUTE 'CREATE TEMP TABLE ref AS SELECT i, count(*) OVER w AS n' || q;
      PERFORM set_config('vexec.mode','force',true);
      EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT i, frame_size(i) OVER w' || q INTO p;
      calls := coalesce((p->0->'Plan'->>'Window Kernel Calls')::int,0);
      IF w LIKE '%ROWS%' AND calls=0 THEN RAISE EXCEPTION 'missing window kernel: %',p; END IF;
      IF w LIKE 'ROWS%' AND coalesce((p->0->'Plan'->>'Borrowed Input Batches')::int,0)=0
        THEN RAISE EXCEPTION 'input not borrowed: %',p; END IF;
      EXECUTE 'CREATE TEMP TABLE got AS SELECT i, frame_size(i) OVER w AS n' || q;
      IF EXISTS ((TABLE got EXCEPT ALL TABLE ref) UNION ALL (TABLE ref EXCEPT ALL TABLE got))
        THEN RAISE EXCEPTION 'incorrect frame sizes for %, %',fmt,w; END IF;
      DROP TABLE got, ref;
    END LOOP;
  END LOOP;
END $$;
DROP SCHEMA direct_window CASCADE;
