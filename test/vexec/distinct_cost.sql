-- SPDX-License-Identifier: Apache-2.0
-- psql -X -v am=heap -f distinct_cost.sql (or -v am=vexec_parquet).
-- Compare Q9-shaped groupings with and without a second scan. Each value
-- is the median of three runs, alternating which setting runs first.
\set ON_ERROR_STOP on
BEGIN;
CREATE TABLE distinct_cost_input (g int, few int, many int, i int, n numeric)
  USING :"am";
INSERT INTO distinct_cost_input
  SELECT i % 64, (i / 64) % 4, i / 64, i, i::numeric
  FROM generate_series(0, 131071) i;
ANALYZE distinct_cost_input;
SET LOCAL min_parallel_table_scan_size = 0;
SET LOCAL parallel_tuple_cost = 0;
SET LOCAL parallel_setup_cost = 0;
SET LOCAL max_parallel_workers_per_gather = 2;
SET LOCAL vexec.mode = auto;
SET LOCAL jit = off;
CREATE TEMP TABLE trials
  (pairs int, states text, memory text, split_allowed boolean, used_split boolean,
   elapsed_ms numeric, temp_blocks int);
DO $$
DECLARE
  key_col text;
  companions text;
  mem text;
  allow_split boolean;
  plan jsonb;
BEGIN
  FOREACH key_col IN ARRAY ARRAY['few', 'many'] LOOP
    FOREACH companions IN ARRAY ARRAY['sum(i)', 'sum(n), avg(i), count(*)'] LOOP
      FOREACH mem IN ARRAY ARRAY['1MB', '64MB'] LOOP
        PERFORM set_config('work_mem', mem, true);
        FOR trial IN 1..3 LOOP
          FOR setting IN 0..1 LOOP
            allow_split := (trial + setting) % 2 = 1;
            PERFORM set_config('vexec.enable_agg_split', allow_split::text, true);
            EXECUTE format('EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, FORMAT JSON)
                           SELECT g, count(DISTINCT %I), %s FROM distinct_cost_input GROUP BY g',
                           key_col, companions) INTO plan;
            INSERT INTO trials VALUES
              (CASE key_col WHEN 'few' THEN 4 ELSE 2048 END, companions, mem, allow_split,
               plan::text LIKE '%VecAggJoin%', (plan #>> '{0,Execution Time}')::numeric,
               (plan #>> '{0,Plan,Temp Written Blocks}')::int);
          END LOOP;
        END LOOP;
      END LOOP;
    END LOOP;
  END LOOP;
END $$;
SELECT pairs, states, memory, split_allowed, used_split,
       round(percentile_disc(0.5) WITHIN GROUP (ORDER BY elapsed_ms), 1) AS median_ms,
       percentile_disc(0.5) WITHIN GROUP (ORDER BY temp_blocks) AS median_temp_blocks
FROM trials GROUP BY pairs, states, memory, split_allowed, used_split ORDER BY 1, 2, 3, 4;
ROLLBACK;

-- Optional ClickBench measurement on populated hits, e.g. -v q9_relation=hits.
\if :{?q9_relation}
BEGIN;
SET LOCAL jit = off;
SET LOCAL work_mem = '64MB';
SET LOCAL vexec.mode = auto;
SET LOCAL min_parallel_table_scan_size = 0;
SET LOCAL max_parallel_workers_per_gather = 2;
CREATE TEMP TABLE q9_relation AS SELECT :'q9_relation'::regclass AS rel;
CREATE TEMP TABLE q9_trials (allowed bool, split bool, ms numeric);
DO $$
DECLARE
  q text;
  p jsonb;
  allowed bool;
BEGIN
  SELECT format('EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON)
                 SELECT "RegionID", sum("AdvEngineID"), count(*) c, avg("ResolutionWidth"),
                        count(DISTINCT "UserID") FROM %s GROUP BY "RegionID" ORDER BY c DESC LIMIT 10', rel)
  INTO q FROM q9_relation;
  FOR i IN 1..12 LOOP
    allowed := i % 4 IN (0,1);
    PERFORM set_config('vexec.enable_agg_split', allowed::text, true);
    EXECUTE q INTO p;
    INSERT INTO q9_trials VALUES (allowed, p::text LIKE '%VecAggJoin%', (p #>> '{0,Execution Time}')::numeric);
  END LOOP;
END $$;
SELECT allowed, split, percentile_disc(0.5) WITHIN GROUP (ORDER BY ms) AS median_ms
FROM q9_trials GROUP BY 1,2 ORDER BY 1,2;
ROLLBACK;
\endif
