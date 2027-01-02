-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Run after sklearn_train.py, sklearn.sql and sklearn_buffers.sql.
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.batch_rows = 1024;
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE sklearn_features AS
SELECT i, CASE WHEN i % 37 <> 0 THEN (i - 2000)::double precision END AS x,
          CASE WHEN i % 41 <> 0 THEN (i % 59)::double precision END AS y
FROM generate_series(1, 4103) i;

-- Save singleton predictions for comparison with both vector layouts.
CREATE TEMP TABLE sklearn_reference AS
SELECT i, sklearn_predict(x,y) AS array_score,
          sklearn_predict_buffers(x,y) AS buffer_score
FROM sklearn_features;

DO $test$
DECLARE
  mode text;
  fmt text;
  batch_size integer;
  implementation text;
  scenario text;
  query text;
  p jsonb;
  calls integer;
  rows integer;
  expected_rows integer;
  call_counter text;
  row_counter text;
BEGIN
  FOREACH mode IN ARRAY ARRAY['off', 'force'] LOOP
    PERFORM set_config('vexec.mode',mode,true);
    FOREACH fmt IN ARRAY ARRAY['postgres', 'arrow'] LOOP
      PERFORM set_config('vexec.batch_format',fmt,true);
      -- Filters and the final partial batch exercise incomplete validity bytes.
      FOREACH batch_size IN ARRAY ARRAY[1024, 2048] LOOP
        PERFORM set_config('vexec.batch_rows',batch_size::text,true);
        FOREACH implementation IN ARRAY ARRAY['sklearn_predict', 'sklearn_predict_buffers'] LOOP
          FOREACH scenario IN ARRAY ARRAY['all', 'filtered', 'constant', 'nulls', 'empty'] LOOP
            query := format('SELECT i, %I(x,%s) AS score, 2*x-(%s) AS expected FROM sklearn_features%s',
                            implementation,
                            CASE scenario WHEN 'constant' THEN '1::double precision'
                                          WHEN 'nulls' THEN 'NULL::double precision' ELSE 'y' END,
                            CASE scenario WHEN 'constant' THEN '1::double precision'
                                          WHEN 'nulls' THEN 'NULL::double precision' ELSE 'y' END,
                            CASE scenario WHEN 'filtered' THEN ' WHERE i%3=1'
                                          WHEN 'empty' THEN ' WHERE i<0' ELSE '' END);
            EXECUTE format('SELECT count(*) FROM (%s) s',query) INTO expected_rows;
            EXECUTE format('SELECT count(*) FROM (%s) s WHERE
                             (score IS NULL) <> (expected IS NULL) OR
                             abs(score-expected) > 1e-9*greatest(1,abs(expected))',query) INTO rows;
            IF rows <> 0 THEN
              RAISE EXCEPTION 'incorrect % predictions: mode=%, format=%, batch=%, scenario=%',
                              implementation,mode,fmt,batch_size,scenario;
            END IF;
            IF scenario IN ('all','filtered','empty') THEN
              EXECUTE format('SELECT count(*) FROM (%s) s JOIN sklearn_reference r USING (i)
                               WHERE (score IS NULL) <> (r.array_score IS NULL)
                                  OR abs(score-r.array_score) > 1e-9*greatest(1,abs(r.array_score))
                                  OR (score IS NULL) <> (r.buffer_score IS NULL)
                                  OR abs(score-r.buffer_score) > 1e-9*greatest(1,abs(r.buffer_score))',
                             query) INTO rows;
              IF rows <> 0 THEN RAISE EXCEPTION 'predictions differ from singleton reference'; END IF;
            END IF;
            EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) ' || query INTO p;
            call_counter := CASE implementation WHEN 'sklearn_predict' THEN 'Batch UDF Calls'
                                               ELSE 'Vector UDF Calls' END;
            row_counter := CASE implementation WHEN 'sklearn_predict' THEN 'Batch UDF Rows'
                                              ELSE 'Vector UDF Rows' END;
            SELECT coalesce(sum(value::text::integer),0) INTO calls
              FROM jsonb_path_query(p,format('strict $.**."%s"',call_counter)::jsonpath) value;
            SELECT coalesce(sum(value::text::integer),0) INTO rows
              FROM jsonb_path_query(p,format('strict $.**."%s"',row_counter)::jsonpath) value;
            IF mode='force' AND expected_rows>0 AND
               (rows<>expected_rows OR calls<2 OR calls>=expected_rows) THEN
              RAISE EXCEPTION 'missing batch execution: %',p;
            ELSIF mode='off' AND calls<>0 THEN
              RAISE EXCEPTION 'unexpected vector calls with vexec disabled: %',p;
            END IF;
          END LOOP;
        END LOOP;
        RAISE NOTICE 'scikit-learn checks passed: mode=%, format=%, batch_rows=%',mode,fmt,batch_size;
      END LOOP;
    END LOOP;
  END LOOP;
END
$test$;
ROLLBACK;
