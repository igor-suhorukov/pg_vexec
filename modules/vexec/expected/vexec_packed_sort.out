-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE packed_input (id int NOT NULL,k int NOT NULL,a int);
INSERT INTO packed_input SELECT i,i%17,NULLIF(i%31,0) FROM generate_series(-8192,8192)i;
INSERT INTO packed_input VALUES
  (-2147483648,-2147483648,1),(2147483647,-2147483648,2),
  (-2147483648,2147483647,NULL),(2147483647,2147483647,4);
ANALYZE packed_input;
DO $$
DECLARE fmt text; mem text; q text; direction text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH mem IN ARRAY ARRAY['64kB','256MB'] LOOP
      PERFORM set_config('work_mem',mem,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT id,k,sum(a) OVER w AS s,count(a) OVER w AS n,
         min(a) OVER w AS lo,max(a) OVER w AS hi
         FROM packed_input WINDOW w AS (PARTITION BY k ORDER BY id ROWS 8 PRECEDING)',
        'SELECT id,k,rank() OVER w AS r,dense_rank() OVER w AS d
         FROM packed_input WINDOW w AS (PARTITION BY k ORDER BY id)',
        'SELECT id,k,sum(a) OVER (PARTITION BY k ORDER BY id DESC ROWS 8 PRECEDING) AS s
         FROM packed_input',
        'SELECT id,k,sum(a) OVER (PARTITION BY k ORDER BY id ROWS 8 PRECEDING) AS s
         FROM packed_input WHERE false',
        'SELECT n,id,k,s FROM generate_series(0,2)n CROSS JOIN LATERAL
         (SELECT id,k,sum(a) OVER (PARTITION BY k ORDER BY id ROWS 8 PRECEDING) AS s
          FROM packed_input OFFSET n LIMIT 20) q'
      ] LOOP
        SET LOCAL vexec.mode=off;
        EXECUTE 'CREATE TEMP TABLE packed_ref AS '||q;
        SET LOCAL vexec.mode=force;
        EXECUTE 'CREATE TEMP TABLE packed_got AS '||q;
        IF EXISTS ((TABLE packed_ref EXCEPT ALL TABLE packed_got) UNION ALL
                   (TABLE packed_got EXCEPT ALL TABLE packed_ref)) THEN
          RAISE EXCEPTION 'packed sort mismatch in % at % for %',fmt,mem,q;
        END IF;
        DROP TABLE packed_ref,packed_got;
      END LOOP;
      EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT id,sum(a) OVER
               (PARTITION BY k ORDER BY id ROWS 8 PRECEDING) FROM packed_input' INTO p;
      IF p::text NOT LIKE '%packed int4 pair%' THEN
        RAISE EXCEPTION 'packed key was not used: %',p; END IF;
      IF mem='64kB' AND p::text NOT LIKE '%external merge%' THEN
        RAISE EXCEPTION 'external packed sort not exercised: %',p; END IF;
      FOREACH direction IN ARRAY ARRAY['ASC','DESC'] LOOP
        q:='SELECT id,k,row_number() OVER (ORDER BY k '||direction||',id DESC) AS n FROM packed_input';
        SET LOCAL vexec.mode=off;
        EXECUTE 'CREATE TEMP TABLE packed_ref AS '||q;
        SET LOCAL vexec.mode=force;
        EXECUTE 'CREATE TEMP TABLE packed_got AS '||q;
        IF EXISTS ((TABLE packed_ref EXCEPT ALL TABLE packed_got) UNION ALL
                   (TABLE packed_got EXCEPT ALL TABLE packed_ref)) THEN
          RAISE EXCEPTION 'descending packed sort differs'; END IF;
        DROP TABLE packed_ref,packed_got;
        EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) '||q INTO p;
        IF p::text NOT LIKE '%packed int4 pair%' THEN
          RAISE EXCEPTION 'descending packed key was not used: %',p; END IF;
      END LOOP;
    END LOOP;
  END LOOP;
END $$;
-- Repeated executions retain the input predicate and original target types.
DO $$
DECLARE i int; r record; got text[]; expected text[];
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL plan_cache_mode=force_generic_plan;
  SET LOCAL vexec.mode=force;
  EXECUTE 'PREPARE packed_param(int) AS SELECT id,sum(a) OVER
    (PARTITION BY k ORDER BY id ROWS 8 PRECEDING) AS s
    FROM packed_input WHERE a>$1 ORDER BY id,k LIMIT 9';
  FOREACH i IN ARRAY ARRAY[0,15,28] LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE format('SELECT array_agg(q::text) FROM (SELECT id,sum(a) OVER
      (PARTITION BY k ORDER BY id ROWS 8 PRECEDING) AS s FROM packed_input
      WHERE a>%s ORDER BY id,k LIMIT 9) q',i) INTO expected;
    SET LOCAL vexec.mode=force;
    got:=ARRAY[]::text[];
    FOR r IN EXECUTE format('EXECUTE packed_param(%s)',i) LOOP
      got:=array_append(got,r::text);
    END LOOP;
    IF got IS DISTINCT FROM expected THEN RAISE EXCEPTION 'packed parameter mismatch'; END IF;
  END LOOP;
  EXECUTE 'DEALLOCATE packed_param';
END $$;
-- Nullable and unvalidated keys, and observable comparison calls, keep
-- the ordinary tuplesort keys.
CREATE TABLE packed_nullable AS TABLE packed_input;
ALTER TABLE packed_nullable ADD CONSTRAINT packed_pending NOT NULL k NOT VALID;
ANALYZE packed_nullable;
DO $$
DECLARE p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT id,sum(a) OVER
    (PARTITION BY k ORDER BY id ROWS 8 PRECEDING) FROM packed_nullable' INTO p;
  IF p::text LIKE '%packed int4 pair%' THEN RAISE EXCEPTION 'unproven NULL key packed'; END IF;
END $$;
BEGIN;
ALTER FUNCTION pg_catalog.btint4cmp(integer,integer) SET search_path=pg_catalog;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT id,sum(a) OVER
    (PARTITION BY k ORDER BY id ROWS 8 PRECEDING) FROM packed_input' INTO p;
  IF p::text LIKE '%packed int4 pair%' THEN RAISE EXCEPTION 'comparison settings bypassed'; END IF;
END $$;
ROLLBACK;
DROP TABLE packed_nullable,packed_input;
RESET vexec.mode;
