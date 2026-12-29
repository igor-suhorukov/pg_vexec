-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode = off;
CREATE TEMP TABLE dim AS SELECT k, 'tag'||k AS label FROM generate_series(1,2000) k;
CREATE TEMP TABLE bridge AS SELECT k%100 AS id, k%2000 AS tag FROM generate_series(1,10000) k;
CREATE TEMP TABLE facts AS SELECT k%100 AS id, k AS val FROM generate_series(1,5000) k;
CREATE TEMP TABLE names AS SELECT k AS id, k::text AS name FROM generate_series(0,99) k;
INSERT INTO bridge VALUES (NULL,1),(3,NULL),(2,1);
INSERT INTO facts VALUES (NULL,-1),(1,NULL);
ANALYZE dim, bridge, facts, names;
DO $$
DECLARE
  q text;
  r record;
  p json;
  before_ text;
  after_ text;
  agg text;
BEGIN
  FOREACH agg IN ARRAY ARRAY['min(f.val),max(n.name),count(distinct f.id)',
                              'count(*),sum(f.val)', 'min(b.tag)', 'min(d.k)']
  LOOP
    q := 'SELECT '||agg||' FROM facts f JOIN bridge b ON b.id=f.id
          JOIN dim d ON b.tag=d.k JOIN names n ON n.id=b.id
          WHERE n.id=f.id AND d.label IN (''tag1'',''tag2'')';
    SET LOCAL vexec.mode = off;
    EXECUTE q INTO r;
    before_ := row_to_json(r)::text;
    SET LOCAL vexec.mode = auto;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF agg LIKE 'min(f.%' AND p::text !~ 'Unique|HashAggregate|Hashed' THEN
      RAISE EXCEPTION 'no key reduction %',p;
    END IF;
    EXECUTE q INTO r;
    after_ := row_to_json(r)::text;
    IF before_ IS DISTINCT FROM after_ THEN RAISE EXCEPTION '%: % vs %',agg,before_,after_; END IF;
  END LOOP;
END $$;

-- A unique indexed leaf already tests membership without a second path.
SET max_parallel_workers_per_gather = 0;
CREATE TEMP TABLE links AS SELECT CASE WHEN i<=8000 THEN 1 ELSE i%1999+2 END AS k,
                                  i AS ref FROM generate_series(1,20000)i;
CREATE INDEX ON links(k);
CREATE TEMP TABLE leaf AS SELECT i AS id FROM generate_series(1,20000)i;
CREATE UNIQUE INDEX ON leaf(id);
ANALYZE links, leaf;
SET vexec.mode = auto;
DO $$
DECLARE
  q text := 'SELECT min(f.id) FROM dim d, links b, leaf f
             WHERE d.k=b.k AND b.ref=f.id AND d.label=''tag1''';
  p json;
  got int;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF regexp_count(p::text, '"Relation Name": "links"') <> 1 THEN
    RAISE EXCEPTION 'redundant membership check %',p;
  END IF;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM 1 THEN RAISE EXCEPTION 'wrong minimum'; END IF;
END $$;

-- Repeated MIN/MAX lookups through two high-fanout keys. The first ordinary
-- SELECT must supply the counter even without EXPLAIN instrumentation.
SET vexec.mode=off;
SET work_mem='64MB';
CREATE TEMP TABLE labels AS SELECT i AS id, 'L'||i AS label FROM generate_series(1,10000)i;
CREATE TEMP TABLE tagged AS SELECT i AS k, CASE WHEN i<=4000 THEN 1 ELSE i END AS tag FROM generate_series(1,20000)i;
CREATE INDEX ON tagged(tag);
CREATE TEMP TABLE edges AS SELECT (i-1)%20000+1 AS k, i%10000 AS ref FROM generate_series(1,400000)i;
CREATE INDEX ON edges(k);
CREATE TEMP TABLE users AS SELECT i AS id, i::text AS name FROM generate_series(0,150000)i;
CREATE UNIQUE INDEX ON users(id);
INSERT INTO edges VALUES (NULL,0),(1,NULL);
INSERT INTO users VALUES (NULL,'zero');
UPDATE users SET name=NULL WHERE id=42;
ANALYZE labels,tagged,edges,users;
SET vexec.mode=auto;
DO $$
DECLARE
  q text := 'SELECT min(u.name),max(u.name) FROM labels d,tagged t,edges e,users u
             WHERE d.id=t.tag AND t.k=e.k AND e.ref=u.id AND d.label=''L1''';
  plan json;
  ref record;
  got record;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO ref;
  SET LOCAL vexec.mode=auto;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'cold answer'; END IF;
  -- A relcache invalidation unrelated to this join must keep its sample.
  ANALYZE names;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO plan;
  IF (plan->0->'Vexec'->>'Bridge') IS DISTINCT FROM 'reduce keys after 80000 leaf index searches' THEN
    RAISE EXCEPTION 'missing bridge feedback %',plan->0->'Vexec'->>'Bridge';
  END IF;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'reduced answer'; END IF;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||replace(q,'L1','L5000') INTO plan;
  IF plan::text LIKE '%reduce keys after%' THEN RAISE EXCEPTION 'crossed literals'; END IF;
  SET LOCAL work_mem='1MB';
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO plan;
  IF plan::text LIKE '%reduce keys after%' THEN RAISE EXCEPTION 'crossed memory budgets'; END IF;
  SET LOCAL work_mem='64MB';
  SET LOCAL vexec.enable_bridge_feedback=off;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO plan;
  IF plan->0->'Vexec'->>'Bridge' IS NOT NULL THEN RAISE EXCEPTION 'disabled'; END IF;
  SET LOCAL vexec.enable_bridge_feedback=on;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||replace(q,'min(u.name)','count(*)') INTO plan;
  IF plan->0->'Vexec'->>'Bridge' IS NOT NULL THEN RAISE EXCEPTION 'sensitive aggregate'; END IF;
  ANALYZE edges;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO plan;
  IF plan::text LIKE '%reduce keys after%' THEN RAISE EXCEPTION 'stale statistics'; END IF;
END $$;
-- Explicit inner joins keep their range table numbers. Test both ON and
-- WHERE predicates and make sure rejection doesn't change the original tree.
DO $$
DECLARE
  q text := 'SELECT min(u.name),max(u.name) FROM labels d JOIN tagged t ON d.id=t.tag
             JOIN edges e ON t.k=e.k JOIN users u ON u.id=e.ref
             WHERE d.label=''L1'' AND u.name LIKE ''%''';
  plan json;
  ref record;
  got record;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO ref;
  SET LOCAL vexec.mode=auto;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'cold explicit join'; END IF;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO plan;
  IF plan::text NOT LIKE '%reduce keys after%' THEN RAISE EXCEPTION 'no explicit join reduction'; END IF;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'reduced explicit join'; END IF;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||replace(q,'JOIN edges','LEFT JOIN edges') INTO plan;
  IF plan->0->'Vexec'->>'Bridge' IS NOT NULL THEN RAISE EXCEPTION 'outer join'; END IF;
END $$;
-- The same prepared statement can visit a completely different key set.
PREPARE bridge_report(text,text) AS
SELECT min(u.name),max(u.name) FROM labels d,tagged t,edges e,users u
WHERE d.id=t.tag AND t.k=e.k AND e.ref=u.id AND d.label=$1 AND u.name LIKE $2;
DO $$
DECLARE
  q text := 'EXECUTE bridge_report(''L1'',''%'')';
  plan json;
  ref record;
  got record;
BEGIN
  SET LOCAL plan_cache_mode=force_custom_plan;
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO ref;
  SET LOCAL vexec.mode=auto;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'cold prepared answer'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO plan;
  IF plan::text !~ '"Unique"|"Hashed"' THEN RAISE EXCEPTION 'no prepared reduction'; END IF;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'reduced prepared answer'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||replace(q,'L1','L5000') INTO plan;
  IF plan::text ~ '"Unique"|"Hashed"' THEN RAISE EXCEPTION 'crossed labels'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||replace(q,'%','QQQ%') INTO plan;
  IF plan::text ~ '"Unique"|"Hashed"' THEN RAISE EXCEPTION 'crossed patterns'; END IF;
  EXECUTE 'EXECUTE bridge_report(NULL,''%'')' INTO got;
  IF got.min IS NOT NULL OR got.max IS NOT NULL THEN
    RAISE EXCEPTION 'NULL parameter';
  END IF;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO plan;
  IF plan::text ~ '"Unique"|"Hashed"' THEN RAISE EXCEPTION 'generic plan'; END IF;
END $$;
DEALLOCATE bridge_report;
-- The whole bridge has repeated keys, but L1 visits each output key once.
TRUNCATE edges;
INSERT INTO edges
SELECT (i-1)%20000+1,
       CASE WHEN (i-1)%20000<4000 THEN ((i-1)/20000)*4000+(i-1)%20000 ELSE 1 END
FROM generate_series(1,400000)i;
ALTER TABLE edges ALTER COLUMN ref SET (n_distinct=80000);
ANALYZE edges;
DO $$
DECLARE
  q text := 'SELECT min(u.name),max(u.name) FROM labels d,tagged t,edges e,users u
             WHERE d.id=t.tag AND t.k=e.k AND e.ref=u.id AND d.label=''L1''';
  plan json;
  ref record;
  got record;
BEGIN
  EXECUTE q INTO ref;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'wrong unique slice'; END IF;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO plan;
  IF (plan->0->'Vexec'->>'Bridge') IS DISTINCT FROM
     'keep original join because reduction saved too few leaf searches' THEN
    RAISE EXCEPTION 'no backoff %',plan->0->'Vexec'->>'Bridge';
  END IF;
  -- Saving 5% of the lookups still leaves both DISTINCTs to pay for.
  UPDATE edges SET ref=edges.ref-76000 WHERE edges.ref>=76000;
  ANALYZE edges;
  EXECUTE q INTO got;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'wrong near-unique slice'; END IF;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO plan;
  IF (plan->0->'Vexec'->>'Bridge') IS DISTINCT FROM
     'keep original join because reduction saved too few leaf searches' THEN
    RAISE EXCEPTION 'insufficient savings %',plan->0->'Vexec'->>'Bridge';
  END IF;
END $$;
