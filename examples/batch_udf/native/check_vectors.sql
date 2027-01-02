-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- After vector_functions.sql, with a CUDA-enabled build.
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.batch_rows = 1024;
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE vector_flags AS
SELECT i, i%7 k, CASE WHEN i%37<>0 THEN i-2000 END AS x FROM generate_series(1,4103) i;
CREATE TEMP TABLE vector_ref AS
SELECT i,bit_count(x::bit(32))::int AS b FROM vector_flags WHERE i%3<>1;
CREATE TEMP TABLE vector_groups AS
SELECT k,sum(bit_count(x::bit(32))) AS b FROM vector_flags GROUP BY k;
SET LOCAL vexec.mode = force;
DO $$
DECLARE fmt text; device text; p jsonb; calls int; rows int;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH device IN ARRAY ARRAY['off','force'] LOOP
      PERFORM set_config('vexec.gpu',device,true);
      EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
               SELECT i,count_bits_vector(x) FROM vector_flags WHERE i%3<>1' INTO p;
      calls := (p->0->'Plan'->>'Vector UDF Calls')::int;
      rows := (p->0->'Plan'->>'Vector UDF Rows')::int;
      IF calls IS DISTINCT FROM 5 OR rows IS DISTINCT FROM (SELECT count(b)::int FROM vector_ref) THEN
        RAISE EXCEPTION 'expected direct scalar execution: %',p;
      END IF;
      CREATE TEMP TABLE vector_got AS
        SELECT i,count_bits_vector(x) AS b FROM vector_flags WHERE i%3<>1;
      IF EXISTS ((TABLE vector_got EXCEPT ALL TABLE vector_ref) UNION ALL
                 (TABLE vector_ref EXCEPT ALL TABLE vector_got)) THEN RAISE EXCEPTION 'wrong counts'; END IF;
      DROP TABLE vector_got;
      EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
               SELECT k,bit_total_vector(x) FROM vector_flags GROUP BY k' INTO p;
      calls := (p->0->'Plan'->>'Vector SFUNC Calls')::int;
      rows := (p->0->'Plan'->>'Vector SFUNC Rows')::int;
      IF calls IS DISTINCT FROM 5 OR rows IS DISTINCT FROM 3993 THEN
        RAISE EXCEPTION 'expected direct grouped execution: %',p;
      END IF;
      CREATE TEMP TABLE vector_got AS SELECT k,bit_total_vector(x) AS b FROM vector_flags GROUP BY k;
      IF EXISTS ((TABLE vector_got EXCEPT ALL TABLE vector_groups) UNION ALL
                 (TABLE vector_groups EXCEPT ALL TABLE vector_got)) THEN RAISE EXCEPTION 'wrong totals'; END IF;
      DROP TABLE vector_got;
      RAISE NOTICE '% gpu=%: % grouped vector calls over % rows',fmt,device,calls,rows;
    END LOOP;
  END LOOP;
END $$;
ROLLBACK;
