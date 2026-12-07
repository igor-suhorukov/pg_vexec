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
