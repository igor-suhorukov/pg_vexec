-- SPDX-License-Identifier: Apache-2.0
-- Test the complete aggregate path when the cheaper standalone scan emits rows.
SET vexec.mode=off;
CREATE TABLE agg_input AS
SELECT i a, i%23 b, (i%128)::smallint k, nullif(i%31,0)::bigint n,
       CASE WHEN i%7<>0 THEN i%11 END c, (i%37)::float8 f
FROM generate_series(1,80000) i;
ALTER TABLE agg_input ADD COLUMN d int DEFAULT 42;
CREATE UNIQUE INDEX ON agg_input(a);
ANALYZE agg_input;
CREATE FUNCTION pg_temp.assert_input(q text, use_batches boolean, workers int DEFAULT 0)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE p jsonb; scan boolean;
BEGIN
  PERFORM set_config('max_parallel_workers_per_gather',workers::text,true);
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE native_groups AS '||q;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  scan := jsonb_path_exists(p,'$.** ? (@."Custom Plan Provider" == "VecScan")');
  IF scan <> use_batches OR (use_batches AND NOT
      jsonb_path_exists(p,'$.** ? (@."Custom Plan Provider" == "VecAgg")')) THEN
    RAISE EXCEPTION 'unexpected aggregate input for %: %', q,p;
  END IF;
  IF workers>0 AND NOT jsonb_path_exists(p,
      '$.** ? (@."Custom Plan Provider" == "VecScan" && @."Parallel Aware" == true)') THEN
    RAISE EXCEPTION 'expected parallel batch input for %: %',q,p;
  END IF;
  EXECUTE 'CREATE TEMP TABLE actual_groups AS '||q;
  SET LOCAL vexec.mode=off;
  IF EXISTS ((TABLE native_groups EXCEPT ALL TABLE actual_groups)
             UNION ALL (TABLE actual_groups EXCEPT ALL TABLE native_groups)) THEN
    RAISE EXCEPTION 'wrong answer for %',q;
  END IF;
  DROP TABLE native_groups, actual_groups;
END $$;
DO $$
DECLARE layout text;
BEGIN
  FOREACH layout IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',layout,true);
    PERFORM pg_temp.assert_input('SELECT count(*),avg(b),sum(c),min(n),max(f),count(d) AS present FROM agg_input',true);
    PERFORM pg_temp.assert_input('SELECT count(a) ca,count(k) ck,count(n) cn,count(f) cf FROM agg_input',true);
    PERFORM pg_temp.assert_input('SELECT k,count(*),avg(b),min(n),sum(c),max(d) FROM agg_input GROUP BY k',true);
    PERFORM pg_temp.assert_input('SELECT n,sum(a) sa,sum(b) sb,sum(c) sc FROM agg_input GROUP BY n',true);
    PERFORM pg_temp.assert_input('SELECT a,sum(b) sb,sum(c) sc,max(n) FROM agg_input GROUP BY a',false);
    PERFORM pg_temp.assert_input('SELECT count(*) FILTER(WHERE a<0),sum(b) FILTER(WHERE c=4),max(d) FROM agg_input',true);
    PERFORM pg_temp.assert_input('SELECT count(*) FILTER(WHERE n IS NULL),avg(b) FILTER(WHERE c IS NOT NULL),min(d) FROM agg_input',true);
    PERFORM pg_temp.assert_input('SELECT k,sum(b) FILTER(WHERE 6>c),count(*) FILTER(WHERE a>0),max(d) FROM agg_input GROUP BY k',true);
    PERFORM pg_temp.assert_input('SELECT sum(a+b) sa,sum(c-d) sc FROM agg_input',true);
    PERFORM pg_temp.assert_input('SELECT k,sum(b*c) sb,sum(a*d) sa FROM agg_input GROUP BY k',true);
    PERFORM pg_temp.assert_input('SELECT min(a),max(a) FROM agg_input',false);
    PERFORM pg_temp.assert_input('SELECT avg(a),sum(b),min(c),max(d) FROM agg_input WHERE a=7',false);
  END LOOP;
  SET LOCAL work_mem='64kB';
  PERFORM pg_temp.assert_input('SELECT k,sum(a) sa,sum(b) sb,sum(c) sc FROM agg_input GROUP BY k',true);
  SET LOCAL vexec.min_rows=100000;
  PERFORM pg_temp.assert_input('SELECT avg(a),min(b),max(c),count(n) FROM agg_input',false);
END $$;
ALTER TABLE agg_input SET (parallel_workers=2);
DO $$
BEGIN
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  PERFORM pg_temp.assert_input('SELECT count(*),avg(b),sum(c),min(n),max(f),count(d) AS present FROM agg_input',true,2);
  PERFORM pg_temp.assert_input('SELECT sum(a) FILTER (WHERE b<15),count(*) FILTER (WHERE c>0),min(d) FROM agg_input',true,2);
  PERFORM pg_temp.assert_input('SELECT sum(b*c) sb,sum(a*d) sa FROM agg_input',true,2);
  PERFORM pg_temp.assert_input('SELECT b,count(*),min(a),max(k),sum(c) FROM agg_input GROUP BY b',true,2);
END $$;
-- Preserve intermediate overflow and skip arithmetic on filtered-out inputs.
UPDATE agg_input SET b=2147483647 WHERE a=1;
DO $$
DECLARE mode text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH mode IN ARRAY ARRAY['off','auto'] LOOP
    PERFORM set_config('vexec.mode',mode,true);
    BEGIN
      EXECUTE 'SELECT sum(a+b),sum(c*d) FROM agg_input';
      RAISE EXCEPTION 'missed integer overflow in %',mode;
    EXCEPTION WHEN numeric_value_out_of_range THEN
      IF SQLERRM <> 'integer out of range' THEN RAISE; END IF;
    END;
  END LOOP;
  PERFORM pg_temp.assert_input('SELECT sum(a+b) FILTER (WHERE a>1) sa,sum(c*d) sc FROM agg_input',false);
END $$;
DROP TABLE agg_input;
-- A cross join under count(*) supplies slots with no attributes. Exercise
-- empty, full and partial input batches in both layouts.
CREATE TEMP TABLE agg_cross AS SELECT i FROM generate_series(1,65) i;
ANALYZE agg_cross;
DO $$
DECLARE layout text; n int; q text; p jsonb; got bigint;
BEGIN
  SET LOCAL vexec.mode=force;
  SET LOCAL vexec.batch_rows=1024;
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH layout IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',layout,true);
    FOREACH n IN ARRAY ARRAY[0,64,65] LOOP
      q := format('SELECT count(*) FROM agg_cross a CROSS JOIN agg_cross b WHERE a.i<=%s AND b.i<=64',n);
      EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON, TIMING OFF) '||q INTO p;
      IF p #>> '{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' OR
         p #>> '{0,Plan,Input}' IS DISTINCT FROM 'rows' OR
         (p #>> '{0,Plan,Batches}')::int IS DISTINCT FROM (64*n+1023)/1024 THEN
        RAISE EXCEPTION 'unexpected count plan for %: %',q,p;
      END IF;
      EXECUTE q INTO got;
      IF got IS DISTINCT FROM 64*n THEN
        RAISE EXCEPTION 'wrong count for %: %',q,got;
      END IF;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE agg_cross;
RESET vexec.mode;
