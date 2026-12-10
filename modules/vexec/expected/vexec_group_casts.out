-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE cast_groups AS SELECT i AS id,
  NULLIF(i%31-15,3)::smallint AS s,NULLIF(i%31-15,3) AS a,
  CASE WHEN i%11=0 THEN NULL WHEN i%2=0 THEN '-9223372036854775808'::bigint+i
       ELSE 9223372036854775807::bigint-i END AS b
  FROM generate_series(1,16385)i;
ANALYZE cast_groups;
-- Compare both multiset values and text ORDER BY/LIMIT boundaries. A
-- numeric order cannot replace the string order of negative/unequal lengths.
DO $$
DECLARE fmt text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT s::text AS k,sum(id),count(*) FROM cast_groups GROUP BY 1',
      'SELECT a::text AS k,sum(id),count(*) FROM cast_groups GROUP BY 1 ORDER BY k LIMIT 9',
      'SELECT a::text AS k,sum(id) FROM cast_groups GROUP BY 1 ORDER BY k DESC NULLS FIRST LIMIT 5',
      'SELECT b::text AS k,count(*) FROM cast_groups GROUP BY 1',
      'SELECT a::text AS k,sum(id) FROM cast_groups GROUP BY 1 HAVING a::text LIKE ''-1%'' ORDER BY k',
      'SELECT s::text AS k,b::text AS j,count(*) FROM cast_groups GROUP BY 1,2 ORDER BY k,j LIMIT 10',
      'SELECT a::text COLLATE "C" AS k,sum(id) FROM cast_groups GROUP BY 1 ORDER BY k',
      'SELECT DISTINCT a::text AS k FROM cast_groups GROUP BY 1 ORDER BY k',
      'SELECT a::text AS k,length(a::text),sum(id) FROM cast_groups GROUP BY 1',
      'SELECT a::text AS k,sum(id),rank() OVER (ORDER BY a::text) FROM cast_groups GROUP BY 1',
      'SELECT a::text AS k,sum(id) AS total,sum(length(a::text)) AS lengths FROM cast_groups GROUP BY 1',
      'SELECT a::text AS k,sum(id) FROM cast_groups WHERE a IS NULL GROUP BY 1',
      'SELECT a::text AS k,sum(id) FROM cast_groups WHERE false GROUP BY 1',
      'SELECT a::text AS k,GROUPING(a::text),sum(id) FROM cast_groups GROUP BY 1',
      'SELECT a::text AS k,sum(id) FROM cast_groups GROUP BY GROUPING SETS ((a::text),())',
      'SELECT count(*) FROM (SELECT a::text AS k FROM cast_groups GROUP BY 1) q'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE cast_ref AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'CREATE TEMP TABLE cast_got AS '||q;
      IF EXISTS ((TABLE cast_ref EXCEPT ALL TABLE cast_got) UNION ALL
                 (TABLE cast_got EXCEPT ALL TABLE cast_ref)) THEN
        RAISE EXCEPTION 'deferred group cast mismatch in % for %',fmt,q;
      END IF;
      DROP TABLE cast_ref,cast_got;
    END LOOP;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT a::text AS k,sum(id)
             FROM cast_groups GROUP BY 1' INTO p;
    IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' OR
       (p#>'{0,Plan,Group Key}')::text LIKE '%::text%' OR
       p#>>'{0,Plan,Input}' IS DISTINCT FROM 'batches' THEN
      RAISE EXCEPTION 'integer group key not used in %: %',fmt,p;
    END IF;
    SET LOCAL vexec.enable_agg=off;
    EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT a::text AS k,sum(id) FROM cast_groups GROUP BY 1' INTO p;
    IF (p#>'{0,Plan,Group Key}')::text NOT LIKE '%::text%' THEN
      RAISE EXCEPTION 'disabled aggregation still changed keys: %',p; END IF;
    SET LOCAL vexec.enable_agg=on;
  END LOOP;
END $$;
-- Nondeterministic collation equality need not preserve the sign of an
-- integer's text (punctuation can be ignorable). Retain text grouping.
DO $$
DECLARE p jsonb;
BEGIN
  IF EXISTS (SELECT FROM pg_collation WHERE collprovider='i') THEN
    EXECUTE 'CREATE COLLATION pg_temp.cast_nondet (provider=icu,locale=''und-u-ka-shifted'',deterministic=false)';
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE cast_coll_ref AS SELECT a::text COLLATE pg_temp.cast_nondet AS k,
             sum(id) AS total FROM cast_groups GROUP BY 1';
    SET LOCAL vexec.mode=force;
    EXECUTE 'CREATE TEMP TABLE cast_coll_got AS SELECT a::text COLLATE pg_temp.cast_nondet AS k,
             sum(id) AS total FROM cast_groups GROUP BY 1';
    IF EXISTS ((TABLE cast_coll_ref EXCEPT ALL TABLE cast_coll_got) UNION ALL
               (TABLE cast_coll_got EXCEPT ALL TABLE cast_coll_ref)) THEN
      RAISE EXCEPTION 'nondeterministic group equality changed'; END IF;
    EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT a::text COLLATE pg_temp.cast_nondet AS k,
             sum(id) FROM cast_groups GROUP BY 1' INTO p;
    IF (p#>'{0,Plan,Group Key}')::text NOT LIKE '%::text%' THEN
      RAISE EXCEPTION 'nondeterministic key was replaced'; END IF;
    DROP TABLE cast_coll_ref,cast_coll_got;
    EXECUTE 'DROP COLLATION pg_temp.cast_nondet';
  END IF;
END $$;
-- A generic plan retains parameter semantics across executions. The source
-- expression stays below grouping and its original overflow error survives.
DO $$
DECLARE answer text; expected text; actual text; mode text; param int; r record; got text[];
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL plan_cache_mode=force_generic_plan;
  SET LOCAL vexec.mode=force;
  EXECUTE 'PREPARE cast_param(int) AS SELECT (a+$1)::text AS k,sum(id)
           FROM cast_groups GROUP BY 1 ORDER BY k LIMIT 3';
  FOREACH param IN ARRAY ARRAY[7,-2] LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE format('SELECT array_agg(q::text)::text FROM
      (SELECT (a+%L::int)::text AS k,sum(id) FROM cast_groups GROUP BY 1 ORDER BY k LIMIT 3) q',param)
      INTO expected;
    SET LOCAL vexec.mode=force;
    got:=ARRAY[]::text[];
    FOR r IN EXECUTE format('EXECUTE cast_param(%L)',param) LOOP
      got:=array_append(got,r::text);
    END LOOP;
    answer:=got::text;
    IF answer IS DISTINCT FROM expected THEN RAISE EXCEPTION 'cast parameter differs'; END IF;
  END LOOP;
  EXECUTE 'DEALLOCATE cast_param';
  FOREACH mode IN ARRAY ARRAY['off','force'] LOOP
    PERFORM set_config('vexec.mode',mode,true);
    BEGIN
      actual:=NULL;
      FOR r IN EXECUTE 'SELECT (a+2147483647)::text,sum(id) FROM cast_groups GROUP BY 1' LOOP
        actual:=coalesce(actual,'')||r::text;
      END LOOP;
    EXCEPTION WHEN OTHERS THEN actual := SQLSTATE||':'||SQLERRM;
    END;
    IF mode='off' THEN expected:=actual;
    ELSIF actual IS DISTINCT FROM expected THEN RAISE EXCEPTION 'cast input error changed'; END IF;
  END LOOP;
END $$;
-- Builtin IO with per-function settings retains its ordinary evaluation.
BEGIN;
ALTER FUNCTION pg_catalog.int4out(integer) SET search_path=pg_catalog;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT a::text AS k,sum(id) FROM cast_groups GROUP BY 1' INTO p;
  IF (p#>'{0,Plan,Group Key}')::text NOT LIKE '%::text%' THEN
    RAISE EXCEPTION 'IO settings were bypassed'; END IF;
END $$;
ROLLBACK;
-- Missing IO privileges do not become a way to obtain a typed-key plan.
BEGIN;
CREATE ROLE vexec_cast_guard;
GRANT SELECT ON cast_groups TO vexec_cast_guard;
REVOKE EXECUTE ON FUNCTION pg_catalog.int4out(integer) FROM PUBLIC;
SET LOCAL ROLE vexec_cast_guard;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT a::text AS k,sum(id) FROM cast_groups GROUP BY 1' INTO p;
  IF (p#>'{0,Plan,Group Key}')::text NOT LIKE '%::text%' THEN
    RAISE EXCEPTION 'missing IO privilege was bypassed'; END IF;
END $$;
ROLLBACK;
DROP TABLE cast_groups;
RESET vexec.mode;
