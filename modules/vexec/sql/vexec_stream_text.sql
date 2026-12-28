-- SPDX-License-Identifier: Apache-2.0
-- Retain lag results across input calls and count only true comparisons.
BEGIN;
SET LOCAL vexec.mode = off;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.debug_check_plans = on;
SET LOCAL vexec.min_rows = 10000;
CREATE TEMP TABLE tw AS
SELECT i, CASE i%13 WHEN 0 THEN NULL WHEN 1 THEN ''
              WHEN 2 THEN repeat('X',64)||'b' WHEN 3 THEN repeat('X',64)||'a'
              ELSE 'k'||(i%13) END COLLATE "C" AS a,
       CASE WHEN i%71=0 THEN NULL WHEN i%7=0 THEN 'shared-'||(i%83)
            ELSE (i%1009)::text END COLLATE "C" AS b,
       CASE WHEN i%11=0 THEN NULL WHEN i%431=0 THEN repeat('value',1000)
            ELSE (i%3)::text END AS v
FROM generate_series(1,12000) i;
ANALYZE tw;
DO $$
DECLARE
  nav text := 'SELECT i, prev, count(*) FILTER (WHERE prev<>v) OVER w AS changes,
                     count(*) FILTER (WHERE prev=v) OVER w AS unchanged,
                     row_number() OVER w AS rn
               FROM (SELECT i,a,b,v,lag(v,1,''start'') OVER w AS prev, b AS unused
                     FROM tw WINDOW w AS (PARTITION BY a ORDER BY i)) x
               WINDOW w AS (PARTITION BY a ORDER BY i ROWS UNBOUNDED PRECEDING)';
  p jsonb;
  query text;
  mem text;
BEGIN
  FOREACH mem IN ARRAY ARRAY['64kB','64MB'] LOOP
    PERFORM set_config('work_mem',mem,true);
    PERFORM set_config('vexec.batch_format',CASE mem WHEN '64kB' THEN 'arrow' ELSE 'postgres' END,true);
    FOREACH query IN ARRAY ARRAY[nav,
      'SELECT i, lag(v) OVER w AS p1, lag(v,1) OVER w AS p2, lag(v,1,NULL::text) OVER w AS p3,
              rank() OVER w, dense_rank() OVER w FROM tw
       WINDOW w AS (PARTITION BY a ORDER BY i)',
      'SELECT k,i,prev FROM generate_series(1,3) k CROSS JOIN LATERAL
       (SELECT i,lag(v,1,''?'') OVER (PARTITION BY a ORDER BY i) AS prev
        FROM tw WHERE i%k=0 ORDER BY a,i LIMIT 27) z'
    ] LOOP
      SET LOCAL vexec.mode = off;
      EXECUTE 'CREATE TEMP TABLE tw_ref AS '||query;
      SET LOCAL vexec.mode = auto;
      EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, VERBOSE, FORMAT JSON) '||query INTO p;
      IF query=nav AND regexp_count(p::text,'StreamingWindow') <> 2 THEN
        RAISE EXCEPTION 'missing streaming navigation or filter %', p;
      END IF;
      EXECUTE 'CREATE TEMP TABLE tw_got AS '||query;
      SET LOCAL vexec.mode = off;
      IF EXISTS ((TABLE tw_ref EXCEPT ALL TABLE tw_got) UNION ALL
                 (TABLE tw_got EXCEPT ALL TABLE tw_ref)) THEN
        RAISE EXCEPTION 'text window mismatch for % at %',query,mem;
      END IF;
      DROP TABLE tw_ref,tw_got;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.mode = auto;
  FOREACH query IN ARRAY ARRAY[
    'SELECT lag(v,2) OVER (PARTITION BY a ORDER BY i) FROM tw',
    'SELECT lag(v,1,b) OVER (PARTITION BY a ORDER BY i) FROM tw',
    'SELECT count(*) FILTER (WHERE a<>b) OVER (PARTITION BY a ORDER BY i ROWS 3 PRECEDING) FROM tw'
  ] LOOP
    EXECUTE 'EXPLAIN (FORMAT JSON) '||query INTO p;
    IF p::text LIKE '%StreamingWindow%' THEN RAISE EXCEPTION 'unsafe navigation or filter'; END IF;
  END LOOP;
END $$;
ROLLBACK;
