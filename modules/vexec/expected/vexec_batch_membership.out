-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE UNLOGGED TABLE batch_dim(name text UNIQUE, id int);
INSERT INTO batch_dim SELECT 'k'||i, NULLIF(i%14,0) FROM generate_series(1,16)i;
CREATE UNLOGGED TABLE batch_fact AS
  SELECT i%160 AS id, timestamptz '2020-01-01 UTC'+(i/160)*interval '1 second' AS ts
  FROM generate_series(0,799999)i;
CREATE INDEX ON batch_fact(id, ts DESC);
ANALYZE batch_dim;
ANALYZE batch_fact;
DO $$
DECLARE names text; q text; p jsonb; ref bigint[]; got bigint[]; r record; alt text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=3;
  SELECT string_agg(quote_literal('k'||i),',') INTO names FROM generate_series(1,16)i;
  q := format($q$SELECT id%%2 AS k,count(*) AS n FROM batch_fact f
        WHERE id IN (SELECT id FROM batch_dim WHERE name IN (%s))
        AND ts >= '2020-01-01 UTC' AND ts < '2020-01-02 UTC'
        GROUP BY 1 ORDER BY 1$q$,names);
  FOR r IN EXECUTE q LOOP ref := array_append(ref,r.n); END LOOP;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%InitPlan%' THEN RAISE EXCEPTION 'no batched probe: %',p; END IF;
  FOR r IN EXECUTE q LOOP got := array_append(got,r.n); END LOOP;
  IF got IS DISTINCT FROM ref OR ref IS DISTINCT FROM ARRAY[30000,35000]::bigint[] THEN
    RAISE EXCEPTION 'wrong membership count: %, %',ref,got;
  END IF;
  FOREACH alt IN ARRAY ARRAY[
    replace(q,names,'''k1'',''k2'''),
    replace(q,'2020-01-02 UTC','2020-01-01 00:03 UTC'),
    replace(q,'SELECT id FROM','SELECT f.id FROM'),
    q
  ] LOOP
    IF alt=q THEN SET LOCAL max_parallel_workers_per_gather=0; END IF;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||alt INTO p;
    IF p::text LIKE '%InitPlan%' THEN RAISE EXCEPTION 'unexpected batch: %',p; END IF;
  END LOOP;
  SET LOCAL max_parallel_workers_per_gather=3;
  ALTER TABLE batch_dim DROP CONSTRAINT batch_dim_name_key;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%InitPlan%' THEN RAISE EXCEPTION 'unbounded lookup'; END IF;
END $$;
DROP TABLE batch_fact,batch_dim;
RESET vexec.mode;
