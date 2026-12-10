-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_test;
CREATE SCHEMA ordered_test;
SET search_path = ordered_test, public;
CREATE FUNCTION fold_step(bigint,bigint,int) RETURNS bigint
AS '$libdir/vexec_test','vexec_test_vector_roll' LANGUAGE C IMMUTABLE
SUPPORT vexec.vector_function;
CREATE AGGREGATE fold(bigint,int) (SFUNC=fold_step,STYPE=bigint);
CREATE FUNCTION frame_size(int) RETURNS bigint
AS '$libdir/vexec_test','vexec_test_frame_size' LANGUAGE C WINDOW STABLE;
CREATE FUNCTION frame_calls() RETURNS int
AS '$libdir/vexec_test','vexec_test_frame_calls' LANGUAGE C VOLATILE;
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = off;
SET work_mem = '64kB';
SET vexec.batch_rows = 1024;
CREATE TABLE numbers AS SELECT i, i%11 k, i%5 z,
  CASE WHEN i%19<>0 THEN (i%353)::bigint END x,
  CASE WHEN i%17<>0 THEN i%5 END y, i%2=1 AND i%11<>5 pass
FROM generate_series(1,9303) i;

-- A multi-argument order-sensitive SFUNC, extra sort-only arguments,
-- rejected duplicates, an entirely filtered group and external sort.
DO $$
DECLARE expr text; fmt text; q text; p jsonb;
BEGIN
  FOREACH expr IN ARRAY ARRAY[
    'fold(DISTINCT x,y ORDER BY x DESC NULLS FIRST,y)',
    'fold(x,y ORDER BY z DESC,i) FILTER (WHERE pass)',
    'fold(DISTINCT x,y) FILTER (WHERE pass)'] LOOP
    q := 'SELECT k,'||expr||' AS v FROM numbers GROUP BY k';
    PERFORM set_config('vexec.mode','off',true);
    EXECUTE 'CREATE TEMP TABLE ref AS '||q;
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      PERFORM set_config('vexec.mode','force',true);
      PERFORM set_config('vexec.batch_format',fmt,true);
      EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) '||q INTO p;
      IF coalesce((p->0->'Plan'->>'Vector SFUNC Calls')::int,0) = 0 THEN
        RAISE EXCEPTION 'missing ordered vector transition: %',p;
      END IF;
      EXECUTE 'CREATE TEMP TABLE got AS '||q;
      IF EXISTS ((TABLE got EXCEPT ALL TABLE ref) UNION ALL (TABLE ref EXCEPT ALL TABLE got))
        THEN RAISE EXCEPTION 'wrong ordered fold: %, %',expr,fmt; END IF;
      DROP TABLE got;
    END LOOP;
    DROP TABLE ref;
  END LOOP;
END $$;

-- Independent input orders, including a filtered DISTINCT branch.
DO $$
DECLARE q text := 'SELECT k,fold(x,y ORDER BY i DESC) a,
  fold(DISTINCT x,y ORDER BY x,y) FILTER (WHERE pass) b,
  fold(x,y ORDER BY z,i) c FROM numbers GROUP BY k HAVING k<>8'; p jsonb;
BEGIN
  PERFORM set_config('vexec.mode','off',true);
  EXECUTE 'CREATE TEMP TABLE multi_ref AS '||q;
  PERFORM set_config('vexec.mode','force',true);
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
  IF jsonb_array_length(jsonb_path_query_array(p,'strict $.**."Vector SFUNC Calls"')) <> 3
    THEN RAISE EXCEPTION 'expected three vector branches: %',p; END IF;
  EXECUTE 'CREATE TEMP TABLE multi_got AS '||q;
  IF EXISTS ((TABLE multi_got EXCEPT ALL TABLE multi_ref) UNION ALL
             (TABLE multi_ref EXCEPT ALL TABLE multi_got)) THEN RAISE EXCEPTION 'wrong groups'; END IF;
END $$;

-- An index can deliver the order for grouping and DISTINCT together.
CREATE INDEX numbers_kxy ON numbers(k,x DESC NULLS FIRST,y);
ANALYZE numbers;
DO $$
DECLARE p jsonb; plain bigint; ordered bigint;
BEGIN
  PERFORM set_config('vexec.mode','force',true);
  PERFORM set_config('enable_seqscan','off',true);
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON)
           SELECT k,fold(DISTINCT x,y ORDER BY x DESC NULLS FIRST,y) FROM numbers GROUP BY k' INTO p;
  IF p->0->'Plan'->'Plans'->0->>'Node Type' <> 'Unique' OR
     p->0->'Plan'->'Plans'->0->'Plans'->0->>'Index Name' IS DISTINCT FROM 'numbers_kxy'
     THEN RAISE EXCEPTION 'ordered index was not used: %',p; END IF;
  SELECT fold(DISTINCT 3::bigint,2) INTO ordered FROM numbers;
  SELECT fold(3::bigint,2) INTO plain;
  IF ordered IS DISTINCT FROM plain THEN RAISE EXCEPTION 'wrong constant DISTINCT'; END IF;
END $$;

-- A SQL batch reducer and a sort-only argument.
CREATE FUNCTION cat_batch(s text, xs text[]) RETURNS text
LANGUAGE SQL IMMUTABLE STRICT RETURN s || array_to_string(xs,'');
CREATE FUNCTION cat_step(s text, x text) RETURNS text
LANGUAGE SQL IMMUTABLE STRICT RETURN vexec.batch_state(cat_batch(s,ARRAY[x]));
CREATE AGGREGATE cat(text) (SFUNC=cat_step,STYPE=text,INITCOND='');
CREATE TABLE labels AS SELECT i, chr(97+i%23) x FROM numbers WHERE i<=2500;
DO $$
DECLARE p jsonb; got text; ref text;
BEGIN
  PERFORM set_config('vexec.mode','force',true);
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT cat(x ORDER BY i DESC) FROM labels' INTO p;
  IF coalesce((p->0->'Plan'->>'Batch SFUNC Calls')::int,0)=0 THEN
    RAISE EXCEPTION 'missing ordered SQL batch reducer: %',p; END IF;
  SELECT cat(x ORDER BY i DESC), string_agg(x,'' ORDER BY i DESC) INTO got,ref FROM labels;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'wrong ordered SQL reducer'; END IF;
  SELECT cat(x ORDER BY i DESC) INTO got FROM labels;
  IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'wrong batched SQL reducer'; END IF;
END $$;

-- Two native value columns, DISTINCT tuples and independent key directions.
CREATE FUNCTION frame_pairs(int,int) RETURNS int[]
AS '$libdir/vexec_test','vexec_test_frame_pairs' LANGUAGE C WINDOW STABLE;
SELECT DISTINCT frame_pairs(a,b) OVER () AS pairs
FROM (VALUES (2,NULL::int),(1,NULL),(1,4),(2,4),(2,NULL),(1,4),(NULL,4)) t(a,b);

-- Apply aggregate-local ordering independently of the window's frame order.
-- Compare frame membership to PostgreSQL count(*) and count(distinct) to
-- the distinct elements of PostgreSQL's actual frame, including exclusions.
DO $$
DECLARE fmt text; w text; keys text; calls int; wrong int;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.mode','force',true);
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH w IN ARRAY ARRAY[
      'ROWS BETWEEN 5 PRECEDING AND 2 FOLLOWING',
      'ROWS BETWEEN 2 FOLLOWING AND 3 FOLLOWING EXCLUDE CURRENT ROW',
      'GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW EXCLUDE GROUP',
      'GROUPS BETWEEN CURRENT ROW AND 1 FOLLOWING EXCLUDE TIES',
      'RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW EXCLUDE CURRENT ROW',
      'RANGE BETWEEN 2 PRECEDING AND 1 FOLLOWING'] LOOP
      keys := CASE WHEN left(w,4)='ROWS' THEN 'i' ELSE 'z' END;
      calls := frame_calls();
      EXECUTE format('SELECT count(*) FROM (
          SELECT frame_size(y) OVER w a, count(*) OVER w b,
                 vexec.count_distinct(y) OVER w d, array_agg(y) OVER w vals,
                 vexec.array_agg_distinct(y) OVER w orderedvals
          FROM numbers WHERE i<=440 WINDOW w AS (PARTITION BY k ORDER BY %s %s)) s
          WHERE a<>b OR d<>(SELECT count(DISTINCT v) FROM unnest(vals) v)
             OR orderedvals IS DISTINCT FROM (SELECT array_agg(DISTINCT v ORDER BY v) FROM unnest(vals) v)',keys,w)
        INTO wrong;
      IF wrong <> 0 THEN RAISE EXCEPTION 'wrong frames for % in %',w,fmt; END IF;
      IF frame_calls()-calls <> 11 THEN
        RAISE EXCEPTION 'expected one multi-output call per partition: %, %',w,frame_calls()-calls;
      END IF;
    END LOOP;
    FOREACH w IN ARRAY ARRAY['RANGE BETWEEN 7 PRECEDING AND 4 FOLLOWING EXCLUDE TIES',
                              'GROUPS BETWEEN 2 PRECEDING AND 3 FOLLOWING EXCLUDE GROUP'] LOOP
      calls := frame_calls();
      EXECUTE format('SELECT count(*) FROM (SELECT frame_size(y) OVER win a, count(*) OVER win b
        FROM numbers WHERE i<=3545 WINDOW win AS (ORDER BY (CASE WHEN i%%17=0 THEN NULL ELSE i/4 END)
        DESC NULLS FIRST %s)) s WHERE a<>b',w) INTO wrong;
      IF wrong<>0 OR frame_calls()-calls NOT BETWEEN 2 AND 20 THEN
        RAISE EXCEPTION 'large partition %: % mismatches, % calls',w,wrong,frame_calls()-calls; END IF;
    END LOOP;
    calls := frame_calls();
    SELECT count(*) INTO wrong FROM (SELECT frame_size(y) OVER win a,count(*) OVER win b
      FROM numbers WHERE i<=3545 WINDOW win AS (ORDER BY date '2024-02-22'+(i/7)
      RANGE BETWEEN interval '2 days' PRECEDING AND interval '3 days' FOLLOWING EXCLUDE TIES)) s WHERE a<>b;
    IF wrong<>0 OR frame_calls()-calls NOT BETWEEN 2 AND 20 THEN
      RAISE EXCEPTION 'calendar RANGE: % mismatches, % calls',wrong,frame_calls()-calls; END IF;
    SELECT count(*) INTO wrong FROM (SELECT frame_size(y) OVER win a,count(*) OVER win b
      FROM numbers WHERE i<=3545 WINDOW win AS (ORDER BY (i::numeric / 7) DESC
      RANGE BETWEEN 1.25 PRECEDING AND 0.75 FOLLOWING)) s WHERE a<>b;
    IF wrong<>0 THEN RAISE EXCEPTION 'numeric RANGE: % mismatches',wrong; END IF;
    -- A future timestamp overflows interval addition, but LIMIT asks only for the first frame.
    SELECT frame_size(x) OVER (ORDER BY ts RANGE BETWEEN CURRENT ROW AND interval '1 month' FOLLOWING)
      INTO wrong FROM (VALUES (1,timestamp '2000-01-01'), (2,timestamp '294276-12-30')) t(x,ts) LIMIT 1;
    IF wrong<>1 THEN RAISE EXCEPTION 'speculative calendar frame'; END IF;
    -- One partition wider than a batch. Frames overlap chunk boundaries.
    calls := frame_calls();
    SELECT count(*) INTO wrong FROM (
      SELECT frame_size(y) OVER w a,count(*) OVER w b,vexec.count_distinct(y) OVER w d,array_agg(y) OVER w vals
      FROM numbers WHERE i<=3545 WINDOW w AS (ORDER BY i ROWS BETWEEN 13 PRECEDING AND 4 FOLLOWING EXCLUDE CURRENT ROW)) s
    WHERE a<>b OR d<>(SELECT count(DISTINCT v) FROM unnest(vals) v);
    IF wrong<>0 OR frame_calls()-calls NOT BETWEEN 2 AND 20 THEN RAISE EXCEPTION 'wrong multi-batch frame: % mismatches, % calls',wrong,frame_calls()-calls; END IF;
  END LOOP;
END $$;
SELECT i, vexec.array_agg_by(x COLLATE "C",priority) OVER
  (ORDER BY i ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) AS ordered_values
FROM (VALUES (1,'first',3),(2,'second',1),(3,NULL,2),(4,'fourth',NULL)) t(i,x,priority)
ORDER BY i;
RESET search_path;
DROP SCHEMA ordered_test CASCADE;
RESET max_parallel_workers_per_gather;
RESET client_min_messages;
RESET work_mem;
RESET vexec.batch_rows;
RESET vexec.mode;
