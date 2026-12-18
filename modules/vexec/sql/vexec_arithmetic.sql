-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TEMP TABLE arith_input AS
SELECT i AS id,
       NULLIF(i%29-14,3)::smallint a2, NULLIF(i%29-14,3)::integer a4,
       NULLIF(i%29-14,3)::bigint a8,
       NULLIF(i%29-14,3)::real/8 f4, NULLIF(i%29-14,3)::float8/8 f8,
       (i%7+1)::smallint b2, (i%7+1)::integer b4, (i%7+1)::bigint b8,
       (i%7+1)::real g4, (i%7+1)::float8 g8
FROM generate_series(1,4097) i;
ANALYZE arith_input;
-- Exercise every integer width pair, both float widths, casts, unary
-- operations and a constant on either side. Compare float wire bytes too:
-- ordinary SQL equality would hide a changed sign of zero.
DO $$
DECLARE
  a record; b record; op text; pattern int; expression text; q text;
  queries text[] := ARRAY[]::text[]; fmt text; typ text; send text; bad boolean;
BEGIN
  FOR a IN SELECT * FROM (VALUES ('a2','smallint'),('a4','integer'),('a8','bigint'),
                                ('f4','real'),('f8','double precision')) t(col,typ)
  LOOP
    FOR b IN SELECT * FROM (VALUES ('b2','smallint'),('b4','integer'),('b8','bigint'),
                                  ('g4','real'),('g8','double precision')) t(col,typ)
    LOOP
      queries := array_append(queries,format('SELECT id,%s::%s AS v FROM arith_input',a.col,b.typ));
      IF (a.col LIKE 'a%') <> (b.col LIKE 'b%') THEN CONTINUE; END IF;
      FOREACH op IN ARRAY ARRAY['+','-','*','/','%'] LOOP
        IF op='%' AND a.col LIKE 'f%' THEN CONTINUE; END IF;
        FOR pattern IN 0..2 LOOP
          expression := format('(%s %s %s)',
            CASE WHEN pattern=1 THEN '3::'||a.typ ELSE a.col END,op,
            CASE WHEN pattern=2 THEN '3::'||b.typ ELSE b.col END);
          queries := array_append(queries,'SELECT id,'||expression||' AS v FROM arith_input');
        END LOOP;
      END LOOP;
    END LOOP;
    queries := array_append(queries,format('SELECT id,-%s AS v FROM arith_input',a.col));
    IF a.col LIKE 'a%' THEN
      queries := array_append(queries,format('SELECT id,abs(%s) AS v FROM arith_input',a.col));
    END IF;
  END LOOP;
  -- Positive and negative powers of two, including exact negative multiples.
  FOREACH q IN ARRAY ARRAY[
    'SELECT id,a2%(-4)::int2 AS v FROM arith_input',
    'SELECT id,a4%8 AS v FROM arith_input',
    'SELECT id,a8%(-8)::int8 AS v FROM arith_input',
    'SELECT id,a2/(-4)::int2 AS v FROM arith_input',
    'SELECT id,a4/8 AS v FROM arith_input',
    'SELECT id,a8/(-8)::int8 AS v FROM arith_input'
  ] LOOP
    queries := array_append(queries,q);
  END LOOP;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    PERFORM set_config('vexec.batch_rows',CASE WHEN fmt='postgres' THEN '1024' ELSE '4096' END,true);
    FOREACH q IN ARRAY queries LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE arith_expected AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'CREATE TEMP TABLE arith_actual AS '||q;
      SET LOCAL vexec.mode=off;
      SELECT pg_typeof(v)::text INTO typ FROM arith_expected LIMIT 1;
      send := CASE typ WHEN 'smallint' THEN 'int2send' WHEN 'integer' THEN 'int4send'
                      WHEN 'bigint' THEN 'int8send' WHEN 'real' THEN 'float4send'
                      WHEN 'double precision' THEN 'float8send' END;
      EXECUTE format('SELECT EXISTS(
        (SELECT id,%1$s(v) FROM arith_expected EXCEPT ALL SELECT id,%1$s(v) FROM arith_actual)
        UNION ALL
        (SELECT id,%1$s(v) FROM arith_actual EXCEPT ALL SELECT id,%1$s(v) FROM arith_expected))',send)
        INTO bad;
      IF bad THEN RAISE EXCEPTION 'arithmetic mismatch in %: %',fmt,q; END IF;
      DROP TABLE arith_expected,arith_actual;
    END LOOP;
  END LOOP;
END $$;
-- Errors on a later row, signed zero, NaN and infinities retain PostgreSQL's
-- behavior. Both directions of constant/column arithmetic reach the kernels.
CREATE TEMP TABLE arith_edges(a2 smallint,a4 integer,a8 bigint,f4 real,f8 float8);
INSERT INTO arith_edges VALUES (1,1,1,1,1),
  (32767,2147483647,9223372036854775807,'Infinity','Infinity'),
  (-32768,-2147483648,-9223372036854775808,'-Infinity','-Infinity'),
  (0,0,0,'-0','-0'),(NULL,NULL,NULL,'NaN','NaN');
DO $$
DECLARE q text; m text; fmt text; state text; message text; expected text; actual text;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT a2+1::smallint FROM arith_edges', 'SELECT 1::smallint-a2 FROM arith_edges',
      'SELECT a4+1 FROM arith_edges', 'SELECT 1-a4 FROM arith_edges',
      'SELECT a8+1::bigint FROM arith_edges', 'SELECT 1::bigint-a8 FROM arith_edges',
      'SELECT a2+1 FROM arith_edges', 'SELECT a4-1::bigint FROM arith_edges',
      'SELECT 1::int2+a8 FROM arith_edges', 'SELECT a4-1::int2 FROM arith_edges',
      'SELECT a2*a4 FROM arith_edges', 'SELECT a8*2 FROM arith_edges',
      'SELECT a2*2::smallint FROM arith_edges', 'SELECT 2*a4 FROM arith_edges',
      'SELECT a8*2::bigint FROM arith_edges', 'SELECT a8*a8 FROM arith_edges',
      'SELECT CASE WHEN a4=1 THEN a4*2147483647 END FROM arith_edges',
      'SELECT a8/(-1)::bigint FROM arith_edges', 'SELECT a8%(-1)::bigint FROM arith_edges',
      'SELECT a2%(-32768)::int2 FROM arith_edges',
      'SELECT a4%(-2147483648)::int4 FROM arith_edges',
      'SELECT a8%(-9223372036854775808)::int8 FROM arith_edges',
      'SELECT a2%(-32767)::int2 FROM arith_edges',
      'SELECT a4%2147483647 FROM arith_edges',
      'SELECT a8%(-9223372036854775807)::int8 FROM arith_edges',
      'SELECT a4%0 FROM arith_edges',
      'SELECT a2/(-32768)::int2 FROM arith_edges',
      'SELECT a4/(-2147483648)::int4 FROM arith_edges',
      'SELECT a8/(-9223372036854775808)::int8 FROM arith_edges',
      'SELECT a2/32767::int2 FROM arith_edges',
      'SELECT a4/(-2147483647) FROM arith_edges',
      'SELECT a8/9223372036854775807::int8 FROM arith_edges',
      'SELECT a4/0 FROM arith_edges', 'SELECT a4/1 FROM arith_edges',
      'SELECT -a2 FROM arith_edges', 'SELECT abs(a4) FROM arith_edges',
      'SELECT abs(a8) FROM arith_edges', 'SELECT a4::smallint FROM arith_edges',
      'SELECT a8::integer FROM arith_edges', 'SELECT 1/a4 FROM arith_edges',
      'SELECT a8::smallint FROM arith_edges',
      'SELECT CASE WHEN a8 BETWEEN -32768 AND 32767 THEN a8::smallint END FROM arith_edges',
      'SELECT a8::integer FROM arith_edges WHERE a8 BETWEEN -2147483648 AND 2147483647',
      'SELECT f4::bigint FROM arith_edges', 'SELECT f8::smallint FROM arith_edges',
      'SELECT float4send(f4+0::real) FROM arith_edges',
      'SELECT float8send(f8+0::float8) FROM arith_edges',
      'SELECT float4send(-f4) FROM arith_edges', 'SELECT float8send(-f8) FROM arith_edges',
      'SELECT f4/0::real FROM arith_edges', 'SELECT 1::float8/f8 FROM arith_edges',
      'SELECT float8send(f8) FROM arith_edges WHERE a4<0 AND 1/a4>0',
      'SELECT 1/a4 FROM arith_edges LIMIT 0'
    ] LOOP
      FOREACH m IN ARRAY ARRAY['off','force'] LOOP
        PERFORM set_config('vexec.mode',m,true);
        BEGIN
          EXECUTE 'SELECT array_agg(v)::text FROM ('||q||') s(v)' INTO actual;
        EXCEPTION WHEN OTHERS THEN
          GET STACKED DIAGNOSTICS state=RETURNED_SQLSTATE,message=MESSAGE_TEXT;
          actual := state||':'||message;
        END;
        IF m='off' THEN expected := actual;
        ELSIF actual IS DISTINCT FROM expected THEN
          RAISE EXCEPTION 'arithmetic edge mismatch in %: %, expected %, got %',fmt,q,expected,actual;
        END IF;
      END LOOP;
    END LOOP;
  END LOOP;
END $$;
-- Materialize arithmetic before serializing it, so the send function's scalar
-- fallback cannot hide a kernel bug on a signed zero, infinity or NaN.
DO $$
DECLARE q text; fmt text; send text; bad boolean;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
    'SELECT f4+0::real AS v FROM arith_edges', 'SELECT -f4 AS v FROM arith_edges',
    'SELECT f8+0::float8 AS v FROM arith_edges', 'SELECT -f8 AS v FROM arith_edges',
    'SELECT f4-f8 AS v FROM arith_edges', 'SELECT f8-f4 AS v FROM arith_edges'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE arith_expected AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'CREATE TEMP TABLE arith_actual AS '||q;
      SET LOCAL vexec.mode=off;
      SELECT CASE pg_typeof(v)::text WHEN 'real' THEN 'float4send' ELSE 'float8send' END
        INTO send FROM arith_expected LIMIT 1;
      EXECUTE format('SELECT EXISTS(
        (SELECT %1$s(v) FROM arith_expected EXCEPT ALL SELECT %1$s(v) FROM arith_actual)
        UNION ALL
        (SELECT %1$s(v) FROM arith_actual EXCEPT ALL SELECT %1$s(v) FROM arith_expected))',send)
        INTO bad;
      IF bad THEN RAISE EXCEPTION 'special float mismatch: %',q; END IF;
      DROP TABLE arith_expected,arith_actual;
    END LOOP;
  END LOOP;
END $$;
-- Both round(float8) and dround(float8) use rint. Check sparse and flat
-- batches, ties, signed zero, nonfinite values and the finite float limits.
CREATE TEMP TABLE round_input AS
SELECT i AS id, (ARRAY['-Infinity'::float8,'Infinity'::float8,'NaN'::float8,
  '-0'::float8,'0'::float8,-0.5::float8,0.5::float8,-1.5::float8,1.5::float8,
  -2.5::float8,2.5::float8,'1.7976931348623157e308'::float8,
  '4.9406564584124654e-324'::float8,NULL::float8])[1+i%14] AS x
FROM generate_series(1,4097)i;
DO $$
DECLARE fmt text; q text; p jsonb; bad boolean;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT id,round(x) AS v FROM round_input',
      'SELECT id,dround(x) AS v FROM round_input WHERE id%7<>0',
      'SELECT id,CASE WHEN id%3=0 THEN round(x) END AS v FROM round_input'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE arith_expected AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
      IF NOT jsonb_path_exists(p,'$.** ? (@."Kernel Steps" > 0 && @."Fallback Steps" == 0)')
      THEN RAISE EXCEPTION 'missing round kernel in %: %',fmt,q; END IF;
      EXECUTE 'CREATE TEMP TABLE arith_actual AS '||q;
      SET LOCAL vexec.mode=off;
      SELECT EXISTS ((SELECT id,float8send(v) FROM arith_actual EXCEPT ALL
                        SELECT id,float8send(v) FROM arith_expected)
        UNION ALL (SELECT id,float8send(v) FROM arith_expected EXCEPT ALL
                        SELECT id,float8send(v) FROM arith_actual)) INTO bad;
      IF bad THEN RAISE EXCEPTION 'round mismatch in %: %',fmt,q; END IF;
      DROP TABLE arith_actual,arith_expected;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE round_input;
-- Native division must guard the CPU trap even when operand widths differ.
DO $$
DECLARE q text; mode text; expected text; actual text;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT a2/(-1)::integer FROM arith_edges',
    'SELECT a2/(-9223372036854775808)::bigint FROM arith_edges',
    'SELECT a4/(-1)::bigint FROM arith_edges',
    'SELECT a4/(-1)::smallint FROM arith_edges',
    'SELECT a4/1::bigint FROM arith_edges',
    'SELECT a8/0::integer FROM arith_edges',
    'SELECT a8/(-1)::smallint FROM arith_edges',
    'SELECT a8/(-1)::integer FROM arith_edges',
    'SELECT a8%(-1)::bigint FROM arith_edges',
    'SELECT a2/(-1)::smallint FROM arith_edges',
    'SELECT a4/(-1)::integer FROM arith_edges',
    'SELECT (-32768)::smallint/a8 FROM arith_edges',
    'SELECT (-2147483648)::integer/a8 FROM arith_edges'
  ] LOOP
    FOREACH mode IN ARRAY ARRAY['off','force'] LOOP
      PERFORM set_config('vexec.mode',mode,true);
      BEGIN
        EXECUTE 'SELECT array_agg(v)::text FROM ('||q||') s(v)' INTO actual;
      EXCEPTION WHEN OTHERS THEN actual := SQLSTATE||':'||SQLERRM;
      END;
      IF mode='off' THEN expected := actual;
      ELSIF actual IS DISTINCT FROM expected THEN
        RAISE EXCEPTION 'native division mismatch for %: % <> %',q,expected,actual;
      END IF;
    END LOOP;
  END LOOP;
END $$;
-- Short final vectors, signed endpoints and NULLs in all widening casts.
DO $$
DECLARE fmt text; q text; expected text; actual text;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    SET LOCAL vexec.batch_rows=1024;
    FOR n IN 1024..1031 LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE format('CREATE TEMP TABLE widen AS
        SELECT i,a2,a4 FROM generate_series(1,%s) i
        JOIN (SELECT row_number() OVER () AS k,a2,a4 FROM arith_edges) x ON i%%5+1=k',n);
      q := 'SELECT sum(a2::int),sum(a2::bigint),sum(a4::bigint),
                   sum(a4::bigint) FILTER (WHERE i%3>0) FROM widen';
      EXECUTE 'SELECT s::text FROM ('||q||') s' INTO expected;
      SET LOCAL vexec.mode=force;
      EXECUTE 'SELECT s::text FROM ('||q||') s' INTO actual;
      IF actual IS DISTINCT FROM expected THEN
        RAISE EXCEPTION 'widening cast mismatch in % at % rows',fmt,n;
      END IF;
      DROP TABLE widen;
    END LOOP;
  END LOOP;
END $$;
-- Two broadcast inputs in a generic plan must read each execution's values.
DO $$
DECLARE q text; mode text; actual text; call text; expected text[]; n int;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'PREPARE arith_params(integer,integer) AS SELECT ARRAY[sum(a4/$1),sum(a4%$2)]::text FROM arith_input',
    'PREPARE arith_params(integer,integer) AS SELECT ARRAY[sum($1+$2)::text,sum($1-$2)::text,sum($1*$2)::text,sum($1/$2)::text,sum($1%$2)::text]::text FROM arith_input',
    'PREPARE arith_params(real,real) AS SELECT ARRAY[sum($1+$2)::text,sum($1-$2)::text,sum($1*$2)::text,sum($1/$2)::text]::text FROM arith_input',
    'PREPARE arith_params(float8,float8) AS SELECT ARRAY[sum($1+$2)::text,sum($1-$2)::text,sum($1*$2)::text,sum($1/$2)::text]::text FROM arith_input'
  ] LOOP
    FOREACH mode IN ARRAY ARRAY['off','force'] LOOP
      PERFORM set_config('vexec.mode',mode,true);
      SET LOCAL plan_cache_mode=force_generic_plan;
      EXECUTE q;
      IF mode='off' THEN expected := ARRAY[]::text[]; END IF;
      n := 0;
      FOREACH call IN ARRAY ARRAY['(9,2)','(-7,3)','(NULL,2)','(1,0)'] LOOP
        n := n+1;
        BEGIN EXECUTE 'EXECUTE arith_params'||call INTO actual;
        EXCEPTION WHEN OTHERS THEN actual := SQLSTATE||':'||SQLERRM;
        END;
        IF mode='off' THEN expected := array_append(expected,actual);
        ELSIF actual IS DISTINCT FROM expected[n] THEN
          RAISE EXCEPTION 'broadcast mismatch: %, %',q,call;
        END IF;
      END LOOP;
      EXECUTE 'DEALLOCATE arith_params';
    END LOOP;
  END LOOP;
END $$;
-- A plain real sum must round after each addition, keep the first sign of
-- zero and report intermediate overflow even if a later value cancels it.
CREATE TEMP TABLE real_sums AS SELECT i,
  CASE WHEN i%13=0 THEN NULL WHEN i%3=0 THEN 16777216
       WHEN i%3=1 THEN 1 ELSE -16777216 END::real AS x,
  CASE WHEN i=4095 THEN '3e38' WHEN i=4096 THEN '3e38'
       WHEN i=4097 THEN '-3e38' ELSE '-0' END::real AS y
  FROM generate_series(1,4097) i;
DO $$
DECLARE fmt text; q text; expected real; actual real; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT sum(x) FROM real_sums',
      'SELECT sum(x+0.125::real) FILTER (WHERE i%7=0) FROM real_sums',
      'SELECT sum(x) FILTER (WHERE i%13=0) FROM real_sums',
      'SELECT sum(y) FILTER (WHERE i<4095) FROM real_sums',
      'SELECT sum(y) FILTER (WHERE i<>4096) FROM real_sums',
      'SELECT sum(f4) FROM arith_edges'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE q INTO expected;
      SET LOCAL vexec.mode=force;
      EXECUTE q INTO actual;
      IF float4send(actual) IS DISTINCT FROM float4send(expected) THEN
        RAISE EXCEPTION 'real sum mismatch in % for %',fmt,q;
      END IF;
    END LOOP;
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) SELECT sum(x) FROM real_sums' INTO p;
    IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' THEN
      RAISE EXCEPTION 'expected vector sum in %',fmt;
    END IF;
    BEGIN
      PERFORM sum(y) FROM real_sums;
      RAISE EXCEPTION 'real sum overflow missed in %',fmt;
    EXCEPTION WHEN numeric_value_out_of_range THEN NULL;
    END;
  END LOOP;
END $$;
-- AVG, variance and standard deviation share an ordered transition. Check
-- the bits across batch boundaries and with different FILTER selections.
DO $$
DECLARE fmt text; q text; expected record; actual record;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT avg(x) a,var_pop(x) b,stddev_samp(x) c FROM real_sums',
      'SELECT avg(x::float8) a,var_pop(x::float8) b,stddev_samp(x::float8) c FROM real_sums',
      'SELECT avg(x) FILTER (WHERE i%13=0) a,variance(x) FILTER (WHERE i%7=0) b,
              stddev(x::float8) FILTER (WHERE i>4096) c FROM real_sums',
      'SELECT avg(f4) a,var_pop(f8) b,stddev_samp(f4) c FROM arith_edges'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE q INTO expected;
      SET LOCAL vexec.mode=force;
      EXECUTE q INTO actual;
      IF float8send(actual.a) IS DISTINCT FROM float8send(expected.a)
         OR float8send(actual.b) IS DISTINCT FROM float8send(expected.b)
         OR float8send(actual.c) IS DISTINCT FROM float8send(expected.c) THEN
        RAISE EXCEPTION 'float statistics mismatch in % for %',fmt,q;
      END IF;
    END LOOP;
    BEGIN
      PERFORM avg(x::float8*1e150::float8) FROM real_sums;
      RAISE EXCEPTION 'variance overflow missed in %',fmt;
    EXCEPTION WHEN numeric_value_out_of_range THEN NULL;
    END;
  END LOOP;
END $$;
DROP TABLE real_sums;
DROP TABLE arith_edges,arith_input;
RESET vexec.mode;
