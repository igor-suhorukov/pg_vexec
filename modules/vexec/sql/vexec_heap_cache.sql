-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE hcache AS SELECT i, NULLIF(i % 13,0) AS v FROM generate_series(1,20000) i;
ANALYZE hcache;
SET max_parallel_workers_per_gather=0;
SET vexec.mode=force;
SET vexec.heap_cache_kb='1MB';
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SELECT sum(v),max(i) FROM hcache;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) SELECT sum(v),max(i) FROM hcache' INTO p;
  IF p::text !~ 'Heap Projection Cache' THEN RAISE EXCEPTION 'missing hit %',p; END IF;
END $$;
SET LOCAL vexec.batch_format=arrow;
SELECT sum(v),max(i) FROM hcache;
SELECT max(v) FROM hcache;
COMMIT;
INSERT INTO hcache VALUES (21000,77);
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL vexec.heap_cache_kb=1;
SELECT sum(v),max(i) FROM hcache;
SELECT sum(v),max(i) FROM hcache;
COMMIT;
DROP TABLE hcache;
