-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TABLE array_memory AS SELECT i AS id,
  CASE WHEN i%97=0 THEN NULL ELSE i%4096 END AS k,
  CASE WHEN i%13=0 THEN NULL ELSE i%31-15 END AS a
  FROM generate_series(1,32769)i;
ANALYZE array_memory;
DO $$
DECLARE fmt text; budget text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL hash_mem_multiplier=1;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH budget IN ARRAY ARRAY['64kB','16MB'] LOOP
      PERFORM set_config('work_mem',budget,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT k,sum(a),count(*),min(id) FROM array_memory GROUP BY k',
        'SELECT id,sum(a),count(*) FROM array_memory GROUP BY id',
        'SELECT k,id%3,sum(a),count(*) FROM array_memory GROUP BY 1,2',
        'SELECT k,sum(a) FILTER(WHERE id%7=0) FROM array_memory GROUP BY k',
        'SELECT k,sum(a) FROM array_memory WHERE false GROUP BY k',
        'SELECT k,sum(a),array_agg(a ORDER BY id) FROM array_memory GROUP BY k'
      ] LOOP
        SET LOCAL vexec.mode=off;
        EXECUTE 'CREATE TEMP TABLE array_ref AS '||q;
        SET LOCAL vexec.mode=force;
        EXECUTE 'CREATE TEMP TABLE array_got AS '||q;
        IF EXISTS ((TABLE array_ref EXCEPT ALL TABLE array_got) UNION ALL
                   (TABLE array_got EXCEPT ALL TABLE array_ref)) THEN
          RAISE EXCEPTION 'array aggregation mismatch in % at %: %',fmt,budget,q; END IF;
        DROP TABLE array_ref,array_got;
      END LOOP;
    END LOOP;
  END LOOP;
  SET LOCAL work_mem='16MB';
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT k,sum(a),count(*) FROM array_memory GROUP BY k' INTO p;
  IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' OR
     p::text NOT LIKE '%array of %' OR jsonb_path_exists(p,'$.**."Buckets"') THEN
    RAISE EXCEPTION 'array aggregation allocated hash buckets: %',p; END IF;
  -- A small first-batch range fits, but its groups later exhaust the budget.
  -- The array must remain the lookup table after spill begins.
  SET LOCAL work_mem='128kB';
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT k,sum(a),count(*) FROM array_memory GROUP BY k' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Spilled Rows" ? (@ > 0)') OR
     p::text LIKE '%then hashed%' THEN
    RAISE EXCEPTION 'array migrated to hash before spilling: %',p; END IF;
  -- Replayed partitions can use small hash tables of their own. The array
  -- should not add a planner-sized table to the peak memory at first spill.
  IF (p#>>'{0,Plan,Memory Usage}')::bigint>256 THEN
    RAISE EXCEPTION 'array spill exceeded its allocation headroom: %',p; END IF;
END $$;
-- A sparse outlier changes the representation when it fits. Migration must
-- retain signed/NULL keys and every transition, including after rescan.
SET vexec.mode=off;
CREATE TABLE array_outlier AS SELECT i AS id,
  CASE WHEN i<=8192 THEN i%31-15 WHEN i%11=0 THEN NULL
       WHEN i%2=0 THEN -2147483648 ELSE 2147483647 END AS k
  FROM generate_series(1,16385)i;
ANALYZE array_outlier;
DO $$
DECLARE p jsonb; q text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL work_mem='16MB';
  q:='SELECT k,sum(id),count(*) FROM array_outlier GROUP BY k';
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE array_ref AS '||q;
  SET LOCAL vexec.mode=force;
  EXECUTE 'CREATE TEMP TABLE array_got AS '||q;
  IF EXISTS ((TABLE array_ref EXCEPT ALL TABLE array_got) UNION ALL
             (TABLE array_got EXCEPT ALL TABLE array_ref)) THEN
    RAISE EXCEPTION 'array migration lost groups'; END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%then hashed%' OR NOT jsonb_path_exists(p,'$.**."Buckets"') THEN
    RAISE EXCEPTION 'sparse outlier did not migrate to hash: %',p; END IF;
  DROP TABLE array_ref,array_got;
  q:='SELECT o.n,g.* FROM (VALUES(3),(7),(19))o(n) CROSS JOIN LATERAL
    (SELECT k,sum(id),count(*) FROM array_outlier WHERE id<o.n*500 GROUP BY k OFFSET 0)g';
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE array_ref AS '||q;
  SET LOCAL vexec.mode=force;
  EXECUTE 'CREATE TEMP TABLE array_got AS '||q;
  IF EXISTS ((TABLE array_ref EXCEPT ALL TABLE array_got) UNION ALL
             (TABLE array_got EXCEPT ALL TABLE array_ref)) THEN
    RAISE EXCEPTION 'array rescan mismatch'; END IF;
  DROP TABLE array_ref,array_got;
END $$;
DROP TABLE array_outlier,array_memory;
-- Composite bounded keys use contiguous COUNT(*) states. The smallint
-- dimension includes NULL and the signed endpoints without a predicate.
SET vexec.mode=off;
CREATE TABLE array_counts AS SELECT
  CASE WHEN n%19=0 THEN NULL ELSE (n-32769)::smallint END AS s,
  n%3-1 AS b,(n%2)::bigint AS c,n%17-8 AS d FROM generate_series(1,65536)n;
ANALYZE array_counts;
DO $$
DECLARE fmt text; budget text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH budget IN ARRAY ARRAY['64kB','16MB'] LOOP
      PERFORM set_config('work_mem',budget,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT s,b,count(*) FROM array_counts WHERE b BETWEEN -1 AND 1 GROUP BY s,b',
        'SELECT b,d,count(*) FROM array_counts WHERE b BETWEEN -1 AND 1
         AND d BETWEEN -8 AND 8 GROUP BY b,d',
        'SELECT s,b,c,count(*) FROM array_counts WHERE s BETWEEN -16 AND 16
         AND b BETWEEN -1 AND 1 AND c BETWEEN 0 AND 1 GROUP BY s,b,c HAVING count(*)>0',
        'SELECT s,b,count(*) FROM array_counts WHERE s BETWEEN -2 AND 2
         AND b BETWEEN -1 AND 1 AND false GROUP BY s,b'
      ] LOOP
        SET LOCAL vexec.mode=off;
        EXECUTE 'CREATE TEMP TABLE array_ref AS '||q;
        SET LOCAL vexec.mode=force;
        EXECUTE 'CREATE TEMP TABLE array_got AS '||q;
        IF EXISTS ((TABLE array_ref EXCEPT ALL TABLE array_got) UNION ALL
                   (TABLE array_got EXCEPT ALL TABLE array_ref)) THEN
          RAISE EXCEPTION 'composite counters differ in % at %: %',fmt,budget,q; END IF;
        DROP TABLE array_ref,array_got;
      END LOOP;
    END LOOP;
  END LOOP;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT s,b,count(*) FROM array_counts
    WHERE b BETWEEN -1 AND 1 GROUP BY s,b' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Group Count Array" ? (@ > 65536)') THEN
    RAISE EXCEPTION 'composite counter path was not exercised: %',p; END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT b,d,count(*) FROM array_counts
    WHERE b BETWEEN -1 AND 1 AND d BETWEEN -8 AND 8 GROUP BY b,d' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Group Count Array" ? (@ == 72)') THEN
    RAISE EXCEPTION 'int4 pair counters were not exercised: %',p; END IF;
END $$;
DROP TABLE array_counts;
RESET vexec.mode;
