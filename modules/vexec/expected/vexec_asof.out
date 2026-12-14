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
CREATE FUNCTION pg_temp.check_asof(q text, expected text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE ref AS '||q;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q INTO p;
  IF p#>>'{0,Plan,ASOF Search}' IS DISTINCT FROM expected THEN
    RAISE EXCEPTION 'unexpected ASOF plan for %: %',q,p;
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
    PERFORM pg_temp.check_asof(q,'batched upper bound');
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
  PERFORM pg_temp.check_asof(q,'batched upper bound');
END $$;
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
    PERFORM pg_temp.check_asof(q,'batched upper bound');
  END LOOP;
END $$;
RESET ALL;
