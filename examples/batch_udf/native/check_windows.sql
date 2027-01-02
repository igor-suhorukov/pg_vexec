-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- After vector_functions.sql and window_functions.sql, with a CUDA-enabled build.
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE readings AS
SELECT i, i%3 k, CASE WHEN i%11<>0 THEN i%29-14 END flags FROM generate_series(1,3201) i;
CREATE TEMP TABLE reference_groups AS SELECT k,bit_total_vector(DISTINCT flags) AS b FROM readings GROUP BY k;
CREATE TEMP TABLE reference_frames AS
SELECT i,(SELECT coalesce(sum(bit_count(v::bit(32))),0)::bigint
          FROM (SELECT DISTINCT unnest(vals) AS v) d) AS b
FROM (SELECT i,array_agg(flags) OVER (PARTITION BY k ORDER BY i ROWS BETWEEN 6 PRECEDING AND CURRENT ROW) vals
      FROM readings WHERE i<=50) s;
SET LOCAL vexec.mode = force;
DO $$
DECLARE fmt text; device text; p jsonb;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH device IN ARRAY ARRAY['off','force'] LOOP
      PERFORM set_config('vexec.gpu',device,true);
      EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT k,bit_total_vector(DISTINCT flags ORDER BY flags DESC)
               FROM readings GROUP BY k' INTO p;
      IF coalesce((p->0->'Plan'->>'Vector SFUNC Rows')::int,0) <> 87 THEN
        RAISE EXCEPTION 'expected three groups of 29 distinct non-NULL inputs: %',p; END IF;
      IF EXISTS (SELECT k,bit_total_vector(DISTINCT flags ORDER BY flags DESC) FROM readings GROUP BY k
                 EXCEPT ALL TABLE reference_groups) THEN RAISE EXCEPTION 'wrong ordered aggregate'; END IF;
      CREATE TEMP TABLE got AS SELECT i,bit_total_distinct_window(flags) OVER
        (PARTITION BY k ORDER BY i ROWS BETWEEN 6 PRECEDING AND CURRENT ROW) AS b FROM readings WHERE i<=50;
      IF EXISTS ((TABLE got EXCEPT ALL TABLE reference_frames) UNION ALL (TABLE reference_frames EXCEPT ALL TABLE got))
        THEN RAISE EXCEPTION 'wrong distinct window'; END IF;
      DROP TABLE got;
      RAISE NOTICE '% gpu=%: checked ordered aggregate and distinct window',fmt,device;
    END LOOP;
  END LOOP;
END $$;
ROLLBACK;
