-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Run after functions.sql on a CUDA build.
\set ON_ERROR_STOP on
BEGIN;
CREATE TEMP TABLE flags AS
SELECT i, (i-1)/900 AS g, CASE WHEN i%37<>0 THEN i-2000 END AS x
FROM generate_series(1,4103) i;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.batch_rows = 1024;
SET LOCAL vexec.mode = force;
DO $$
DECLARE device text; p jsonb; calls int; rows int;
BEGIN
  FOREACH device IN ARRAY ARRAY['off','force'] LOOP
    PERFORM set_config('vexec.gpu',device,true);
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON)
             SELECT g,bit_total(x) FROM flags GROUP BY g' INTO p;
    calls := (p->0->'Plan'->>'Batch SFUNC Calls')::int;
    rows := (p->0->'Plan'->>'Batch SFUNC Rows')::int;
    IF rows IS DISTINCT FROM 3993 OR calls IS NULL OR calls NOT BETWEEN 5 AND 15 THEN
      RAISE EXCEPTION 'missing native batch transitions in % mode: %', device,p;
    END IF;
    IF EXISTS (SELECT g FROM flags GROUP BY g
               HAVING bit_total(x) IS DISTINCT FROM sum(bit_count(x::bit(32)))) THEN
      RAISE EXCEPTION 'incorrect bit total in % mode',device;
    END IF;
    RAISE NOTICE 'vexec.gpu=%, % native transitions, % rows',device,calls,rows;
  END LOOP;
END $$;
ROLLBACK;
