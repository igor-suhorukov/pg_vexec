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
