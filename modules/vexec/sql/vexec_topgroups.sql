-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
SET vexec.mode=off;
CREATE TABLE tg_input WITH (parallel_workers=3) AS
 SELECT i, k, CASE WHEN k IS NOT NULL THEN 'key-' || k END AS t
 FROM (SELECT i, CASE WHEN i%37=0 THEN NULL WHEN i%8<2 THEN i%80 ELSE i END AS k
       FROM generate_series(1,500000) i) s;
ALTER TABLE tg_input ALTER i SET (n_distinct=30000), ALTER k SET (n_distinct=30000), ALTER t SET (n_distinct=30000);
ANALYZE tg_input;
SET cpu_operator_cost=0.25;
SET max_parallel_workers_per_gather=3;
SET min_parallel_table_scan_size=0;
SET parallel_setup_cost=0;
SET parallel_tuple_cost=0;
SET work_mem='64MB';
SET vexec.enable_count_pruning=on;
DO $$
DECLARE q text; key text; budget text; plan json; r record; ref text[]; got text[];
BEGIN
  FOREACH key IN ARRAY ARRAY['k','t'] LOOP
    q := format('SELECT %1$I,count(*) AS n FROM tg_input GROUP BY %1$I ORDER BY n DESC,%1$I LIMIT 10', key);
    SET LOCAL vexec.mode=off;
    ref := '{}';
    FOR r IN EXECUTE q LOOP ref := array_append(ref,r::text); END LOOP;
    SET LOCAL vexec.mode=force;
    FOREACH budget IN ARRAY ARRAY['64MB','768kB'] LOOP
      PERFORM set_config('vexec.repartition_shared_memory',budget,true);
      EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) ' || q INTO plan;
      IF budget='64MB' AND (plan::text !~ '"Partial Groups Pruned": [1-9]' OR
          plan::text !~ '"Packed Bytes Pruned": [1-9]' OR
          (key='t' AND plan::text !~ '"Text Groups Never Packed": [1-9]')) THEN
        RAISE EXCEPTION 'no pruning for % %',key,plan;
      ELSIF budget='768kB' AND plan::text NOT LIKE '%staging memory exhausted%' THEN
        RAISE EXCEPTION 'expected fallback for %',key;
      END IF;
      got := '{}';
      FOR r IN EXECUTE q LOOP got := array_append(got,r::text); END LOOP;
      IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION '% versus %',got,ref; END IF;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.repartition_shared_memory='64MB';
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) SELECT i,count(*) FROM tg_input GROUP BY i ORDER BY 2 DESC LIMIT 5' INTO plan;
  IF plan::text NOT LIKE '%"Count High Cardinality Bypass": true%' THEN RAISE EXCEPTION 'expected unique bypass'; END IF;
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) SELECT t,count(*) FROM tg_input GROUP BY t ORDER BY 2 LIMIT 5' INTO plan;
  IF plan::text LIKE '%Count Lower Bound%' THEN RAISE EXCEPTION 'ascending order'; END IF;
END $$;
SET vexec.enable_shared_count=on;
SET vexec.mode=force;
DO $$
DECLARE plan json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON) CREATE TEMP TABLE tg_counts AS SELECT k,count(*) AS n FROM tg_input GROUP BY k' INTO plan;
  IF plan::text NOT LIKE '%Shared Count Rows%' THEN RAISE EXCEPTION 'expected shared counters'; END IF;
  SET LOCAL vexec.mode=off;
  IF EXISTS (WITH ref AS (SELECT k,count(*) FROM tg_input GROUP BY k)
             (TABLE ref EXCEPT ALL TABLE tg_counts) UNION ALL (TABLE tg_counts EXCEPT ALL TABLE ref))
    THEN RAISE EXCEPTION 'shared counters differ'; END IF;
END $$;
-- Approximate summaries and parallel serialization. The hot keys recur
-- more often than all possible cancellations of their counters.
SET vexec.mode=off;
DO $$
DECLARE x text[]; y text[]; z bytea;
BEGIN
  SELECT vexec.approx_top_k(t,2) INTO x FROM (VALUES ('b'),('a'),('a'),('c'),(NULL)) s(t);
  IF x IS DISTINCT FROM ARRAY['a','b'] THEN RAISE EXCEPTION 'ties %',x; END IF;
  SELECT vexec.merge_frequent_items(summary) INTO z
    FROM (SELECT vexec.frequent_items(CASE WHEN k<80 THEN 'key-' || (k/2) ELSE t END,10) summary FROM tg_input GROUP BY i%7) s;
  SELECT vexec.approx_top_k(CASE WHEN k<80 THEN 'key-' || (k/2) ELSE t END,10), vexec.frequent_top_k(z) INTO x,y FROM tg_input;
  IF cardinality(x) IS DISTINCT FROM 10 OR cardinality(y) IS DISTINCT FROM 10
     OR EXISTS (SELECT FROM generate_series(0,36,4) i
                WHERE NOT ('key-' || i = ANY(x) AND 'key-' || i = ANY(y)))
    THEN RAISE EXCEPTION 'lost heavy keys % %',x,y; END IF;
  IF (SELECT vexec.approx_top_k(NULL::text,2)) IS DISTINCT FROM '{}'::text[] OR
     (SELECT vexec.approx_top_k(t,2) FROM tg_input WHERE false) IS NOT NULL
    THEN RAISE EXCEPTION 'empty inputs'; END IF;
  BEGIN
    PERFORM vexec.approx_top_k('x',0);
    RAISE EXCEPTION 'accepted zero k';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM vexec.approx_top_k('x',i) FROM generate_series(1,2) i;
    RAISE EXCEPTION 'accepted changing k';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM vexec.frequent_top_k(set_byte(z,0,0));
    RAISE EXCEPTION 'accepted invalid header';
  EXCEPTION WHEN invalid_binary_representation THEN NULL; END;
  BEGIN
    PERFORM vexec.merge_frequent_items(s) FROM (VALUES (z),(set_byte(z,11,3))) q(s);
    RAISE EXCEPTION 'accepted mismatched k';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
DROP TABLE tg_counts, tg_input;
