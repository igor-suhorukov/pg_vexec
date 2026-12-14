-- SPDX-License-Identifier: Apache-2.0
-- Run with psql on a disposable server preloading vexec.
\set ON_ERROR_STOP 1
BEGIN;
SET LOCAL jit=off;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE limits AS
SELECT i, (i%11)::smallint k,
       CASE i%3 WHEN 0 THEN NULL WHEN 1 THEN 9223372036854775807::bigint
            ELSE '-9223372036854775808'::bigint END z,
       CASE i%5 WHEN 0 THEN 'NaN'::float8 WHEN 1 THEN '-Infinity'::float8
            WHEN 2 THEN 'Infinity'::float8 WHEN 3 THEN NULL ELSE i::float8 END f,
       NULL::integer missing, i%41 x, 4-i%3 y
FROM generate_series(1,40003) i;
ANALYZE limits;
CREATE FUNCTION pg_temp.check_input(label text, stmt text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE p jsonb; n bigint;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE expected AS '||stmt;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||stmt INTO p;
  EXECUTE 'CREATE TEMP TABLE actual AS '||stmt;
  SET LOCAL vexec.mode=off;
  IF EXISTS ((TABLE expected EXCEPT ALL TABLE actual)
             UNION ALL (TABLE actual EXCEPT ALL TABLE expected)) THEN
    RAISE EXCEPTION 'mismatching results in %',label;
  END IF;
  SELECT count(*) INTO n FROM actual;
  DROP TABLE expected,actual;
  RETURN concat_ws(' ',label,n,
    CASE WHEN jsonb_path_exists(p,'$.** ? (@."Custom Plan Provider" == "VecScan")')
         THEN 'batch' ELSE 'ordinary' END);
END $$;
SELECT pg_temp.check_input('limits',
 'SELECT count(missing),avg(z),min(f),max(k),sum(x) FROM limits');
SELECT pg_temp.check_input('allnull',
 'SELECT count(k),avg(missing),min(z),max(f),sum(y) FILTER (WHERE missing>0) FROM limits');
SELECT pg_temp.check_input('bigint_key',
 'SELECT z,count(missing),min(f),max(x),sum(i) FROM limits GROUP BY z');
SELECT pg_temp.check_input('smallint_key',
 'SELECT k,count(f) FILTER (WHERE missing IS NULL),sum(z),max(x),avg(y) FROM limits GROUP BY k');
SELECT pg_temp.check_input('null_product',
 'SELECT sum(i*missing) empty_sum,sum(x-y) delta FROM limits');
SELECT pg_temp.check_input('empty_inputs',
 'SELECT count(*) FILTER (WHERE i<0),avg(x) FILTER (WHERE y>555),min(z),sum(missing) FROM limits');
ROLLBACK;
