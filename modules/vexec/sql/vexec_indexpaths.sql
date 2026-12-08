-- An ordinary selective IndexScan can have pruned the bitmap heap path
-- before vexec's hook. Force still needs an indexed vector alternative.
CREATE TEMP TABLE ip_input(id int,payload text);
INSERT INTO ip_input SELECT i,'v'||i FROM generate_series(1,20000) i;
INSERT INTO ip_input VALUES (NULL,'null'),(NULL,'null');
CREATE INDEX ip_lookup ON ip_input(id);
ANALYZE ip_input;
DO $$
DECLARE p jsonb; q text := 'SELECT id,payload FROM ip_input WHERE id=137'; got text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=off;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%Index Scan%' THEN RAISE EXCEPTION 'expected selective row index: %',p; END IF;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%VecBitmapHeapScan%' OR p::text NOT LIKE '%Bitmap Index Scan%' THEN
    RAISE EXCEPTION 'lost selective index: %',p;
  END IF;
  EXECUTE 'SELECT payload FROM ip_input WHERE id=137' INTO got;
  IF got<>'v137' THEN RAISE EXCEPTION 'wrong index result'; END IF;
  SET LOCAL vexec.enable_bitmapscan=off;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%VecBitmapHeapScan%' THEN RAISE EXCEPTION 'ignored vector bitmap switch'; END IF;
  SET LOCAL vexec.enable_bitmapscan=on;
  SET LOCAL enable_bitmapscan=off;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%VecBitmapHeapScan%' THEN RAISE EXCEPTION 'ignored core bitmap switch'; END IF;
END $$;

-- Rechecks/remaining filters and duplicate NULL keys keep row semantics.
SET vexec.mode=force;
SELECT id,payload FROM ip_input WHERE id BETWEEN 135 AND 140 AND id%2=0 ORDER BY id;
SELECT payload,count(*) FROM ip_input WHERE id IS NULL GROUP BY payload;
-- A generic plan gets fresh runtime index keys on each execution.
SET plan_cache_mode=force_generic_plan;
PREPARE ip_key(int) AS SELECT payload FROM ip_input WHERE id=$1;
EXECUTE ip_key(137);
EXECUTE ip_key(139);
EXECUTE ip_key(NULL);
DEALLOCATE ip_key;
RESET plan_cache_mode;
-- Parameterized nested-loop probes retain core's own parameterized paths.
SET enable_hashjoin=off;
SET enable_mergejoin=off;
SELECT a.i,b.payload FROM (VALUES (137),(139),(137)) a(i)
CROSS JOIN LATERAL (SELECT payload FROM ip_input WHERE id=a.i OFFSET 0) b
ORDER BY a.i,b.payload;
RESET enable_hashjoin;
RESET enable_mergejoin;
-- Catalog-only metadata keeps cost-based index/join selection even in force.
-- The public view must be classified by its expanded inputs, not its name.
CREATE VIEW ip_catalog_view AS SELECT attname,attrelid,attnum FROM pg_catalog.pg_attribute;
DO $$
DECLARE p jsonb; q text;
BEGIN
  SET LOCAL vexec.mode=force;
  FOREACH q IN ARRAY ARRAY[
    'SELECT attname FROM pg_catalog.pg_attribute WHERE attrelid=''ip_input''::regclass AND attnum>0',
    'SELECT attname FROM ip_catalog_view WHERE attrelid=''ip_input''::regclass AND attnum>0']
  LOOP
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF p::text NOT LIKE '%Index Scan%' OR p::text LIKE '%VecBitmapHeapScan%' THEN
      RAISE EXCEPTION 'lost catalog index probe: %',p;
    END IF;
  END LOOP;
END $$;
DROP VIEW ip_catalog_view;
DROP TABLE ip_input;
RESET vexec.mode;
