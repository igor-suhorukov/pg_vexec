-- SPDX-License-Identifier: Apache-2.0
-- A stable bound can raise, but is independent of every scanned row.
CREATE TEMP TABLE iv_input(i int);
INSERT INTO iv_input SELECT generate_series(1,8);
CREATE TEMP TABLE iv_many AS SELECT generate_series(1,5000) AS i;
CREATE TEMP TABLE iv_empty(i int);
CREATE FUNCTION pg_temp.iv_bound(n int) RETURNS int LANGUAGE plpgsql STABLE AS $$
BEGIN
  IF n < 0 THEN RAISE EXCEPTION 'unvisited invariant' USING ERRCODE='22023'; END IF;
  RETURN n;
END $$;
CREATE FUNCTION pg_temp.iv_text(t text) RETURNS text LANGUAGE plpgsql STABLE AS $$
BEGIN RETURN t; END $$;
DO $$
DECLARE mode text; p jsonb; answer bigint;
BEGIN
  FOREACH mode IN ARRAY ARRAY['off','auto','force'] LOOP
    PERFORM set_config('vexec.mode',mode,true);
    EXECUTE 'EXPLAIN (FORMAT JSON) SELECT i FROM iv_input WHERE i>pg_temp.iv_bound(2)' INTO p;
    IF (p::text LIKE '%InitPlan%') <> (mode<>'off') THEN
      RAISE EXCEPTION 'incorrect invariant plan in %: %', mode,p;
    END IF;
    EXECUTE 'SELECT sum(i) FROM iv_input WHERE i>pg_temp.iv_bound(2)' INTO answer;
    IF answer<>33 THEN RAISE EXCEPTION 'wrong invariant bound in %',mode; END IF;
    EXECUTE 'SELECT sum(length(pg_temp.iv_text(repeat(''z'',10000)) || left(i::text,1))) FROM iv_many' INTO answer;
    IF answer<>50005000 THEN RAISE EXCEPTION 'invariant text lifetime in %',mode; END IF;
  END LOOP;
END $$;

-- InitPlans stay lazy: neither an empty input nor an unvisited CASE arm,
-- LIMIT or conjunct may evaluate the raising expression.
SET vexec.mode=force;
SELECT pg_temp.iv_bound(-1) FROM iv_input WHERE false;
SELECT pg_temp.iv_bound(-1) FROM iv_empty;
SELECT i FROM iv_empty WHERE i>pg_temp.iv_bound(-1);
SELECT pg_temp.iv_bound(-1) FROM iv_input LIMIT 0;
SELECT CASE WHEN i>0 THEN i ELSE pg_temp.iv_bound(-1) END AS guarded
FROM iv_input WHERE i<3 ORDER BY i;
DO $$
BEGIN
  BEGIN
    PERFORM i FROM iv_input WHERE i>pg_temp.iv_bound(-1);
    RAISE EXCEPTION 'a reached invariant did not raise';
  EXCEPTION WHEN invalid_parameter_value THEN
    IF SQLERRM<>'unvisited invariant' THEN RAISE; END IF;
  END;
END $$;

-- Lowering a qual's cost must not reorder it ahead of a more expensive
-- false guard. Leave conjunctive filters in core's original cost order.
CREATE FUNCTION pg_temp.iv_false(n int) RETURNS boolean LANGUAGE plpgsql STABLE COST 5000 AS $$
BEGIN RETURN false; END $$;
CREATE FUNCTION pg_temp.iv_compare(a int,b int) RETURNS boolean LANGUAGE plpgsql STABLE COST 1000 AS $$
BEGIN RETURN a>b; END $$;
ALTER FUNCTION pg_temp.iv_bound(int) COST 100000;
DO $$
DECLARE mode text; n bigint;
BEGIN
  FOREACH mode IN ARRAY ARRAY['off','auto','force'] LOOP
    PERFORM set_config('vexec.mode',mode,true);
    EXECUTE 'SELECT count(*) FROM iv_input WHERE pg_temp.iv_false(i)
      AND pg_temp.iv_compare(i,pg_temp.iv_bound(-1))' INTO n;
    IF n<>0 THEN RAISE EXCEPTION 'incorrect guarded filter in %',mode; END IF;
  END LOOP;
END $$;

-- External parameters are execution-local, even with a cached generic plan.
SET plan_cache_mode=force_generic_plan;
PREPARE iv_prepared(int) AS
SELECT sum(i) FROM iv_input WHERE i<=pg_temp.iv_bound($1);
EXECUTE iv_prepared(2);
EXECUTE iv_prepared(4);
DEALLOCATE iv_prepared;
RESET plan_cache_mode;

-- A stable operator over external parameters is invariant even when it is
-- an aggregate argument. The simple-aggregate planning gate must retain its
-- InitPlan, and a cached plan must read each execution's parameter value.
DO $$
DECLARE mode text; p jsonb; answer timestamptz[];
BEGIN
  SET LOCAL plan_cache_mode=force_generic_plan;
  FOREACH mode IN ARRAY ARRAY['off','auto','force'] LOOP
    PERFORM set_config('vexec.mode',mode,true);
    EXECUTE 'PREPARE iv_clock(timestamptz) AS
      SELECT array_agg($1+interval ''1 day'') FROM iv_input';
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE iv_clock(''2020-01-01 00:00+00'')' INTO p;
    IF (p::text LIKE '%InitPlan%') <> (mode<>'off') THEN
      RAISE EXCEPTION 'incorrect parameter invariant plan in %: %',mode,p;
    END IF;
    EXECUTE 'EXECUTE iv_clock(''2020-01-01 00:00+00'')' INTO answer;
    IF answer IS DISTINCT FROM array_fill('2020-01-02 00:00+00'::timestamptz,ARRAY[8]) THEN
      RAISE EXCEPTION 'wrong first invariant parameter in %',mode;
    END IF;
    EXECUTE 'EXECUTE iv_clock(''2020-02-01 00:00+00'')' INTO answer;
    IF answer IS DISTINCT FROM array_fill('2020-02-02 00:00+00'::timestamptz,ARRAY[8]) THEN
      RAISE EXCEPTION 'stale invariant parameter in %',mode;
    END IF;
    EXECUTE 'DEALLOCATE iv_clock';
  END LOOP;
END $$;

-- Outer Vars remain correlated. A volatile sibling can change session state
-- read by a STABLE call, and a security barrier keeps its evaluation scope.
SELECT a.i,(SELECT pg_temp.iv_bound(a.i)) AS correlated
FROM iv_input a WHERE a.i<3 ORDER BY a.i;
CREATE TEMP VIEW iv_barrier WITH (security_barrier=true) AS SELECT * FROM iv_input WHERE i>0;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT i FROM iv_input
    WHERE i>pg_temp.iv_bound(2) AND random()>=0' INTO p;
  IF p::text LIKE '%InitPlan%' THEN RAISE EXCEPTION 'hoisted across a volatile sibling'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT i FROM iv_barrier WHERE i>pg_temp.iv_bound(2)' INTO p;
  IF p::text LIKE '%InitPlan%' THEN RAISE EXCEPTION 'hoisted across a security barrier'; END IF;
END $$;
DROP VIEW iv_barrier;
DROP TABLE iv_many,iv_empty;
DROP TABLE iv_input;
RESET vexec.mode;
