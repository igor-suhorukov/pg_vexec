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
