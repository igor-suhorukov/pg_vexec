-- SPDX-License-Identifier: Apache-2.0
-- The planner sees a 10-row join, but one key returns 120000 rows.
SET vexec.mode=off;
SET max_parallel_workers_per_gather=0;
SET work_mem='64MB';
CREATE TEMP TABLE dim AS SELECT i AS k, i AS needle FROM generate_series(1,20000)i;
CREATE TEMP TABLE links AS SELECT CASE WHEN i<=120000 THEN 1 ELSE i%19999+2 END AS k,
  CASE WHEN i%311=0 THEN NULL ELSE i END AS ref FROM generate_series(1,200000)i;
CREATE INDEX ON links(k);
CREATE TEMP TABLE facts AS SELECT i AS id,i AS v, i::text AS label FROM generate_series(1,200000)i;
CREATE UNIQUE INDEX ON facts(id);
ANALYZE dim, links, facts;
SET vexec.mode=auto;
SET vexec.enable_adaptive_join=on;
DO $$
DECLARE
  q text := 'SELECT count(*), sum(b.ref), sum(f.v), max(f.label) FROM dim d, links b, facts f
             WHERE d.k=b.k AND b.ref=f.id AND f.v>5 AND d.needle=';
  plan json;
  ref record;
  got record;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE q||'1' INTO ref;
  SET LOCAL vexec.mode=auto;
  -- The parameterized probe must name its outer column even without ANALYZE.
  EXECUTE 'EXPLAIN (VERBOSE, COSTS OFF, FORMAT JSON) '||q||'1' INTO plan;
  IF NOT jsonb_path_exists(plan::jsonb,
       '$.** ? (@."Custom Plan Provider" == "VecAdaptiveJoin" && @."Index Cond" == "(f.id = b.ref)")') THEN
    RAISE EXCEPTION 'missing adaptive index condition %', plan;
  END IF;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q||'1' INTO plan;
  EXECUTE q||'1' INTO got;
  IF got IS DISTINCT FROM ref OR plan::text !~ 'VecAdaptiveJoin' OR plan::text !~ '"Strategy": "Hash"' THEN
    RAISE EXCEPTION 'wrong result after switching % % %', got, ref, plan;
  END IF;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q||'2' INTO plan;
  IF plan::text !~ '"Strategy": "Index"' THEN
    RAISE EXCEPTION 'built a hash for a small join %', plan;
  END IF;
  SET LOCAL vexec.adaptive_join_memory='128kB';
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q||'1' INTO plan;
  EXECUTE q||'1' INTO got;
  IF got IS DISTINCT FROM ref OR plan::text !~ '"Build Abandoned": true' THEN
    RAISE EXCEPTION 'lost the index fallback % % %', got, ref, plan;
  END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q||'1 AND f.v>random()' INTO plan;
  IF plan::text ~ 'VecAdaptiveJoin' THEN
    RAISE EXCEPTION 'volatile filter %', plan;
  END IF;
END $$;
-- Repeated keys, including misses and a partial last batch.
SET vexec.enable_batch_lookup=on;
UPDATE links SET ref=((ref-1)/512)*512+1+ref%16;
ANALYZE links;
DO $$
DECLARE
  q text := 'SELECT count(*), sum(f.v), sum(b.ref) FROM dim d, links b, facts f
             WHERE d.k=b.k AND b.ref=f.id AND d.needle=1 AND f.v>700';
  plan json;
  ref record;
  got record;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO ref;
  SET LOCAL vexec.mode=auto;
  EXECUTE q INTO got;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) '||q INTO plan;
  IF got IS DISTINCT FROM ref OR plan::text !~ '"Batch Reuses": [1-9][0-9]{4,5}' THEN
    RAISE EXCEPTION 'index batch % % %', got, ref, plan;
  END IF;
END $$;
-- Same generic plan, different outer cardinalities and inner predicates.
SET vexec.enable_batch_lookup=off;
SET plan_cache_mode=force_generic_plan;
PREPARE adaptive_test(int,int) AS SELECT sum(f.v) FROM dim d, links b, facts f
  WHERE d.k=b.k AND b.ref=f.id AND d.needle=$1 AND f.v >= $2;
DO $$
DECLARE
  args text;
  got bigint;
  ref bigint;
  plan json;
BEGIN
  FOREACH args IN ARRAY ARRAY['2,1','1,1','1,100000','1,NULL','2,1'] LOOP
    EXECUTE 'EXECUTE adaptive_test('||args||')' INTO got;
    EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) EXECUTE adaptive_test('||args||')' INTO plan;
    SET LOCAL vexec.mode=off;
    EXECUTE 'SELECT sum(f.v) FROM dim d, links b, facts f WHERE d.k=b.k AND b.ref=f.id AND d.needle='||
            split_part(args,',',1)||' AND f.v>='||split_part(args,',',2) INTO ref;
    SET LOCAL vexec.mode=auto;
    IF got IS DISTINCT FROM ref OR plan::text !~ 'VecAdaptiveJoin' OR
       (plan::text ~ '"Strategy": "Hash"') <> (left(args,1)='1') THEN
      RAISE EXCEPTION 'generic plan % % % %',args,ref,got,plan;
    END IF;
  END LOOP;
END $$;
DEALLOCATE adaptive_test;
RESET plan_cache_mode;
-- A forced many-to-many join and two independently selective leaves.
CREATE TEMP TABLE l AS SELECT i%4 AS k, i AS x FROM generate_series(1,5000)i;
CREATE TEMP TABLE r AS SELECT i%4 AS k, i AS y FROM generate_series(1,5000)i;
CREATE TEMP TABLE a AS SELECT i AS id, i%17 AS hot FROM generate_series(1,5000)i;
CREATE TEMP TABLE b AS SELECT i AS id, i%13 AS hot FROM generate_series(1,5000)i;
INSERT INTO a VALUES (17,0),(NULL,0);
INSERT INTO l VALUES (NULL,17),(1,NULL);
ANALYZE l,r,a,b;
DO $$
DECLARE
  q text := 'SELECT sum(l.x::bigint+r.y) FROM l JOIN r ON l.k=r.k JOIN a ON a.id=l.x
             JOIN b ON b.id=r.y WHERE a.hot=0 AND b.hot=0';
  got bigint;
  ref bigint;
  plan json;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO ref;
  SET LOCAL vexec.mode=auto;
  SET LOCAL vexec.enable_robust_transfer=on;
  SET LOCAL join_collapse_limit=1;
  EXECUTE q INTO got;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO plan;
  IF got IS DISTINCT FROM ref OR plan::text !~ 'SubPlan' THEN
    RAISE EXCEPTION 'bidirectional transfer % % %', got, ref, plan;
  END IF;
  SET LOCAL join_collapse_limit=8;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO plan;
  IF plan::text ~ 'SubPlan' THEN
    RAISE EXCEPTION 'unnecessary transfers %',plan;
  END IF;
END $$;
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
BEGIN ISOLATION LEVEL REPEATABLE READ;
DO $$
DECLARE
  got bigint;
BEGIN
  SELECT n INTO got FROM vexec.query_split(
    'SELECT x FROM (VALUES (1),(1),(NULL),(2)) s(x)',
    'SELECT sum(f.v) FROM pg_temp.vexec_stage s JOIN facts f ON f.id=s.x') AS t(n bigint);
  IF got IS DISTINCT FROM 4 OR to_regclass('pg_temp.vexec_stage') IS NOT NULL THEN
    RAISE EXCEPTION 'staging result %',got;
  END IF;
  CREATE TEMP TABLE vexec_stage (i int);
  BEGIN
    PERFORM * FROM vexec.query_split('SELECT 1 AS x','SELECT x FROM pg_temp.vexec_stage') AS t(x int);
    RAISE EXCEPTION 'replaced an existing relation';
  EXCEPTION WHEN duplicate_table THEN
    NULL;
  END;
END $$;
ROLLBACK;
-- Signed limits, nullable input, full words, short batches and tails.
DO $$
DECLARE
  q text;
  fmt text;
  ref record;
  got record;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT count(*) FILTER (WHERE ref = 1), count(*) FILTER (WHERE ref <> 2),
              count(*) FILTER (WHERE ref < 2000), count(*) FILTER (WHERE ref <= 120000),
              count(*) FILTER (WHERE ref > -1), count(*) FILTER (WHERE ref >= 2147483647)
         FROM links',
      'SELECT count(*) FILTER (WHERE i = -2147483647),count(*) FILTER (WHERE i > -2147482400),
              count(*) FILTER (WHERE i <= -2147483648::bigint)
         FROM generate_series(-2147483647-1,-2147482273) i',
      'SELECT count(*) FILTER (WHERE i < 55),count(*) FILTER (WHERE i >= 64)
         FROM generate_series(-64,66) i'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE q INTO ref;
      SET LOCAL vexec.mode=auto;
      SET LOCAL vexec.enable_wide_comparison=on;
      EXECUTE q INTO got;
      IF got IS DISTINCT FROM ref THEN
        RAISE EXCEPTION 'comparison % % % %',fmt,q,got,ref;
      END IF;
    END LOOP;
  END LOOP;
END $$;
DO $$
DECLARE
  p jsonb;
  rec record;
BEGIN
  SET LOCAL vexec.enable_adaptive_join=off;
  EXECUTE 'EXPLAIN (FORMAT JSON, ANALYZE, TIMING OFF)
           SELECT sum(f.v) FROM dim d, links b, facts f
           WHERE d.k=b.k AND b.ref=f.id AND d.needle=1' INTO p;
  SELECT * INTO STRICT rec FROM vexec.join_advice(p);
  IF rec.index_name <> 'facts_id_idx' OR rec.observed_rows <> 120000 OR
     rec.advice NOT LIKE '%enable_adaptive_join%' THEN
    RAISE EXCEPTION 'missed probes %',rec;
  END IF;
  SET LOCAL vexec.enable_adaptive_join=on;
  SET LOCAL vexec.adaptive_join_memory='128kB';
  EXECUTE 'EXPLAIN (FORMAT JSON, ANALYZE, TIMING OFF)
           SELECT sum(f.v) FROM dim d, links b, facts f
           WHERE d.k=b.k AND b.ref=f.id AND d.needle=1 AND f.v>0' INTO p;
  SELECT * INTO STRICT rec FROM vexec.join_advice(p->0);
  IF rec.advice NOT LIKE '%work_mem%' OR
     EXISTS (SELECT FROM vexec.join_advice('{"Plan":{"Node Type":"Seq Scan"}}')) THEN
    RAISE EXCEPTION 'unexpected advice %',rec;
  END IF;
END $$;
