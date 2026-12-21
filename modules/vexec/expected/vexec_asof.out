-- SPDX-License-Identifier: Apache-2.0
-- Use the real indexed LATERAL query as the oracle, including multiplicity.
SET vexec.mode=off;
SET max_parallel_workers_per_gather=0;
SET enable_memoize=off;
SET work_mem='16MB';
CREATE TEMP TABLE trades (id int, sym int NOT NULL, ts bigint NOT NULL);
CREATE TEMP TABLE quotes (sym int NOT NULL, ts bigint NOT NULL, price int);
INSERT INTO trades SELECT i, i%39-19, (i*7919::bigint%10000)-500
  FROM generate_series(1,20003) i;
INSERT INTO trades VALUES (0,-17,'-9223372036854775808'), (0,17,'9223372036854775807'),
  (0,1,0), (0,1,0), (0,1,1), (0,1,2), (0,1,3);
INSERT INTO quotes SELECT i%35-17, i*2, CASE WHEN i%7<>0 THEN i END
  FROM generate_series(1,4000) i;
INSERT INTO quotes VALUES (-17,'-9223372036854775808',100), (17,'9223372036854775807',101),
  (1,0,102), (1,2,NULL);
CREATE UNIQUE INDEX quotes_idx ON quotes(sym,ts);
ANALYZE quotes;
ANALYZE trades;
CREATE FUNCTION pg_temp.check_asof(q text, expected text, ranges bool DEFAULT NULL,
                                   ordering text DEFAULT NULL, timed bool DEFAULT NULL,
                                   hashed bool DEFAULT NULL)
RETURNS void LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE ref AS '||q;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q INTO p;
  IF p#>>'{0,Plan,ASOF Search}' IS DISTINCT FROM expected THEN
    RAISE EXCEPTION 'unexpected ASOF plan for %: %',q,p;
  END IF;
  IF ordering IS NOT NULL AND
     (p#>>'{0,Plan,ASOF Quote Order}' IS DISTINCT FROM ordering
      OR p#>>'{0,Plan,Plans,1,Custom Plan Provider}' IS DISTINCT FROM 'VecScan') THEN
    RAISE EXCEPTION 'unexpected quote build for %: %',q,p;
  END IF;
  IF (timed IS NOT NULL AND
       (((p#>>'{0,Plan,ASOF Time Probes}')::bigint > 0) IS DISTINCT FROM timed
        OR ((p#>>'{0,Plan,ASOF Time Bytes}')::bigint > 0) IS DISTINCT FROM timed))
     OR (hashed IS NOT NULL AND (p#>>'{0,Plan,ASOF Hashed Symbols}')::bool IS DISTINCT FROM hashed) THEN
    RAISE EXCEPTION 'unexpected ASOF probe path for %: %',q,p;
  END IF;
  IF ranges IS NOT NULL AND
     (((p#>>'{0,Plan,ASOF Range Bytes}')::bigint > 0) IS DISTINCT FROM ranges
      OR ((p#>>'{0,Plan,ASOF Peak Build Bytes}')::bigint BETWEEN
          (p#>>'{0,Plan,ASOF Range Bytes}')::bigint + (p#>>'{0,Plan,Quote Array Bytes}')::bigint
          + (p#>>'{0,Plan,ASOF Time Bytes}')::bigint
          AND pg_size_bytes(current_setting('work_mem'))) IS NOT TRUE) THEN
    RAISE EXCEPTION 'unexpected ASOF memory for %: %',q,p;
  END IF;
  EXECUTE 'CREATE TEMP TABLE got AS '||q;
  SET LOCAL vexec.mode=off;
  IF EXISTS ((TABLE ref EXCEPT ALL TABLE got) UNION ALL (TABLE got EXCEPT ALL TABLE ref)) THEN
    RAISE EXCEPTION 'ASOF result mismatch for %',q;
  END IF;
  DROP TABLE ref,got;
END $$;
DO $$
DECLARE
  q text := 'SELECT t.*, q.price FROM trades t LEFT JOIN LATERAL
    (SELECT price FROM quotes q WHERE q.sym=t.sym AND q.ts<=t.ts ORDER BY q.ts DESC LIMIT 1) q ON true';
  fmt text;
  other text;
  p jsonb;
BEGIN
  PERFORM pg_temp.check_asof(q,NULL);
  SET LOCAL vexec.enable_asof_join=on;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    PERFORM pg_temp.check_asof(q,'batched upper bound',true,'symbol buckets',true,false);
    PERFORM pg_temp.check_asof(replace(q,'t.*, q.price','q.price, t.id, q.price AS again'),
                               'batched upper bound');
  END LOOP;
  FOREACH other IN ARRAY ARRAY[
    replace(q,'<=','<'), replace(q,'DESC','ASC'), replace(q,'LIMIT 1','LIMIT 2'),
    replace(q,'ORDER BY','AND price>100 ORDER BY'), replace(q,'ON true','ON q.price>0'),
    replace(q,'SELECT price','SELECT price+1 AS price'), replace(q,'LEFT JOIN','JOIN'),
    replace(q,'SELECT price','SELECT price::text AS price'), q||' LIMIT 10', q||' WHERE t.id%3=1'
  ] LOOP
    PERFORM pg_temp.check_asof(other,NULL);
  END LOOP;
  -- Plan once with ample memory, then reduce the budget before execution.
  SET LOCAL vexec.mode=auto;
  EXECUTE 'PREPARE cached_asof AS '||q;
  EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE cached_asof' INTO p;
  IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAsOfJoin' THEN
    RAISE EXCEPTION 'cached ASOF plan missing';
  END IF;
  SET LOCAL work_mem='64kB';
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) EXECUTE cached_asof' INTO p;
  IF p#>>'{0,Plan,ASOF Search}' IS DISTINCT FROM 'indexed lateral fallback'
     OR (p#>>'{0,Plan,Actual Rows}')::numeric <> 20010 THEN
    RAISE EXCEPTION 'cached ASOF plan ignored work_mem';
  END IF;
  DEALLOCATE cached_asof;
  SET LOCAL work_mem='16MB';
  ALTER TABLE quotes ENABLE ROW LEVEL SECURITY;
  PERFORM pg_temp.check_asof(q,NULL);
  ALTER TABLE quotes DISABLE ROW LEVEL SECURITY;
  ALTER TABLE trades ALTER COLUMN ts DROP NOT NULL;
  INSERT INTO trades VALUES (NULL,1,NULL);
  PERFORM pg_temp.check_asof(q,NULL);
  DELETE FROM trades WHERE ts IS NULL;
  ALTER TABLE trades ALTER COLUMN ts SET NOT NULL;
  -- The statistics still say 4,004 rows. The memory check must happen
  -- before consuming any trades, even if a partial build already exists.
  SET LOCAL work_mem='128kB';
  INSERT INTO quotes SELECT 1, i+10000, i FROM generate_series(1,3000) i;
  PERFORM pg_temp.check_asof(q,'indexed lateral fallback');
  ANALYZE quotes;
  PERFORM pg_temp.check_asof(q,NULL);
  SET LOCAL work_mem='16MB';
  DROP INDEX quotes_idx;
  CREATE INDEX quotes_idx ON quotes(sym,ts);
  INSERT INTO quotes VALUES (1,2,NULL);
  PERFORM pg_temp.check_asof(q,NULL);
  DELETE FROM quotes;
  DROP INDEX quotes_idx;
  CREATE UNIQUE INDEX quotes_idx ON quotes(sym,ts);
  SET LOCAL enable_sort=off;
  PERFORM pg_temp.check_asof(q,'batched upper bound',false);
END $$;
-- Gaps, extreme key differences, backwards jumps, and a non-physical build
-- projection. The same query must work with and without room for ranges.
DO $$
DECLARE
  q text := 'SELECT t.sym, t.ts, t.id, q.price FROM probes t LEFT JOIN LATERAL
    (SELECT price FROM prices q WHERE q.sym=t.sym AND q.ts<=t.ts ORDER BY q.ts DESC LIMIT 1) q ON true';
  p jsonb;
BEGIN
  SET LOCAL vexec.enable_asof_join=on;
  SET LOCAL vexec.batch_rows=1024;
  CREATE TEMP TABLE prices(price float8, extra text, ts bigint NOT NULL, sym int NOT NULL);
  CREATE TEMP TABLE probes(sym int NOT NULL, ts bigint NOT NULL, id int2, d date);
  INSERT INTO prices SELECT CASE WHEN i%7<>0 THEN i*0.5 END, 'a', i, -2147483648+(i%5)*2
    FROM generate_series(1,4096) i;
  INSERT INTO probes SELECT -2147483648+i%10, (i*7919)%5000,
      CASE WHEN i%11<>0 THEN -i END, date '1999-10-01'+i
    FROM generate_series(1,20003) i;
  INSERT INTO probes VALUES (2147483647,1,NULL,NULL), (-2147483648,5,NULL,date '1970-01-01'),
    (-2147483648,4096,0,date 'infinity'), (-2147483648,0,0,date '-infinity'), (-2147483648,10,1,NULL);
  CREATE UNIQUE INDEX prices_idx ON prices(sym,ts);
  ANALYZE prices;
  ANALYZE probes;
  PERFORM pg_temp.check_asof(q,'batched upper bound',true,'symbol buckets');
  SET LOCAL vexec.batch_format=arrow;
  PERFORM pg_temp.check_asof(replace(q,'t.id','t.d'),'batched upper bound',true);
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q INTO p;
  PERFORM set_config('work_mem', ((p#>>'{0,Plan,Quote Array Bytes}')::int/1024)||'kB',true);
  PERFORM pg_temp.check_asof(q,'batched upper bound',false,'in-place sort');
  -- A directory can fit even when the temporary scatter array cannot.
  PERFORM set_config('work_mem', ((p#>>'{0,Plan,Quote Array Bytes}')::int/1024+1)||'kB',true);
  PERFORM pg_temp.check_asof(q,'batched upper bound',true,'in-place sort',false,false);
  -- Force repeated long jumps on one symbol, then widen the key span.
  -- The interleaved search and the cursor share each batch's output array.
  UPDATE probes SET sym=-2147483648;
  ANALYZE probes;
  PERFORM pg_temp.check_asof(q,'batched upper bound',true);
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q INTO p;
  IF ((p#>>'{0,Plan,ASOF Range Probes}')::int BETWEEN 1 AND
       (p#>>'{0,Plan,Actual Rows}')::numeric-1) IS NOT TRUE THEN
    RAISE EXCEPTION 'expected both ASOF search paths: %',p;
  END IF;
  -- The same probes can now afford the per-symbol time offsets.
  SET LOCAL work_mem='16MB';
  PERFORM pg_temp.check_asof(q,'batched upper bound',true,'symbol buckets',true,false);
  UPDATE probes SET sym=2147483647 WHERE ts=1;
  INSERT INTO prices VALUES (99,'b',1,2147483647);
  ANALYZE prices;
  PERFORM pg_temp.check_asof(q,'batched upper bound',true,'radix buckets',true,true);
  -- Test a nullable bit-packed payload through the slot reader. Grow past
  -- the original estimate and disorder the timestamps within one symbol.
  TRUNCATE prices;
  ALTER TABLE prices ALTER price TYPE boolean USING price>0;
  INSERT INTO prices SELECT CASE WHEN i%7<>0 THEN i%2=0 END, 'a', i, -2147483648
    FROM generate_series(1,1024) i;
  ANALYZE prices;
  SET LOCAL vexec.heap_page_reader=off;
  PERFORM pg_temp.check_asof(q,'batched upper bound',true,'already ordered');
  INSERT INTO prices SELECT CASE WHEN i%7<>0 THEN i%2=0 END, 'b', i, -2147483648
    FROM generate_series(5000,1025,-1) i;
  PERFORM pg_temp.check_asof(q,'batched upper bound',true,'in-place sort');
END $$;
BEGIN;
-- A sparse directory with a zero key, absent symbols and runs of length
-- one through four. Exercise empty buckets, multiple quotes in one bucket,
-- exact ties, both trimmed endpoints and an interior delta above INT64_MAX.
DO $$
DECLARE
  q text := 'SELECT t.*, q.price FROM trades t LEFT JOIN LATERAL
    (SELECT price FROM quotes q WHERE q.sym=t.sym AND q.ts<=t.ts ORDER BY q.ts DESC LIMIT 1) q ON true';
BEGIN
  SET LOCAL vexec.enable_asof_join=on;
  TRUNCATE quotes;
  INSERT INTO quotes SELECT 0, i*i, nullif(i%7,0) FROM generate_series(1,1024) i;
  INSERT INTO quotes VALUES
    (0,'-9223372036854775808',1), (0,'-9223372036854775807',2),
    (0,'9223372036854775806',3), (0,'9223372036854775807',4);
  INSERT INTO quotes SELECT 100000*j, i, i+j
    FROM generate_series(1,4) j CROSS JOIN LATERAL generate_series(1,j) i;
  INSERT INTO trades SELECT 0, j*100000, i
    FROM generate_series(0,5) j CROSS JOIN generate_series(-1,6) i;
  INSERT INTO trades SELECT 0, 0, t FROM unnest(ARRAY['-9223372036854775808'::bigint,
    '-9223372036854775807', '9223372036854775805','9223372036854775806','9223372036854775807']) t;
  UPDATE trades SET sym=0, ts=(id*7919::bigint)%1048576 WHERE id>0;
  ANALYZE quotes;
  ANALYZE trades;
  PERFORM pg_temp.check_asof(q,'batched upper bound',true,'radix buckets',true,true);
  -- These 33 int4 keys share the low 8 bits of murmurhash32. Exceeding
  -- the 32-slot limit must abandon the entire directory, including hits.
  TRUNCATE quotes;
  INSERT INTO quotes SELECT k, i, i FROM unnest(ARRAY[
    286,299,375,436,504,750,829,1211,1317,1364,1402,1664,1887,2325,2437,3387,
    3467,3594,3621,3774,4025,4306,4625,5186,5366,5609,5655,6294,6417,6543,7392,7479,8403
  ]) k CROSS JOIN generate_series(1,32) i;
  INSERT INTO trades VALUES (0,286,12),(0,8403,32),(0,7479,22);
  ANALYZE quotes;
  ANALYZE trades;
  PERFORM pg_temp.check_asof(q,'batched upper bound',false,NULL,false,false);
END $$;
ROLLBACK;
-- Timestamps retain PostgreSQL ordering across the Arrow epoch and infinities.
DO $$
DECLARE
  typ text;
  q text := 'SELECT t.*, q.price FROM trades t LEFT JOIN LATERAL
    (SELECT price FROM quotes q WHERE q.ts<=t.ts AND q.sym=t.sym ORDER BY q.ts DESC LIMIT 1) q ON true';
BEGIN
  SET LOCAL vexec.enable_asof_join=on;
  SET LOCAL vexec.batch_format=arrow;
  UPDATE trades SET ts=0 WHERE id=0;
  ALTER TABLE trades ALTER COLUMN ts TYPE timestamp USING timestamp '1960-01-01'+ts*interval '1 second';
  ALTER TABLE quotes ALTER COLUMN ts TYPE timestamp USING timestamp '1960-01-01'+ts*interval '1 second';
  INSERT INTO quotes SELECT i%35-17, timestamp '1960-01-01'+i*interval '2 seconds',i
    FROM generate_series(1,4000) i;
  INSERT INTO quotes VALUES (1,'infinity',100), (1,'-infinity',101);
  INSERT INTO trades VALUES (0,1,'infinity'), (0,1,'-infinity');
  FOREACH typ IN ARRAY ARRAY['timestamp','timestamptz'] LOOP
    EXECUTE 'ALTER TABLE trades ALTER COLUMN ts TYPE '||typ;
    EXECUTE 'ALTER TABLE quotes ALTER COLUMN ts TYPE '||typ;
    ANALYZE trades;
    ANALYZE quotes;
    PERFORM pg_temp.check_asof(q,'batched upper bound',true);
  END LOOP;
END $$;
RESET ALL;
