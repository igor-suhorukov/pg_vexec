-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
SET max_parallel_workers_per_gather=0;
SET work_mem='64MB';
CREATE TEMP TABLE dim AS SELECT i AS k, i AS needle FROM generate_series(1,20000)i;
CREATE TEMP TABLE links AS SELECT CASE WHEN i<=120000 THEN 1 ELSE i%19999+2 END AS k, i AS ref FROM generate_series(1,200000)i;
CREATE INDEX ON links(k);
CREATE TEMP TABLE facts AS SELECT i AS id,i AS v FROM generate_series(1,200000)i;
CREATE UNIQUE INDEX ON facts(id);
ANALYZE dim, links, facts;
SET vexec.mode=auto;
SET vexec.join_feedback=on;
SELECT min(v) FROM dim d, links b, facts f WHERE d.k=b.k AND b.ref=f.id AND d.needle=1;
DO $$
DECLARE
  q text := 'SELECT min(v) FROM dim d, links b, facts f WHERE d.k=b.k AND b.ref=f.id AND d.needle=';
  cold json;
  learned json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q||'1' INTO learned;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q||'2' INTO cold;
  IF learned::text !~ 'Hash ?Join' OR cold::text ~ 'Hash ?Join' THEN
    RAISE EXCEPTION 'expected feedback only for first literal % %', learned, cold;
  END IF;
END $$;
