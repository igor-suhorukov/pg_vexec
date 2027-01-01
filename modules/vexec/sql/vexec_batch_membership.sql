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

-- A DISTINCT projection can use a single group witness. Equal extrema,
-- the exact threshold, missing values and singletons must not qualify.
SET vexec.mode=auto;
CREATE TEMP TABLE witness_keys(k int);
CREATE TEMP TABLE witness_rows(
  id int PRIMARY KEY, k int, n int, CHECK (n IS NULL OR n > 0)
);
INSERT INTO witness_keys VALUES(1),(1),(2),(3),(4),(5),(6),(NULL);
INSERT INTO witness_rows VALUES
  (1,1,1),(2,1,10),(3,1,NULL),(4,2,1),(5,2,9),(6,3,4),(7,3,4),
  (8,4,1),(9,4,NULL),(10,5,NULL),(11,6,1),(12,6,2147483647),
  (13,NULL,1),(14,NULL,99);
DO $$
DECLARE
  q text := 'SELECT DISTINCT d.k FROM witness_keys d
    JOIN witness_rows a ON d.k=a.k JOIN witness_rows b ON b.k=d.k
    WHERE a.id<>b.id AND @(b.n-a.n)>8';
  p jsonb;
  got int[];
  alt text;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%max(%' THEN RAISE EXCEPTION 'missing distance aggregate: %',p; END IF;
  EXECUTE 'SELECT array_agg(k ORDER BY k) FROM ('||q||') s' INTO got;
  IF got IS DISTINCT FROM ARRAY[1,6] THEN RAISE EXCEPTION 'wrong keys: %',got; END IF;
  -- The cardinality reduction should not switch a window's DISTINCT
  -- input from sorted uniqueness to an unordered hash table.
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT k,row_number() OVER (ORDER BY k%2)
           FROM ('||q||') s' INTO p;
  IF p::text NOT LIKE '%"Node Type": "Unique"%' THEN
    RAISE EXCEPTION 'lost sorted distinct: %',p;
  END IF;
  FOREACH alt IN ARRAY ARRAY[
    replace(q,'DISTINCT ',''),
    replace(q,'DISTINCT d.k','DISTINCT d.k, a.id'),
    replace(q,'d.k=a.k','d.k=a.id'),
    replace(q,'a.id<>b.id','a.k<>b.k'),
    replace(q,'b.k=d.k','b.k=a.k'),
    replace(q,'a.n','b.n'),
    replace(q,'>8','> -1'),
    replace(q,'JOIN witness_rows a','LEFT JOIN witness_rows a'),
    q||' AND b.n<10'
  ] LOOP
    EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) '||alt INTO p;
    IF p::text LIKE '%max(%' THEN RAISE EXCEPTION 'unsafe group: %',alt; END IF;
  END LOOP;
  ALTER TABLE witness_rows DROP CONSTRAINT witness_rows_n_check;
  INSERT INTO witness_rows VALUES(16,7,-2147483648),(17,7,1);
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%max(%' THEN RAISE EXCEPTION 'unchecked subtraction'; END IF;
  DELETE FROM witness_rows WHERE k=7;
  ALTER TABLE witness_rows ADD CHECK (n > 0) NOT VALID;
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%max(%' THEN RAISE EXCEPTION 'unvalidated range'; END IF;
  ALTER TABLE witness_rows VALIDATE CONSTRAINT witness_rows_n_check;
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%max(%' THEN RAISE EXCEPTION 'validated check ignored'; END IF;
  ALTER TABLE witness_rows DROP CONSTRAINT witness_rows_pkey;
  INSERT INTO witness_rows VALUES(15,5,1),(15,5,99);
  EXECUTE 'SELECT array_agg(k ORDER BY k) FROM ('||q||') s' INTO got;
  IF got IS DISTINCT FROM ARRAY[1,6] THEN RAISE EXCEPTION 'duplicate identifiers: %',got; END IF;
END $$;
DROP TABLE witness_rows,witness_keys;
RESET vexec.mode;
