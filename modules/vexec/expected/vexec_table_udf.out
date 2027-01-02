-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_test;
CREATE FUNCTION pg_temp.r(int) RETURNS TABLE(x int, y bigint)
AS '$libdir/vexec_test','vexec_test_range' LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
SET vexec.batch_rows=1024;
DO $$
DECLARE fmt text; p jsonb; q text := 'SELECT t.n,r.x,r.y FROM (VALUES (0),(2053),(NULL),(4),(1)) t(n)
  LEFT JOIN LATERAL pg_temp.r(n) r ON r.x % 2 = 1';
BEGIN
  PERFORM set_config('vexec.mode','off',true);
  EXECUTE 'CREATE TEMP TABLE tab_ref AS '||q;
  FOREACH fmt IN ARRAY ARRAY['arrow','postgres'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    PERFORM set_config('vexec.mode','force',true);
    EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) '||q INTO p;
    IF position('VecTableFunction' in p::text)=0 THEN RAISE EXCEPTION 'missing producer: %',p; END IF;
    EXECUTE 'CREATE TEMP TABLE tab_got AS '||q;
    IF EXISTS ((TABLE tab_got EXCEPT ALL TABLE tab_ref) UNION ALL (TABLE tab_ref EXCEPT ALL TABLE tab_got))
      THEN RAISE EXCEPTION 'incorrect table results'; END IF;
    DROP TABLE tab_got;
  END LOOP;
END $$;
-- Input batches are counted once by the shared vector executor.
SET vexec.mode = force;
DO $$
BEGIN
  IF NOT EXISTS (
    SELECT FROM vexec_test.otel_report('SELECT * FROM pg_temp.r(2053)')
    WHERE name = 'VecTableFunction' AND key = 'vexec.rows_in' AND value = '2053'
  ) THEN
    RAISE EXCEPTION 'incorrect VecTableFunction input row count';
  END IF;
END $$;
RESET vexec.mode;
