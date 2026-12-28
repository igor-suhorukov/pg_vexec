-- SPDX-License-Identifier: Apache-2.0
-- Short and long first keys, NULLs, an unbalanced pivot tree and colliding
-- prefixes of different second keys. The exact order must survive spills.
BEGIN;
SET LOCAL vexec.mode = off;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.debug_check_plans = on;
SET LOCAL vexec.min_rows = 10000;
CREATE TEMP TABLE tw AS
SELECT i, CASE i%13 WHEN 0 THEN NULL WHEN 1 THEN ''
              WHEN 2 THEN repeat('X',64)||'b' WHEN 3 THEN repeat('X',64)||'a'
              ELSE 'k'||(i%13) END COLLATE "C" AS a,
       CASE WHEN i%71=0 THEN NULL WHEN i%5=0 THEN '' WHEN i%7=0 THEN 'shared-'||(i%83)
            ELSE (i%1009)::text END COLLATE "C" AS b
FROM generate_series(1,24000) i;
ANALYZE tw;
DO $$
DECLARE
  q text := 'SELECT i, a, b, sum(i) OVER w AS s
              FROM tw WINDOW w AS (PARTITION BY a,b ORDER BY i)
              ORDER BY a,b,i';
  p jsonb;
  mem text;
BEGIN
  FOREACH mem IN ARRAY ARRAY['64kB','64MB'] LOOP
    PERFORM set_config('work_mem',mem,true);
    PERFORM set_config('vexec.batch_format',CASE mem WHEN '64kB' THEN 'arrow' ELSE 'postgres' END,true);
    SET LOCAL vexec.mode = off;
    EXECUTE 'CREATE TEMP TABLE tw_ref AS '||q;
    SET LOCAL vexec.mode = auto;
    EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, VERBOSE, FORMAT JSON) '||q INTO p;
    IF p::text NOT LIKE '%text pair prefix%' OR
       (mem='64kB' AND COALESCE((p#>>'{0,Plan,Temp Written Blocks}')::bigint,0)=0) THEN
      RAISE EXCEPTION 'missing packed text window sort or spill %',p;
    END IF;
    EXECUTE 'CREATE TEMP TABLE tw_got AS '||q;
    SET LOCAL vexec.mode = off;
    IF EXISTS ((TABLE tw_ref EXCEPT ALL TABLE tw_got) UNION ALL
               (TABLE tw_got EXCEPT ALL TABLE tw_ref)) OR
       (SELECT array_agg(i ORDER BY ctid) FROM tw_ref) IS DISTINCT FROM
       (SELECT array_agg(i ORDER BY ctid) FROM tw_got) THEN
      RAISE EXCEPTION 'incorrect window result or global order at %',mem;
    END IF;
    DROP TABLE tw_ref,tw_got;
  END LOOP;
  SET LOCAL vexec.mode = auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT sum(i) OVER (PARTITION BY b,a ORDER BY i) FROM tw' INTO p;
  IF p::text LIKE '%text pair prefix%' THEN RAISE EXCEPTION 'high-cardinality leading key'; END IF;
  SET LOCAL vexec.enable_sort = off;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%text pair prefix%' THEN RAISE EXCEPTION 'ignored enable_sort'; END IF;
END $$;
ROLLBACK;
