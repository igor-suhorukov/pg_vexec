-- Missing buckets and present, all-NULL buckets have different join semantics.
BEGIN;
CREATE TEMP TABLE pv_measure(k varchar, bucket bigint, amount numeric);
INSERT INTO pv_measure VALUES ('a',1,2),('a',1,3),('a',2,NULL),('b',1,9),(NULL,1,8),(NULL,2,7);
DO $$
DECLARE
  q text := 'WITH g AS (SELECT k,bucket,sum(amount) s FROM pv_measure GROUP BY k,bucket)
    SELECT x.k,x.s first_sum,y.s second_sum FROM g x,g y
    WHERE x.k=y.k AND x.bucket=1 AND y.bucket=2';
  p jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%sum(CASE%' THEN RAISE EXCEPTION 'missing grouped pivot'; END IF;
  EXECUTE 'CREATE TEMP TABLE pv_result AS '||q;
  IF (SELECT count(*) FROM pv_result)<>1 OR NOT EXISTS
    (SELECT FROM pv_result WHERE k='a' AND first_sum=5 AND second_sum IS NULL)
    THEN RAISE EXCEPTION 'incorrect bucket membership'; END IF;
END $$;
ROLLBACK;
-- One row per ordering key permits adjacent ranks, including nullable payloads.
BEGIN;
CREATE TEMP TABLE neighbor_input(k varchar, m int, x int);
INSERT INTO neighbor_input VALUES ('a',1,NULL),('a',2,2),('a',2,3),('a',4,7),(NULL,1,1),(NULL,2,2),(NULL,4,4);
DO $$
DECLARE q text := 'WITH g AS (SELECT k,m,sum(x) AS x,rank() OVER (PARTITION BY k ORDER BY m) AS r
  FROM neighbor_input GROUP BY k,m) SELECT c.m,c.x,p.x AS px,n.x AS nx FROM g c,g p,g n
  WHERE c.k=p.k AND c.k=n.k AND c.r=p.r+1 AND c.r=n.r-1'; p jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%lag(%' OR p::text NOT LIKE '%lead(%' THEN RAISE EXCEPTION 'missing offsets'; END IF;
  EXECUTE 'CREATE TEMP TABLE neighbor_result AS '||q;
  IF (SELECT count(*) FROM neighbor_result)<>1 OR NOT EXISTS
    (SELECT FROM neighbor_result WHERE m=2 AND x=5 AND px IS NULL AND nx=7)
    THEN RAISE EXCEPTION 'incorrect neighbors'; END IF;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||replace(q,'GROUP BY k,m','GROUP BY k,m,x') INTO p;
  IF p::text LIKE '%lag(%' THEN RAISE EXCEPTION 'accepted tied ranks'; END IF;
END $$;
ROLLBACK;
