-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Run with psql after installing the native CUDA and PyTorch examples.
\set ON_ERROR_STOP on
BEGIN;
CREATE TEMP TABLE features AS
SELECT i, CASE WHEN i % 37 <> 0 THEN i - 2000 END AS x, i % 59 AS y
FROM generate_series(1, 4103) i;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.batch_rows = 1024;
SET LOCAL vexec.mode = force;
DO $$
DECLARE
  device_mode text;
  plan jsonb;
  calls integer;
  batch_rows integer;
  query text := 'SELECT i, count_bits(x) AS bits, predict(x::real,y::real) AS score
                 FROM features WHERE i % 3 = 1';
BEGIN
  FOREACH device_mode IN ARRAY ARRAY['off', 'force'] LOOP
    PERFORM set_config('vexec.gpu', device_mode, true);
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) ' || query INTO plan;
    calls := (plan->0->'Plan'->>'Batch UDF Calls')::integer;
    batch_rows := (plan->0->'Plan'->>'Batch UDF Rows')::integer;
    IF calls IS NULL OR calls < 2 OR calls >= batch_rows OR batch_rows IS DISTINCT FROM 2736 THEN
      RAISE EXCEPTION 'expected two batched UDFs in % mode: %', device_mode, plan;
    END IF;

    EXECUTE 'CREATE TEMP TABLE predictions AS ' || query;
    IF EXISTS (SELECT 1 FROM predictions JOIN features USING (i)
               WHERE bits IS DISTINCT FROM bit_count(x::bit(32))::integer
                  OR score IS DISTINCT FROM (2*x-y)::real)
       OR (SELECT count(*) FROM predictions) <> 1368 THEN
      RAISE EXCEPTION 'incorrect predictions or bit counts in % mode', device_mode;
    END IF;
    DROP TABLE predictions;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
             SELECT i%3,positive_predictions(x::real,y::real) FROM features GROUP BY 1' INTO plan;
    calls := (plan->0->'Plan'->>'Batch SFUNC Calls')::integer;
    batch_rows := (plan->0->'Plan'->>'Batch SFUNC Rows')::integer;
    IF calls IS DISTINCT FROM 15 OR batch_rows IS DISTINCT FROM 4103 THEN
      RAISE EXCEPTION 'missing grouped inference batches in % mode: %',device_mode,plan;
    END IF;
    IF EXISTS (SELECT i%3 FROM features GROUP BY 1 HAVING
               positive_predictions(x::real,y::real) <> count(*) FILTER (WHERE 2*x-y>0)) THEN
      RAISE EXCEPTION 'incorrect positive prediction count in % mode',device_mode;
    END IF;
    RAISE NOTICE 'vexec.gpu=%: % model aggregate calls for % rows', device_mode, calls, batch_rows;
  END LOOP;
END $$;
ROLLBACK;
