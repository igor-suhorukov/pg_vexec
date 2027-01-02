-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE SCHEMA vu_ordered_set;
SET search_path = vu_ordered_set, public;
CREATE FUNCTION collect_batch(s int[], xs int[]) RETURNS int[]
LANGUAGE SQL IMMUTABLE RETURN s || xs;
CREATE FUNCTION collect_step(s int[], x int) RETURNS int[]
LANGUAGE SQL IMMUTABLE RETURN vexec.batch_state(collect_batch(s,ARRAY[x]));
CREATE FUNCTION nth_value(s int[], n int) RETURNS int LANGUAGE SQL IMMUTABLE
RETURN (SELECT x FROM unnest(s) x ORDER BY x OFFSET greatest(n-1,0) LIMIT 1);
CREATE AGGREGATE nth(int ORDER BY int)
(SFUNC=collect_step,STYPE=int[],INITCOND='{}',FINALFUNC=nth_value);
CREATE FUNCTION rank_of(s int[], x int, dummy int) RETURNS bigint LANGUAGE SQL IMMUTABLE
RETURN 1+(SELECT count(*) FROM unnest(s) v WHERE v<x);
CREATE AGGREGATE hyp(int ORDER BY int)
(SFUNC=collect_step,STYPE=int[],INITCOND='{}',FINALFUNC=rank_of,FINALFUNC_EXTRA,HYPOTHETICAL);
CREATE TABLE readings AS SELECT i%5+1 k,i%19 x FROM generate_series(1,1100) i;
DO $$
DECLARE q text; p jsonb;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT k,nth(k) WITHIN GROUP(ORDER BY x) v FROM readings GROUP BY k',
    'SELECT hyp(7) WITHIN GROUP(ORDER BY x) FILTER(WHERE k<>2) v FROM readings',
    'SELECT nth(2) WITHIN GROUP(ORDER BY x) v FROM readings WHERE x<0'] LOOP
    PERFORM set_config('vexec.mode','off',true);
    EXECUTE 'CREATE TEMP TABLE os_ref AS '||q;
    PERFORM set_config('vexec.mode','force',true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    IF q NOT LIKE '%x<0%' AND coalesce((p->0->'Plan'->>'Batch SFUNC Calls')::int,0)=0
      THEN RAISE EXCEPTION 'missing WITHIN GROUP reducer: %',p; END IF;
    EXECUTE 'CREATE TEMP TABLE os_got AS '||q;
    IF EXISTS ((TABLE os_got EXCEPT ALL TABLE os_ref) UNION ALL (TABLE os_ref EXCEPT ALL TABLE os_got))
      THEN RAISE EXCEPTION 'wrong ordered-set result: %',q; END IF;
    DROP TABLE os_ref,os_got;
  END LOOP;
END $$;
DROP SCHEMA vu_ordered_set CASCADE;
