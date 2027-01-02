-- SPDX-License-Identifier: Apache-2.0
-- Fused decimal integer patterns preserve integer output and LIKE semantics.
CREATE TABLE prefix_input AS
SELECT n AS i8, CASE WHEN n BETWEEN -2147483648 AND 2147483647 THEN n::int END i4,
 CASE WHEN n BETWEEN -32768 AND 32767 THEN n::smallint END i2
FROM (SELECT generate_series(-2048::bigint,2048) n UNION ALL
 SELECT * FROM (VALUES (NULL::bigint),(-32768), (32767),(-2147483648),(2147483647),
 ('-9223372036854775808'::bigint),('9223372036854775807'::bigint),(100000),(1000000),(1000009)) v) t;
-- Exercise both sides of the boundaries between binary buckets.
INSERT INTO prefix_input(i8)
SELECT DISTINCT x FROM (
  SELECT sign*(1::bigint << bit)+delta AS x
  FROM generate_series(11,62) bit, (VALUES (-1),(1)) s(sign), generate_series(-1,1) delta
) t WHERE NOT EXISTS (SELECT 1 FROM prefix_input WHERE i8=x);
ANALYZE prefix_input;
CREATE FUNCTION prefix_answer(q text,m text,f text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  PERFORM set_config('vexec.mode',m,true);
  PERFORM set_config('vexec.batch_format',f,true);
  BEGIN
    EXECUTE format('SELECT md5(coalesce(string_agg(x::text,'','' ORDER BY x::text COLLATE "C"),'''')) FROM (%s) x',q) INTO r;
  EXCEPTION WHEN OTHERS THEN r := SQLSTATE||': '||SQLERRM; END;
  RETURN r;
END $$;
DO $$
DECLARE pattern text; op text; q text; ref text; f text; p jsonb; col text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH pattern IN ARRAY ARRAY['0%','00%','-0%','1%','10%','100000%','-1%','2%','-4%','8%','9%','-92%',
    '0','00','-0','-','+1','01','10','-17','32767','-32768','2147483648','-2147483648',
    '9223372036854775807','9223372036854775808','-9223372036854775808','18446744073709551616',
    '%0%','%00%','%01%','%007%','%7%','%17%','%9223372036854775808%','%_1%','%1%2%','%%',
    '%0','%00','%007','%7','%17','%32768','%2147483648','%9223372036854775808',
    '%00000000000000000007','%_0','%+7','%-7','%7x',
    '32768%','-32768%','2147483648%','-2147483648%',
    '9223372036854775807%','9223372036854775808%','-9223372036854775808%',
    '9999999999999999999999999999999999999%','12_3%','%10%','1%%','+1%','',NULL] LOOP
    FOREACH op IN ARRAY ARRAY['LIKE','NOT LIKE'] LOOP
      q := format('SELECT i8,i2::text COLLATE "C" %s %L,i4::text COLLATE "C" %s %L,i8::text COLLATE "C" %s %L FROM prefix_input',op,pattern,op,pattern,op,pattern);
      ref := prefix_answer(q,'off','postgres');
      FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
        IF ref IS DISTINCT FROM prefix_answer(q,'force',f) THEN
          RAISE EXCEPTION 'integer LIKE mismatch for % in %',q,f;
        END IF;
      END LOOP;
      -- The same matcher now filters heap tuples before later attributes.
      FOREACH col IN ARRAY ARRAY['i2','i4','i8'] LOOP
        q := format('SELECT i8 FROM prefix_input WHERE %I::text COLLATE "C" %s %L',col,op,pattern);
        ref := prefix_answer(q,'off','postgres');
        FOREACH f IN ARRAY ARRAY['postgres','arrow'] LOOP
          IF ref IS DISTINCT FROM prefix_answer(q,'force',f) THEN
            RAISE EXCEPTION 'heap integer LIKE mismatch: %, %',q,f;
          END IF;
        END LOOP;
      END LOOP;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT i8::text COLLATE "C" LIKE ''100000%'' FROM prefix_input' INTO p;
  IF (p->0->'Plan'->>'Kernel Steps')::int IS DISTINCT FROM 1 OR
     p::text LIKE '%Row-by-Row Targets%' THEN
    RAISE EXCEPTION 'prefix was not fused: %',p;
  END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT i8 FROM prefix_input WHERE i8::text COLLATE "C" LIKE ''100000%''' INTO p;
  IF p->0->'Plan'->>'Prefilter' IS DISTINCT FROM '1 of 1 quals' OR
     (p->0->'Plan'->>'Rows Prefiltered')::int<4000 THEN
    RAISE EXCEPTION 'integer prefix did not reach heap: %',p;
  END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT i8 FROM prefix_input WHERE i8::text COLLATE "C" LIKE ''%007''' INTO p;
  IF p->0->'Plan'->>'Prefilter' IS DISTINCT FROM '1 of 1 quals' OR
     (p->0->'Plan'->>'Rows Prefiltered')::int<4000 THEN
    RAISE EXCEPTION 'integer suffix did not reach heap: %',p;
  END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT i8 FROM prefix_input WHERE i8::text COLLATE "C" LIKE ''%007%''' INTO p;
  IF p->0->'Plan'->>'Prefilter' IS DISTINCT FROM '1 of 1 quals' OR
     (p->0->'Plan'->>'Rows Prefiltered')::int<4000 THEN
    RAISE EXCEPTION 'integer substring did not reach heap: %',p;
  END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT i8 FROM prefix_input WHERE i8::text COLLATE "C" LIKE ''-9223372036854775808''' INTO p;
  IF p->0->'Plan'->>'Prefilter' IS DISTINCT FROM '1 of 1 quals' OR
     (p->0->'Plan'->>'Actual Rows')::numeric IS DISTINCT FROM 1 THEN
    RAISE EXCEPTION 'exact integer did not reach heap: %',p;
  END IF;
  -- Overflowing integer arguments and unvisited CASE arms keep ordered redo.
  q := 'SELECT CASE WHEN i8<>''9223372036854775807''::bigint THEN (i8+1)::text LIKE ''1%'' END FROM prefix_input';
  IF prefix_answer(q,'off','postgres') IS DISTINCT FROM prefix_answer(q,'force','arrow') THEN
    RAISE EXCEPTION 'prefix CASE/redo mismatch';
  END IF;
  q := 'SELECT (i8+1)::text LIKE ''1%'' FROM prefix_input';
  IF prefix_answer(q,'off','postgres') IS DISTINCT FROM prefix_answer(q,'force','arrow') THEN
    RAISE EXCEPTION 'prefix error mismatch';
  END IF;
END $$;
-- A nonliteral pattern is evaluated by the original expression on each run.
SET vexec.mode=force;
SET plan_cache_mode=force_generic_plan;
PREPARE prefix_param(text) AS SELECT count(*) FROM prefix_input WHERE i8::text LIKE $1;
EXECUTE prefix_param('100000%');
EXECUTE prefix_param('-9223372036854775808%');
EXECUTE prefix_param(NULL);
DEALLOCATE prefix_param;
RESET plan_cache_mode;
RESET vexec.mode;
-- A canonical exact spelling can probe a unique key in auto mode.
CREATE UNIQUE INDEX ON prefix_input(i2);
CREATE UNIQUE INDEX ON prefix_input(i4);
CREATE UNIQUE INDEX ON prefix_input(i8);
DO $$
DECLARE col text; pattern text; p jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  SET LOCAL vexec.min_rows=1;
  FOR col,pattern IN VALUES ('i2','-32768'),('i4','-2147483648'),
       ('i8','-9223372036854775808'),('i8','9223372036854775807'),('i4','0') LOOP
    EXECUTE format('EXPLAIN (ANALYZE,TIMING OFF,FORMAT JSON) SELECT * FROM prefix_input WHERE %I::text COLLATE "C" LIKE %L',col,pattern) INTO p;
    p := p->0->'Plan';
    IF p->>'Node Type' IS DISTINCT FROM 'Index Scan' OR NOT (p ? 'Index Cond' AND p ? 'Filter')
       OR (p->>'Actual Rows')::numeric IS DISTINCT FROM 1 THEN
      RAISE EXCEPTION 'missing exact integer probe or recheck: %',p;
    END IF;
  END LOOP;
  FOREACH pattern IN ARRAY ARRAY['-0','007','%7','7%','0%','9223372036854775808'] LOOP
    EXECUTE format('EXPLAIN (FORMAT JSON) SELECT * FROM prefix_input WHERE i8::text COLLATE "C" LIKE %L',pattern) INTO p;
    IF p::text LIKE '%Index Cond%' THEN
      RAISE EXCEPTION 'unexpected integer probe for %: %',pattern,p;
    END IF;
  END LOOP;
END $$;
DROP FUNCTION prefix_answer(text,text,text);
DROP TABLE prefix_input;
