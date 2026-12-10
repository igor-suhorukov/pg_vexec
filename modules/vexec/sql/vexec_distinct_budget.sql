-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE distinct_budget AS SELECT i AS id,i%4 AS g,
  CASE WHEN i%97=0 THEN NULL ELSE i-131073 END AS x
  FROM generate_series(1,262144)i;
CREATE TABLE distinct_ends AS SELECT
  (CASE WHEN i%2=0 THEN -2147483648::bigint+i/2 ELSE 2147483647::bigint-i/2 END)::int AS x
  FROM generate_series(0,139999)i;
CREATE TABLE distinct_sparse AS SELECT i%64 AS x FROM generate_series(1,4096)i;
ANALYZE distinct_budget,distinct_ends,distinct_sparse;
-- Larger proved ranges are exact, including non-byte-aligned sizes and
-- ranges adjacent to both int4 endpoints. NULL is never a distinct value.
DO $$
DECLARE fmt text; q text; p jsonb;
BEGIN
  SET LOCAL work_mem='4MB';
  SET LOCAL hash_mem_multiplier=1;
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -32768 AND 32766',
      'SELECT count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -32768 AND 32767',
      'SELECT count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -32768 AND 32768',
      'SELECT count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -131072 AND 131071',
      'SELECT g,count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -131072 AND 131071 GROUP BY g',
      'SELECT count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -131072 AND 131071 AND id%7<>0',
      'SELECT count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -131072 AND 131071 AND false',
      'SELECT count(DISTINCT x) FROM distinct_ends WHERE x BETWEEN -2147483648 AND -2147413648',
      'SELECT count(DISTINCT x) FROM distinct_ends WHERE x BETWEEN 2147413647 AND 2147483647',
      'SELECT count(DISTINCT x) FROM distinct_budget WHERE x BETWEEN -2147483648 AND 2147483647'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE budget_ref AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'CREATE TEMP TABLE budget_got AS '||q;
      IF EXISTS ((TABLE budget_ref EXCEPT ALL TABLE budget_got) UNION ALL
                 (TABLE budget_got EXCEPT ALL TABLE budget_ref)) THEN
        RAISE EXCEPTION 'distinct budget mismatch in % for %',fmt,q;
      END IF;
      DROP TABLE budget_ref,budget_got;
    END LOOP;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM distinct_budget
             WHERE x BETWEEN -131072 AND 131071' INTO p;
    IF p::text NOT LIKE '%bounded integer distinct bitmap (32768 bytes)%' THEN
      RAISE EXCEPTION 'missing larger bitmap in %: %',fmt,p;
    END IF;
    EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM distinct_sparse
             WHERE x BETWEEN -500000 AND 499999' INTO p;
    IF p::text LIKE '%bounded integer distinct bitmap%' THEN
      RAISE EXCEPTION 'dense state selected for sparse values'; END IF;
    EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM distinct_budget
             WHERE x BETWEEN -131072 AND 131071 OR g=0' INTO p;
    IF p::text LIKE '%bounded integer distinct bitmap%' THEN
      RAISE EXCEPTION 'disjunctive predicate proved a range'; END IF;
  END LOOP;
END $$;
-- A budget too small for the state, or for all groups, retains the hash
-- alternative. The estimates choose a layout; bounds still come from SQL.
DO $$
DECLARE p jsonb; expected bigint; actual bigint;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL work_mem='64kB';
  SET LOCAL hash_mem_multiplier=1;
  SET LOCAL vexec.mode=off;
  SELECT count(DISTINCT x) INTO expected FROM distinct_budget WHERE x BETWEEN -500000 AND 499999;
  SET LOCAL vexec.mode=force;
  SELECT count(DISTINCT x) INTO actual FROM distinct_budget WHERE x BETWEEN -500000 AND 499999;
  IF actual IS DISTINCT FROM expected THEN RAISE EXCEPTION 'small budget changed answer'; END IF;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM distinct_budget
           WHERE x BETWEEN -500000 AND 499999' INTO p;
  IF p::text LIKE '%bounded integer distinct bitmap%' THEN
    RAISE EXCEPTION 'bitmap exceeds plain budget'; END IF;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT g,count(DISTINCT x) FROM distinct_budget
           WHERE x BETWEEN -131072 AND 131071 GROUP BY g' INTO p;
  IF p::text LIKE '%bounded integer distinct bitmap%' THEN
    RAISE EXCEPTION 'bitmaps exceed grouped budget'; END IF;
END $$;
-- The private partial states have identical bounds in each participant and
-- union overlapping values. Generic plans and rescans retain their inputs.
DO $$
DECLARE p jsonb; answer bigint; expected bigint;
BEGIN
  SET LOCAL vexec.mode=off;
  SELECT count(DISTINCT x) INTO expected FROM distinct_budget WHERE x BETWEEN -131072 AND 131071;
  SET LOCAL vexec.mode=force;
  SET LOCAL work_mem='4MB';
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  SET LOCAL min_parallel_table_scan_size=0;
  SET LOCAL max_parallel_workers_per_gather=2;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM distinct_budget
           WHERE x BETWEEN -131072 AND 131071' INTO p;
  IF p::text NOT LIKE '%Gather%' OR regexp_count(p::text,'bounded integer distinct bitmap')<>2 THEN
    RAISE EXCEPTION 'missing partial/final larger bitmaps: %',p; END IF;
  SELECT count(DISTINCT x) INTO answer FROM distinct_budget WHERE x BETWEEN -131072 AND 131071;
  IF answer IS DISTINCT FROM expected THEN RAISE EXCEPTION 'partial bitmap union differs'; END IF;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'PREPARE budget_param(int) AS SELECT count(DISTINCT x) FROM distinct_budget
           WHERE x BETWEEN -131072 AND 131071 AND id>$1';
  EXECUTE 'EXECUTE budget_param(0)' INTO answer;
  IF answer IS DISTINCT FROM expected THEN RAISE EXCEPTION 'first generic execution differs'; END IF;
  EXECUTE 'EXECUTE budget_param(262144)' INTO answer;
  IF answer<>0 THEN RAISE EXCEPTION 'generic parameter not refreshed'; END IF;
  EXECUTE 'DEALLOCATE budget_param';
END $$;
DROP TABLE distinct_budget,distinct_ends,distinct_sparse;
RESET vexec.mode;
