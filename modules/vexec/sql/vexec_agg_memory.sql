-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE FUNCTION pg_temp.child_sum_trans(internal,int) RETURNS internal
AS '$libdir/vexec_test','vexec_test_agg_child_trans' LANGUAGE C;
CREATE FUNCTION pg_temp.child_sum_final(internal) RETURNS bigint
AS '$libdir/vexec_test','vexec_test_agg_child_final' LANGUAGE C STRICT;
CREATE AGGREGATE pg_temp.child_sum(int) (
  SFUNC=pg_temp.child_sum_trans, STYPE=internal, FINALFUNC=pg_temp.child_sum_final
);
CREATE TEMP TABLE memory_input AS SELECT i AS id,i%129 AS k,
  CASE WHEN i%17=0 THEN NULL ELSE i%29-14 END AS a
  FROM generate_series(1,8193) i;
ANALYZE memory_input;
-- A leaf context and an aggregate's child contexts both count toward the
-- same exact budget. Check answers in memory and after partition spill.
DO $$
DECLARE budget text; fmt text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL hash_mem_multiplier=1;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH budget IN ARRAY ARRAY['16MB','64kB'] LOOP
      PERFORM set_config('work_mem',budget,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT id,sum(a),count(*) FROM memory_input GROUP BY id',
        'SELECT k,pg_temp.child_sum(a) FROM memory_input GROUP BY k',
        'SELECT k,pg_temp.child_sum(a),sum(a) FROM memory_input GROUP BY k',
        'SELECT k,pg_temp.child_sum(a) FROM memory_input WHERE a IS NULL GROUP BY k',
        'SELECT pg_temp.child_sum(a) FROM memory_input WHERE false',
        'SELECT k,array_agg(a ORDER BY id) FROM memory_input GROUP BY k'
      ] LOOP
        SET LOCAL vexec.mode=off;
        EXECUTE 'CREATE TEMP TABLE memory_ref AS '||q;
        SET LOCAL vexec.mode=force;
        EXECUTE 'CREATE TEMP TABLE memory_got AS '||q;
        IF EXISTS ((TABLE memory_ref EXCEPT ALL TABLE memory_got) UNION ALL
                   (TABLE memory_got EXCEPT ALL TABLE memory_ref)) THEN
          RAISE EXCEPTION 'aggregate memory mismatch in % at % for %',fmt,budget,q;
        END IF;
        DROP TABLE memory_ref,memory_got;
      END LOOP;
      EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT k,pg_temp.child_sum(a) FROM memory_input GROUP BY k' INTO p;
      IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' THEN
        RAISE EXCEPTION 'child-context aggregate did not use VecAgg: %',p;
      END IF;
      IF budget='16MB' AND coalesce((p#>>'{0,Plan,Memory Usage}')::int,0)<128 THEN
        RAISE EXCEPTION 'child allocations missing from memory usage: %',p;
      END IF;
      IF budget='64kB' AND NOT jsonb_path_exists(p,'$.**."Spilled Rows" ? (@ > 0)') THEN
        RAISE EXCEPTION 'child allocations did not trigger spill: %',p;
      ELSIF budget='16MB' AND jsonb_path_exists(p,'$.**."Spilled Rows" ? (@ > 0)') THEN
        RAISE EXCEPTION 'unexpected spill with ample memory: %',p;
      END IF;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE memory_input;
DROP AGGREGATE pg_temp.child_sum(int);
DROP FUNCTION pg_temp.child_sum_final(internal),pg_temp.child_sum_trans(internal,int);
RESET vexec.mode;
