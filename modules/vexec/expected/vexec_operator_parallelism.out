-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE operator_input AS SELECT i AS id,i%101 AS a,i%17+1 AS b
  FROM generate_series(1,655360)i;
ANALYZE operator_input;
CREATE FUNCTION pg_temp.planned_workers(q text) RETURNS int LANGUAGE plpgsql AS $$
DECLARE p jsonb; n int;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  SELECT max(value::int) INTO n FROM jsonb_path_query(p,'$.**."Workers Planned"') AS j(value);
  RETURN coalesce(n,0);
END $$;
DO $$
DECLARE old_workers int; new_workers int; old_sum int; new_sum int; answer bigint;
BEGIN
  SET LOCAL vexec.mode=force;
  SET LOCAL max_parallel_workers_per_gather=8;
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  SET LOCAL min_parallel_table_scan_size='8MB';
  SET LOCAL vexec.enable_operator_parallelism=off;
  old_workers:=pg_temp.planned_workers('SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input');
  old_sum:=pg_temp.planned_workers('SELECT sum(id) FROM operator_input');
  SET LOCAL vexec.enable_operator_parallelism=on;
  new_workers:=pg_temp.planned_workers('SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input');
  new_sum:=pg_temp.planned_workers('SELECT sum(id) FROM operator_input');
  IF old_workers<=0 OR new_workers<=old_workers OR new_workers>8 THEN
    RAISE EXCEPTION 'operator work did not size workers: % -> %',old_workers,new_workers; END IF;
  IF old_sum IS DISTINCT FROM new_sum THEN RAISE EXCEPTION 'plain sum worker rule changed'; END IF;
  IF pg_temp.planned_workers('SELECT sum(length(reverse(a::text))) FROM operator_input')<=old_workers THEN
    RAISE EXCEPTION 'row expression costs ignored'; END IF;
  SET LOCAL vexec.scan_rows_per_worker=0;
  IF pg_temp.planned_workers('SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input')<>old_workers THEN
    RAISE EXCEPTION 'zero row budget ignored'; END IF;
  SET LOCAL vexec.scan_rows_per_worker=163840;
  SET LOCAL max_parallel_workers_per_gather=0;
  IF pg_temp.planned_workers('SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input')<>0 THEN
    RAISE EXCEPTION 'serial limit ignored'; END IF;
  -- SET invalidates a generic plan, so disabling takes effect on EXECUTE.
  SET LOCAL max_parallel_workers_per_gather=8;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'PREPARE operator_param AS SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input';
  EXECUTE 'EXECUTE operator_param' INTO answer;
  IF pg_temp.planned_workers('EXECUTE operator_param')<>new_workers THEN
    RAISE EXCEPTION 'prepared worker count differs'; END IF;
  SET LOCAL vexec.enable_operator_parallelism=off;
  IF pg_temp.planned_workers('EXECUTE operator_param')<>old_workers THEN
    RAISE EXCEPTION 'off did not invalidate cached plan'; END IF;
  IF answer IS DISTINCT FROM (SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input) THEN
    RAISE EXCEPTION 'parallel arithmetic answer differs'; END IF;
  EXECUTE 'DEALLOCATE operator_param';
END $$;
ALTER TABLE operator_input SET (parallel_workers=2);
DO $$
DECLARE enabled bool;
BEGIN
  SET LOCAL vexec.mode=force;
  SET LOCAL max_parallel_workers_per_gather=8;
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  FOREACH enabled IN ARRAY ARRAY[false,true] LOOP
    PERFORM set_config('vexec.enable_operator_parallelism',enabled::text,true);
    IF pg_temp.planned_workers('SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input')<>2 THEN
      RAISE EXCEPTION 'explicit worker count ignored'; END IF;
  END LOOP;
END $$;
-- The partial sums receive batches from the retained parallel scan.
-- Preserve the requested worker count and handle a missing attribute.
ALTER TABLE operator_input ADD COLUMN extra int DEFAULT 2;
DO $$
DECLARE q text := 'SELECT sum(id),sum(a),sum(b),sum(extra) FROM operator_input';
        p jsonb; native record; actual record;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=2;
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO native;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
  IF pg_temp.planned_workers(q) <> 2 OR NOT jsonb_path_exists(p,
      '$.** ? (@."Custom Plan Provider" == "VecScan" && @."Parallel Aware" == true)') THEN
    RAISE EXCEPTION 'missing parallel batch input: %',p;
  END IF;
  EXECUTE q INTO actual;
  IF actual IS DISTINCT FROM native THEN RAISE EXCEPTION 'wrong partial sums'; END IF;
END $$;
ALTER TABLE operator_input SET (parallel_workers=0);
DO $$
BEGIN
  SET LOCAL vexec.mode=force;
  SET LOCAL vexec.enable_operator_parallelism=on;
  SET LOCAL max_parallel_workers_per_gather=8;
  IF pg_temp.planned_workers('SELECT sum((a+7)*(b+3)/(b+1)) FROM operator_input')<>0 THEN
    RAISE EXCEPTION 'explicit serial reloption ignored'; END IF;
END $$;
DROP FUNCTION pg_temp.planned_workers(text);
DROP TABLE operator_input;
RESET vexec.mode;
