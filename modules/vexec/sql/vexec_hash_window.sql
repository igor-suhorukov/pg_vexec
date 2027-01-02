-- SPDX-License-Identifier: Apache-2.0
-- The vanilla planner must decide whether the window's input needs a
-- global order before upper paths (including a subquery's) are built.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL vexec.debug_check_plans=on;
SET LOCAL vexec.min_rows=10000;
SET LOCAL work_mem='16MB';
CREATE TEMP TABLE hw AS
  SELECT i, i%127 AS k, nullif(i%19,0) AS v, 'p'||nullif(i%5,0) AS t
  FROM generate_series(1,16000) i;
ANALYZE hw;
DO $$
DECLARE
  q text := 'SELECT i,sum(v) OVER (PARTITION BY k) FROM hw';
  p jsonb;
BEGIN
  SET LOCAL vexec.mode=explain;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO p;
  IF (p->0->'Plan')::text LIKE '%VecWindowHashAgg%'
     OR NOT jsonb_path_exists(p, '$[0].Vexec.Alternatives[*] ? (@.Node == "VecWindowHashAgg" && @.Possible == true)')
    THEN RAISE EXCEPTION 'missing cost-only alternative %',p; END IF;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) '||q INTO p;
  IF p#>>'{0,Plan,Node Type}' IS DISTINCT FROM 'WindowAgg'
     OR p#>>'{0,Plan,Plans,0,Custom Plan Provider}' IS DISTINCT FROM 'VecWindowHashAgg'
     OR p#>>'{0,Plan,Plans,0,Partitions}' IS DISTINCT FROM '127'
    THEN RAISE EXCEPTION 'expected partition hashing %',p; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT row_number() OVER (PARTITION BY k ORDER BY i) FROM hw' INTO p;
  IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'StreamingWindow'
     OR p#>>'{0,Plan,Plans,0,Custom Plan Provider}' IS DISTINCT FROM 'VecWindowHashAgg'
    THEN RAISE EXCEPTION 'expected streaming over hash partitions %',p; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT sum(v) OVER (PARTITION BY k ORDER BY i)
            FROM hw ORDER BY k,i LIMIT 5' INTO p;
  IF p::text LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'lost useful full sort'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT sum(v) OVER (PARTITION BY i) FROM hw' INTO p;
  IF p::text LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'hashed singleton partitions'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT sum(v) OVER (PARTITION BY t ORDER BY i) FROM hw' INTO p;
  IF p::text LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'overpriced full sort'; END IF;
  SET LOCAL vexec.min_rows=20000;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'ignored min_rows'; END IF;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT rank() OVER (PARTITION BY v ORDER BY k,i) FROM hw' INTO p;
  IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'StreamingWindow'
     OR p#>>'{0,Plan,Plans,0,Custom Plan Provider}' IS DISTINCT FROM 'VecWindowHashAgg'
    THEN RAISE EXCEPTION 'force retained a plain sort %',p; END IF;
  SET LOCAL vexec.enable_window=off;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'disabled window'; END IF;
  SET LOCAL vexec.enable_window=on;
  SET LOCAL enable_hashagg=off;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'disabled hashing'; END IF;
  SET LOCAL enable_hashagg=on;
  FOREACH q IN ARRAY ARRAY[
    'SELECT sum(v) OVER (ORDER BY i) FROM hw',
    'SELECT sum(v) OVER (PARTITION BY k::bit(8)) FROM hw',
    'SELECT sum(v) OVER (PARTITION BY k),count(*) OVER (PARTITION BY k,v) FROM hw',
    'SELECT sum(v) OVER (PARTITION BY k ORDER BY i) FROM (SELECT * FROM hw ORDER BY k,i) s'
  ] LOOP
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF p::text LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'unsafe hash window %',q; END IF;
  END LOOP;
END $$;
-- Check both the in-memory order and the last-level spill sort. The two
-- identical PARTITION BY lists with different frames share a single input.
SET LOCAL hash_mem_multiplier=1;
DO $$
DECLARE q text; fmt text; p jsonb;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    PERFORM set_config('work_mem',CASE fmt WHEN 'arrow' THEN '64kB' ELSE '16MB' END,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT i,sum(v) OVER (PARTITION BY k) AS s FROM hw',
      'SELECT i,sum(v) OVER (PARTITION BY t COLLATE "C",k%3 ORDER BY v DESC NULLS LAST,i
         ROWS BETWEEN 3 PRECEDING AND 1 FOLLOWING) AS s FROM hw',
      'SELECT i,sum(v) OVER (PARTITION BY t ORDER BY v NULLS FIRST) AS s,
         count(*) OVER (PARTITION BY t) AS n FROM hw',
      'SELECT * FROM (SELECT i,k,row_number() OVER (PARTITION BY k ORDER BY i) AS r
         FROM hw) s WHERE r<=3 ORDER BY k,i LIMIT 31',
      'SELECT k,v,sum(count(*)) OVER (PARTITION BY k ORDER BY v) FROM hw GROUP BY k,v'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE hw_ref AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) '||q INTO p;
      IF p::text NOT LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'missing hash window %',p; END IF;
      IF fmt='arrow' AND q LIKE 'SELECT i,sum(v) OVER (PARTITION BY k)%' AND
         (p#>>'{0,Plan,Plans,0,Rows In}' IS DISTINCT FROM '16000' OR
          p#>>'{0,Plan,Plans,0,Partitions}' IS DISTINCT FROM '127' OR
          NOT jsonb_path_exists(p, '$.**."Spill Files" ? (@ > 0)'))
        THEN RAISE EXCEPTION 'incorrect spill counters %',p; END IF;
      IF fmt='arrow' AND q LIKE '%PARTITION BY t ORDER%'
         AND NOT jsonb_path_exists(p, '$.**."Rows Sorted Past the Last Level" ? (@ > 0)')
        THEN RAISE EXCEPTION 'spill sort not exercised %',p; END IF;
      EXECUTE 'CREATE TEMP TABLE hw_got AS '||q;
      SET LOCAL vexec.mode=off;
      IF EXISTS ((TABLE hw_ref EXCEPT ALL TABLE hw_got) UNION ALL (TABLE hw_got EXCEPT ALL TABLE hw_ref))
        THEN RAISE EXCEPTION 'window mismatch in % for %',fmt,q; END IF;
      IF q LIKE '%LIMIT%' AND (SELECT array_agg(r::text ORDER BY ctid) FROM hw_ref r)
          IS DISTINCT FROM (SELECT array_agg(r::text ORDER BY ctid) FROM hw_got r)
        THEN RAISE EXCEPTION 'outer ORDER BY lost'; END IF;
      DROP TABLE hw_ref,hw_got;
    END LOOP;
  END LOOP;
END $$;
-- A single run with both endpoints of the smallint range and a NULL bucket.
SET LOCAL work_mem='64MB';
CREATE TEMP TABLE hw_short AS
  SELECT CASE WHEN i%13 <> 0 THEN (i%65536 - 32768)::int2 END AS v
  FROM generate_series(1,140000) i;
ANALYZE hw_short;
DO $$
DECLARE
  q text;
  ordering text;
  p json;
BEGIN
  FOREACH ordering IN ARRAY ARRAY['ASC NULLS LAST','DESC NULLS FIRST'] LOOP
    q := 'SELECT v,sum(v) OVER w,avg(v) OVER w,count(*) OVER w FROM hw_short ' ||
         'WINDOW w AS (ORDER BY v ' || ordering || ' ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING)';
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE hw_ref AS ' || q;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
    IF p::text NOT LIKE '%VecWindowHashAgg%' THEN RAISE EXCEPTION 'missing window sort %',p; END IF;
    EXECUTE 'CREATE TEMP TABLE hw_got AS ' || q;
    SET LOCAL vexec.mode=off;
    IF EXISTS ((TABLE hw_ref EXCEPT ALL TABLE hw_got) UNION ALL (TABLE hw_got EXCEPT ALL TABLE hw_ref))
      THEN RAISE EXCEPTION 'smallint window mismatch for %', ordering; END IF;
    DROP TABLE hw_ref,hw_got;
  END LOOP;
END $$;
ROLLBACK;
