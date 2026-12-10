SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE SCHEMA vu_win;
SET search_path = vu_win, public;
CREATE TABLE w AS SELECT i, (i/3)%4 k, nullif(i%5,1) x FROM generate_series(1,48) i;
DO $$
BEGIN
  IF EXISTS (SELECT FROM
    (SELECT i, vexec.window_aggregate(NULL::bigint,'sum(integer)',true,'{}',k<>1,x)
      OVER (ORDER BY i ROWS BETWEEN 6 PRECEDING AND 1 PRECEDING) AS val FROM w) got
    WHERE val IS DISTINCT FROM (SELECT sum(DISTINCT x) FROM w WHERE i BETWEEN got.i-6 AND got.i-1 AND k<>1))
    THEN RAISE EXCEPTION 'wrong DISTINCT frame'; END IF;
  IF EXISTS (SELECT FROM
    (SELECT i, vexec.window_aggregate(NULL::int[],'array_agg(anynonarray)',false,'{-2}',true,x,i)
      OVER (PARTITION BY k ORDER BY i RANGE BETWEEN 8 PRECEDING AND CURRENT ROW EXCLUDE CURRENT ROW) AS val FROM w) got
    JOIN w a USING(i) WHERE val IS DISTINCT FROM (SELECT array_agg(x ORDER BY i DESC) FROM w
      WHERE k=a.k AND i BETWEEN got.i-8 AND got.i-1))
    THEN RAISE EXCEPTION 'wrong ordered frame'; END IF;
  PERFORM vexec.window_aggregate(NULL::bigint,'sum(integer)',false,'{}',false,1/(i-i)) OVER () FROM w;
  BEGIN
    PERFORM vexec.window_aggregate(NULL::integer,'sum(integer)',false,'{}',true,i) OVER () FROM w;
    RAISE EXCEPTION 'wrong result type accepted';
  EXCEPTION WHEN datatype_mismatch THEN NULL; END;
END $$;
DROP SCHEMA vu_win CASCADE;
