-- Run in a scratch database with vexec preloaded.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
BEGIN;
SET LOCAL vexec.mode=off;
CREATE TABLE bound_oracle WITH (parallel_workers=3) AS
 SELECT i, k, CASE WHEN k IS NOT NULL THEN md5(k::text) END t
 FROM (SELECT i, CASE WHEN i%43=0 THEN NULL
                      WHEN i%3=0 THEN (i%79)-40 ELSE i END k
       FROM generate_series(1,600000) i) s;
ALTER TABLE bound_oracle ALTER k SET (n_distinct=30000), ALTER t SET (n_distinct=30000);
ANALYZE bound_oracle;
SET LOCAL max_parallel_workers_per_gather=3;
SET LOCAL min_parallel_table_scan_size=0;
SET LOCAL parallel_setup_cost=0;
SET LOCAL parallel_tuple_cost=0;
SET LOCAL cpu_operator_cost=0.25;
SET LOCAL work_mem='64MB';
DO $$
DECLARE q text; budget text; plan json; checked int := 0; pruned int := 0;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT k,count(*) FROM bound_oracle GROUP BY 1 ORDER BY 2 DESC,1 LIMIT 1',
    'SELECT t,count(*) FROM bound_oracle GROUP BY 1 ORDER BY 2 DESC,1 LIMIT 64',
    'SELECT t,count(*) FROM bound_oracle GROUP BY 1 ORDER BY 2 DESC,1 LIMIT 13 OFFSET 9',
    'SELECT k,t,count(*) FROM bound_oracle GROUP BY 1,2 ORDER BY 3 DESC,2,1 LIMIT 10',
    'SELECT k,count(*) FROM bound_oracle GROUP BY 1 HAVING count(*)<5000 ORDER BY 2 DESC,1 LIMIT 10',
    'SELECT t,count(*) FILTER (WHERE i%4=1) FROM bound_oracle GROUP BY 1 ORDER BY 2 DESC,1 LIMIT 10',
    'SELECT t,count(*),sum(i) FROM bound_oracle GROUP BY 1 ORDER BY 2 DESC,1 LIMIT 10',
    'SELECT k,count(*) FROM bound_oracle GROUP BY 1 ORDER BY 2 DESC,1 LIMIT 65'
  ] LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE ref AS ' || q;
    FOREACH budget IN ARRAY ARRAY['64MB','1MB','0'] LOOP
      SET LOCAL vexec.mode=force;
      PERFORM set_config('vexec.repartition_shared_memory',budget,true);
      EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) CREATE TEMP TABLE got AS ' || q INTO plan;
      IF plan::text ~ '"Partial Groups Pruned": [1-9]' THEN pruned := pruned+1; END IF;
      SET LOCAL vexec.mode=off;
      IF EXISTS ((TABLE got EXCEPT ALL TABLE ref) UNION ALL (TABLE ref EXCEPT ALL TABLE got))
        THEN RAISE EXCEPTION 'result mismatch at % for %',budget,q; END IF;
      DROP TABLE got;
      checked := checked + 1;
    END LOOP;
    DROP TABLE ref;
  END LOOP;
  IF pruned < 2 OR checked <> 24 THEN RAISE EXCEPTION 'insufficient coverage'; END IF;
END $$;
ROLLBACK;
