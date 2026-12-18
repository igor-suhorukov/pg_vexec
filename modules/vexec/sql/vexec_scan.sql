-- SPDX-License-Identifier: Apache-2.0
--
-- VecScan's semantics (pg_vector_executor.md §3.7, §3.8, §6.2): each query
-- is run with vexec.mode off, and in force mode in the PostgreSQL and the
-- Arrow format, and vexec_check() prints PostgreSQL's answer -- its rows
-- sorted, or its error's SQLSTATE and message -- when every run gives it,
-- and which run differs otherwise.  So the expected output is PostgreSQL's
-- answers, and a vector plan passes only where it gives them.
--
-- The cases: batch edges (1023, 1024 and 1025 rows; filters that keep 63,
-- 64 and 65 rows of a word); NULLs, three-valued logic, IS DISTINCT FROM,
-- ANY and ALL with NULLs, and IN lists looked up in a set (expr/inset.h);
-- errors inside a batch and at its edge, and none
-- from rows PostgreSQL never evaluates; floats' NaN, -0 and infinities;
-- collations; bpchar; numerics at their layout's edges; dates and
-- timestamps at their limits; LIKE; parameters and InitPlans; rescans;
-- security quals; a volatile function's calls; the system columns.

SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;

-- a query's answer in one configuration: its rows as text, sorted -- a
-- long one as its count and md5 -- or its error
CREATE FUNCTION vexec_run(q text, m text, f text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE
	r text;
	n int8;
BEGIN
	PERFORM set_config('vexec.mode', m, true);
	PERFORM set_config('vexec.batch_format', f, true);
	BEGIN
		EXECUTE format('SELECT coalesce(string_agg(x::text, %L ORDER BY x::text COLLATE "C"), %L), count(*) FROM (%s) x',
					   ' | ', '(none)', q) INTO r, n;
		IF length(r) > 200 THEN
			r := format('%s rows, md5 %s', n, md5(r));
		END IF;
	EXCEPTION WHEN OTHERS THEN
		r := 'ERROR ' || SQLSTATE || ': ' || SQLERRM;
	END;
	RETURN r;
END
$$;

-- PostgreSQL's answer, where force mode in both formats gives it
CREATE FUNCTION vexec_check(q text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE
	ref text := vexec_run(q, 'off', 'postgres');
	got text;
	f text;
BEGIN
	FOREACH f IN ARRAY ARRAY['postgres', 'arrow'] LOOP
		got := vexec_run(q, 'force', f);
		IF got IS DISTINCT FROM ref THEN
			RETURN format('DIFFERS in the %s format: off gives [%s], force gives [%s]', f, ref, got);
		END IF;
	END LOOP;
	RETURN ref;
END
$$;

-- the tables: n rows each, every type class
CREATE TABLE vs (
	id int4, i2 int2, i4 int4, i8 int8, f4 float4, f8 float8,
	n numeric(12,3), nb numeric(38,0), nf numeric, t text, v varchar(10), bp char(5),
	d date, ts timestamp, tz timestamptz, b bool, u uuid, o oid, c "char", iv interval
);
INSERT INTO vs
SELECT g, (g % 200 - 100)::int2, g * 37 % 1000 - 500, g::int8 * 1000000007,
	   g / 8.0, g / 16.0, (g % 997) / 7.0, 10::numeric ^ 37 + g, g * 1.5,
	   'text ' || (g % 101), 'v' || g % 17, (g % 5)::text,
	   DATE '2001-01-01' + g, TIMESTAMP '2001-01-01' + g * interval '7 hours',
	   TIMESTAMPTZ '2001-01-01 00:00:00+00' + g * interval '11 hours',
	   g % 3 = 1, md5(g::text)::uuid, g, chr(65 + g % 26)::"char", g * interval '1 minute'
FROM generate_series(1, 3000) g;
UPDATE vs SET i2 = NULL, f8 = NULL, t = NULL, b = NULL WHERE id % 64 IN (0, 1, 63);
UPDATE vs SET i4 = NULL, n = NULL, d = NULL WHERE id % 1024 IN (0, 1023);
ANALYZE vs;

CREATE TABLE edge1023 AS SELECT g AS a FROM generate_series(1, 1023) g;
CREATE TABLE edge1024 AS SELECT g AS a FROM generate_series(1, 1024) g;
CREATE TABLE edge1025 AS SELECT g AS a FROM generate_series(1, 1025) g;

-- batch edges
SELECT vexec_check('SELECT count(*), sum(a), min(a), max(a) FROM edge1023');
SELECT vexec_check('SELECT count(*), sum(a), min(a), max(a) FROM edge1024');
SELECT vexec_check('SELECT count(*), sum(a), min(a), max(a) FROM edge1025');
SELECT vexec_check('SELECT a FROM edge1025 WHERE a >= 1020');
-- filters that keep 63, 64 and 65 rows of the first word
SELECT vexec_check('SELECT count(*), sum(a) FROM edge1025 WHERE a <= 63');
SELECT vexec_check('SELECT count(*), sum(a) FROM edge1025 WHERE a <= 64');
SELECT vexec_check('SELECT count(*), sum(a) FROM edge1025 WHERE a <= 65');
SELECT vexec_check('SELECT count(*) FROM vs WHERE id % 64 = 63');
SELECT vexec_check('SELECT count(*) FROM vs');

-- NULLs to the row parent, three-valued logic, IS DISTINCT FROM
SELECT vexec_check('SELECT id, i2, t FROM vs WHERE id IN (1, 2, 63, 64, 65, 128)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 > 0 AND b');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 > 0 OR b');
SELECT vexec_check('SELECT count(*) FROM vs WHERE NOT (i2 > 0 OR b)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE (i2 > 0 AND b) IS NULL');
SELECT vexec_check('SELECT count(*) FROM vs WHERE b IS TRUE');
SELECT vexec_check('SELECT count(*) FROM vs WHERE b IS NOT FALSE');
SELECT vexec_check('SELECT count(*) FROM vs WHERE b IS UNKNOWN');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 IS NULL');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 IS NOT NULL AND t IS NOT NULL');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 IS DISTINCT FROM 5');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 IS NOT DISTINCT FROM NULL');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t IS DISTINCT FROM ''text 7''');
SELECT vexec_check('SELECT id, i2 > 0, b AND i2 > 0, b OR i2 > 0 FROM vs WHERE id <= 3 OR id = 64');

-- Signed four-byte comparisons pack 16 lanes at a time. Check row
-- identity, nullable inputs, dates, endpoints and the partial final word.
DO $$
DECLARE q text; fmt text; ref text;
BEGIN
  SET LOCAL vexec.batch_rows=1024;
  FOREACH q IN ARRAY ARRAY[
    'SELECT id,i4=0,i4<>0,i4<0,i4<=0,i4>0,i4>=0 FROM vs',
    'SELECT id,d<date ''2002-06-01'',d>=date ''2002-06-01'' FROM vs',
    'SELECT a,a=1025,a<>1025,a<1025,a<=1025,a>1025,a>=1025 FROM edge1025',
    'SELECT id,i4<''-2147483648''::int4,i4<=2147483647,i4>2147483647 FROM vs']
  LOOP
    ref := vexec_run(q,'off','postgres');
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      IF ref LIKE 'ERROR %' OR vexec_run(q,'force',fmt) IS DISTINCT FROM ref THEN
        RAISE EXCEPTION 'four-byte comparison mismatch in % for %',fmt,q;
      END IF;
    END LOOP;
  END LOOP;
END $$;

-- Compare all lanes against signed constants of each width, including
-- the endpoints, temporal infinities and a tail after two full batches.
CREATE TEMP TABLE big_cmp AS
SELECT i, (ARRAY['-9223372036854775808'::bigint,-2147483649,-1,0,1,
                 2147483648,9223372036854775807,NULL])[i%8+1] b,
       (ARRAY['-infinity'::timestamp,'2000-01-01','infinity',NULL])[i%4+1] t
FROM generate_series(1,2051) i;
DO $$
DECLARE q text; fmt text; ref text;
BEGIN
  SET LOCAL vexec.batch_rows=1024;
  FOREACH q IN ARRAY ARRAY[
    'SELECT i,b=0,b<>0,b<0,b<=0,b>0,b>=0 FROM big_cmp',
    'SELECT i,b<(-1)::int2,b>=1::int2,b<=2147483648,b>2147483648 FROM big_cmp',
    'SELECT i,b=''-9223372036854775808''::bigint,b<9223372036854775807,
            b>=9223372036854775807 FROM big_cmp',
    'SELECT i,t<timestamp ''2000-01-01'',t>=timestamp ''infinity'',
            t<>timestamp ''-infinity'' FROM big_cmp',
    'SELECT id,tz>timestamptz ''2001-01-01 UTC'' FROM vs']
  LOOP
    ref := vexec_run(q,'off','postgres');
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      IF ref LIKE 'ERROR %' OR vexec_run(q,'force',fmt) IS DISTINCT FROM ref THEN
        RAISE EXCEPTION 'eight-byte comparison mismatch in % for %',fmt,q;
      END IF;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE big_cmp;

-- NULL tests on a nullable expression, constants and both sides of a
-- word boundary. A failing child still goes through ordered replay.
DO $$
DECLARE q text; fmt text; ref text; nulls bigint; present bigint;
BEGIN
  SET LOCAL vexec.batch_rows=1024;
  FOREACH q IN ARRAY ARRAY[
    'SELECT id,(i2+1) IS NULL, i4 IS NOT NULL, t IS NULL, i8 IS NULL FROM vs',
    'SELECT id,i2 IS DISTINCT FROM i4, i4 IS NOT DISTINCT FROM i2,
       t IS DISTINCT FROM v, f8 IS NOT DISTINCT FROM 0::float8 FROM vs',
    'SELECT id,CASE WHEN id%3<>0 THEN nullif(i2,7::int2) IS DISTINCT FROM
       nullif(i2,9::int2) END FROM vs WHERE id%5<>0',
    'SELECT a FROM edge1025 WHERE a>1 AND (1/(a-1)) IS DISTINCT FROM 0',
    'SELECT count(*) FILTER (WHERE nullif(a,64) IS NOT NULL) FROM edge1025',
    'SELECT a,CASE WHEN a=1 THEN true ELSE (1/(a-1)) IS NULL END FROM edge1025',
    'SELECT (1/(a-1)) IS NULL FROM edge1025']
  LOOP
    ref := vexec_run(q,'off','postgres');
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      IF vexec_run(q,'force',fmt) IS DISTINCT FROM ref THEN
        RAISE EXCEPTION 'null test mismatch in % for %',fmt,q;
      END IF;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.mode=force;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'PREPARE null_param(int) AS SELECT count(*) FILTER (WHERE $1 IS NULL),
     count(*) FILTER (WHERE $1 IS NOT NULL) FROM edge1025';
  EXECUTE 'EXECUTE null_param(NULL)' INTO nulls,present;
  IF nulls IS DISTINCT FROM '1025' OR present IS DISTINCT FROM '0' THEN
    RAISE EXCEPTION 'NULL parameter mask differs';
  END IF;
  EXECUTE 'EXECUTE null_param(7)' INTO nulls,present;
  IF nulls IS DISTINCT FROM '0' OR present IS DISTINCT FROM '1025' THEN
    RAISE EXCEPTION 'non-NULL parameter mask differs';
  END IF;
  EXECUTE 'DEALLOCATE null_param';
END $$;
-- ANY and ALL, NULL elements, empty arrays
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 IN (1, 2, 3, NULL)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 NOT IN (1, 2, 3, NULL)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 NOT IN (1, 2, 3)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 = ANY (''{}''::int4[])');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 <> ALL (''{}''::int4[])');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 > ALL (ARRAY[10, 20])');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 < ANY (ARRAY[-100, NULL])');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t IN (''text 1'', ''text 2'')');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 = ANY (NULL::int4[])');

-- IN lists of nine elements and more, as many as PostgreSQL hashes, looked
-- up in a set (expr/inset.h): each kind of key -- ints within a bitmap's
-- range from nine elements, ints too far apart for one from 64, and those
-- fewer compared one by one -- the integer and float pairs PostgreSQL does
-- not hash, NULL elements, NOT IN, repeated elements, and lists too long to
-- compare element by element; the heap reader's checks off, so that the
-- node decides every row, then on, so that the reader's check of = ANY
-- looks its values up first
SET vexec.enable_prefilter = off;
-- Short lists, including duplicate keys, empty active words, the last
-- scalar row and the ANY/ALL operators that cannot share an IN test.
COPY (SELECT vexec_check('SELECT a, a IN (1,8,9,16,17,64,65,1025),
    a NOT IN (1,NULL,1,63,64,65,1025) FROM edge1025')) TO STDOUT;
COPY (SELECT vexec_check('SELECT id, i4 IN (NULL,NULL,NULL),
    i4 NOT IN (NULL,0,2), i4 <> ANY (ARRAY[0,1,2]),
    i4 = ALL (ARRAY[0,0,0]) FROM vs')) TO STDOUT;
COPY (SELECT vexec_check('SELECT id FROM vs WHERE id%127=0 AND
    i4 IN (-423, -102, 0, 199, 301, 490)')) TO STDOUT;
-- Consecutive distinct keys, a partial last word, NULLs and int8 bounds.
COPY (SELECT vexec_check('SELECT a FROM edge1025 WHERE a IN (1025,1018,1019,1020,1021,1022,1023,1024,1017)')) TO STDOUT;
COPY (SELECT vexec_check('SELECT id, i4 IN (-3,-2,-1,0,1,2,3,NULL,-3),
   i4 NOT IN (-3,-2,-1,0,1,2,3,3,0) FROM vs')) TO STDOUT;
COPY (SELECT vexec_check('SELECT id FROM vs WHERE id%13=0 AND
   i4 = ANY (ARRAY[-2,-1,0,1,2,3,4,5,6]::bigint[])')) TO STDOUT;
COPY (SELECT vexec_check('SELECT count(*) FROM vs WHERE
   i4 = ANY (ARRAY[4294967292,4294967293,4294967294,4294967295,4294967296,
                   4294967297,4294967298,4294967299,4294967300])')) TO STDOUT;
-- Gaps on either side of bitmap word boundaries, including inactive rows.
COPY (SELECT vexec_check('SELECT a, a IN (1,3,5,64,65,66,128,129,1025),
    a NOT IN (1,3,5,64,65,66,128,129,1025,NULL) FROM edge1025')) TO STDOUT;
COPY (SELECT vexec_check('SELECT id, i4 = ANY (ARRAY[-500,-499,-437,-436,
   -435,-372,-371,499,499,NULL]) FROM vs WHERE id%3<>0')) TO STDOUT;
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 IN (1, 2, 3, 4, 5, 6, 7, 8, -100, 99)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 IN (-500, -463, 1, 2, 3, 37, 74, 111, 148, NULL)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 NOT IN (-500, -463, 1, 2, 3, 37, 74, 111, 148)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 NOT IN (-500, -463, 1, 2, 3, 37, 74, 111, 148, NULL)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 = ANY (''{37,37,37,74,74,111,148,185,222,259}''::int8[])');
SELECT vexec_check('SELECT count(*) FROM vs WHERE i2 <> ALL (''{1,2,3,4,5,6,7,8,9}''::int8[])');
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE i8 IN (%s)',
	(SELECT string_agg((g * 1000000007::int8)::text, ', ') FROM generate_series(1, 12) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE i8 = ANY (%L::int8[])',
	(SELECT array_agg(g * 1000000007::int8)::text FROM generate_series(1, 100) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE i8 <> ALL (%L::int8[])',
	(SELECT (array_agg(g * 1000000007::int8) || NULL::int8)::text FROM generate_series(1, 100) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE o = ANY (%L::oid[])',
	'{' || (SELECT string_agg(g::text, ',') FROM generate_series(1, 70) g) || ',4294967295}'));
SELECT vexec_check('SELECT count(*) FROM vs WHERE f4 IN (0.125, 0.25, 0.375, 0.5, 1, 2, 3, 4, 5)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE f4 = ANY (''{0.125,0.25,0.375,0.5,1,2,3,4,5}''::float8[])');
SELECT vexec_check('SELECT count(*) FROM vs WHERE f8 IN (0.0625, 0.125, 1, 2, 3, 4, 5, 6, 7.5, NULL)');
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE f8 = ANY (%L::float8[])',
	(SELECT array_agg(g / 16.0)::text FROM generate_series(1, 200, 3) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE f4 = ANY (%L::float8[])',
	(SELECT array_agg(g / 8.0)::text FROM generate_series(1, 200, 3) g)));
SELECT vexec_check('SELECT count(*) FROM vs WHERE n IN (0.143, 0.1430, 0.286, 1.000, 1.143, 2, 3.5, 140.143, 141.000)');
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE nb IN (%s)',
	(SELECT string_agg((10::numeric ^ 37 + g)::text, ', ') FROM generate_series(1, 9) g)));
SELECT vexec_check('SELECT count(*) FROM vs WHERE nf IN (1.5, 3.0, 4.50, 6, 7.5, 9.000, 10.5, ''NaN'', 12, NULL)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE nf NOT IN (1.5, 3.0, 4.50, 6, 7.5, 9.000, 10.5, 12, 13.5)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t IN (''text 1'', ''text 2'', ''text 3'', ''text 10'', ''text 11'', ''text 100'', ''text 0'', '''', ''text 50'')');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t NOT IN (''text 1'', ''text 2'', ''text 3'', ''text 10'', ''text 11'', ''text 100'', ''text 0'', '''', ''text 50'', NULL)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE v IN (''v1'', ''v2'', ''v3'', ''v4'', ''v5'', ''v6'', ''v7'', ''v8'', ''v16'')');
SELECT vexec_check('SELECT count(*) FROM vs WHERE bp IN (''1'', ''2  '', ''3'', ''x'', ''y'', ''z'', ''w'', ''q'', ''r'')');
SELECT vexec_check('SELECT count(*) FROM vs WHERE d IN (''2001-01-02'', ''2001-01-03'', ''2001-02-01'', ''2002-01-01'', ''2003-03-03'', ''2004-04-04'', ''2005-05-05'', ''2006-06-06'', ''2007-07-07'', ''infinity'')');
SELECT vexec_check('SELECT count(*) FROM vs WHERE d IN (''2001-01-02'', ''2001-01-03'', ''2001-02-01'', ''2002-01-01'', ''2003-03-03'', ''2004-04-04'', ''2005-05-05'', ''2006-06-06'', ''2007-07-07'')');
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE d = ANY (%L::date[])',
	(SELECT (array_agg(DATE '2001-01-01' + g * 13) || '{infinity,-infinity}'::date[])::text
	 FROM generate_series(1, 70) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE ts IN (%s)',
	(SELECT string_agg(quote_literal(TIMESTAMP '2001-01-01' + g * 3 * interval '7 hours'), ', ')
	 FROM generate_series(1, 12) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE tz NOT IN (%s)',
	(SELECT string_agg(quote_literal(TIMESTAMPTZ '2001-01-01 00:00:00+00' + g * 2 * interval '11 hours'), ', ')
	 FROM generate_series(1, 12) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE ts = ANY (%L::timestamp[])',
	(SELECT array_agg(TIMESTAMP '2001-01-01' + g * 3 * interval '7 hours')::text FROM generate_series(1, 80) g)));
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE tz <> ALL (%L::timestamptz[])',
	(SELECT array_agg(TIMESTAMPTZ '2001-01-01 00:00:00+00' + g * 2 * interval '11 hours')::text
	 FROM generate_series(1, 80) g)));
SELECT vexec_check('SELECT count(*) FROM vs WHERE b IN (true, true, true, true, true, true, true, true, true)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE b NOT IN (true, true, true, true, true, true, true, true, true, NULL)');
SELECT vexec_check(format('SELECT count(*) FROM vs WHERE u IN (%s)',
	(SELECT string_agg(quote_literal(md5(g::text)), ', ') FROM generate_series(1, 12) g)));
SELECT vexec_check('SELECT count(*) FROM vs WHERE o IN (1, 2, 3, 4, 5, 6, 7, 8, 9, 4294967295)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE c IN (''A'', ''B'', ''C'', ''D'', ''E'', ''F'', ''G'', ''H'', ''Z'')');
SELECT vexec_check(format('SELECT count(*), sum(id) FROM vs WHERE i4 = ANY (%L::int4[])',
	(SELECT array_agg(g * 7 - 500)::text FROM generate_series(1, 16000) g)));
SELECT vexec_check(format('SELECT count(*), sum(id) FROM vs WHERE t = ANY (%L::text[])',
	(SELECT array_agg('text ' || g)::text FROM generate_series(0, 20000, 3) g)));
RESET vexec.enable_prefilter;
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 IN (-500, -463, 1, 2, 3, 37, 74, 111, 148, NULL)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t IN (''text 1'', ''text 2'', ''text 3'', ''text 10'', ''text 11'', ''text 100'', ''text 0'', '''', ''text 50'')');
SELECT vexec_check(format('SELECT count(*), sum(id) FROM vs WHERE i4 = ANY (%L::int4[])',
	(SELECT array_agg(g * 7 - 500)::text FROM generate_series(1, 16000) g)));

-- EXPLAIN VERBOSE counts the lists a node looks up in a set, and those
-- the heap reader's check does: nine elements are a set, eight are not
CREATE FUNCTION vexec_plan_lines(q text) RETURNS SETOF text LANGUAGE plpgsql AS $$
DECLARE
	r record;
BEGIN
	PERFORM set_config('vexec.mode', 'force', true);
	FOR r IN EXECUTE 'EXPLAIN (VERBOSE, COSTS OFF) ' || q LOOP
		IF r."QUERY PLAN" ~ 'Vec Seq Scan|Kernel Steps|Hashed IN Lists|Prefilter' THEN
			RETURN NEXT r."QUERY PLAN";
		END IF;
	END LOOP;
END $$;
SELECT vexec_plan_lines('SELECT id FROM vs WHERE i4 IN (1, 2, 3, 4, 5, 6, 7, 8, 9) AND t IN (''a'', ''b'')');
SELECT vexec_plan_lines('SELECT id FROM vs WHERE i4 IN (1, 2, 3, 4, 5, 6, 7, 8) AND nf IN (1, 2, 3, 4, 5, 6, 7, 8, 9)');
-- ints too far apart for a bitmap: compared one by one below 64 elements
SELECT vexec_plan_lines(format('SELECT id FROM vs WHERE i8 = ANY (%L::int8[])',
	(SELECT array_agg(g * 1000000007::int8)::text FROM generate_series(1, 63) g)));
SELECT vexec_plan_lines(format('SELECT id FROM vs WHERE i8 = ANY (%L::int8[])',
	(SELECT array_agg(g * 1000000007::int8)::text FROM generate_series(1, 64) g)));

-- errors: inside a batch, at its edge, and PostgreSQL's own
SELECT vexec_check('SELECT i2 * i2 * i2 * i2 FROM vs WHERE id < 5');
SELECT vexec_check('SELECT i4 * 1000000 FROM vs');
SELECT vexec_check('SELECT a * 2147483 FROM edge1025 WHERE a > 1000');
SELECT vexec_check('SELECT 1000 / (a - 1024) FROM edge1025');
SELECT vexec_check('SELECT 1000 / (a - 1025) FROM edge1025');
SELECT vexec_check('SELECT (-2147483648)::int4 / (a - 1024 - 1) FROM edge1025 WHERE a = 1024');
SELECT vexec_check('SELECT a % (a - 7) FROM edge1023 WHERE a < 10');
SELECT vexec_check('SELECT (i8 * i8) FROM vs WHERE id = 3000');
SELECT vexec_check('SELECT i2::int4 * 400 FROM vs WHERE id < 4');
SELECT vexec_check('SELECT (i4 * 100)::int2 FROM vs WHERE id < 20');
SELECT vexec_check('SELECT f8 * 1e308 * 10 FROM vs WHERE id = 5');
SELECT vexec_check('SELECT f8 / 0 FROM vs WHERE id = 5');
SELECT vexec_check('SELECT f8 / 0 FROM vs WHERE id = 1');
SELECT vexec_check('SELECT (f8 * 1e-320)::float4 FROM vs WHERE id = 5');
-- and none from rows PostgreSQL never evaluates
SELECT vexec_check('SELECT a FROM edge1025 WHERE a > 1020 AND 1000 / (a - 1) > 0');
SELECT vexec_check('SELECT a FROM edge1025 WHERE a = 1 OR 1000 / (a - 1) > 900');
SELECT vexec_check('SELECT CASE WHEN a = 1 THEN 0 ELSE 1000 / (a - 1) END FROM edge1023 WHERE a < 4');
SELECT vexec_check('SELECT 1000 / (a - 1025) FROM edge1025 LIMIT 3');
SELECT vexec_check('SELECT 1000 / (a - 3) FROM edge1025 WHERE a <> 3');
SELECT vexec_check('SELECT 1000 / i2 FROM vs WHERE i2 IS NULL OR i2 <> 0');
SELECT vexec_check('SELECT 1000 / NULLIF(i2, 0) FROM vs WHERE id < 5');
-- the first error in row order, from the quals before the target list
SELECT vexec_check('SELECT 1 / (a - 5) FROM edge1023 WHERE 1 / (a - 900) > -1');

-- floats: NaN, -0, the infinities
CREATE TABLE vfl (x float8, y float4);
INSERT INTO vfl VALUES ('NaN', 'NaN'), ('-0', '-0'), ('0', '0'), ('Infinity', 'Infinity'),
	('-Infinity', '-Infinity'), (1.5, 1.5), (NULL, NULL);
SELECT vexec_check('SELECT x FROM vfl WHERE x = ''NaN''');
SELECT vexec_check('SELECT x FROM vfl WHERE x > 1e300');
SELECT vexec_check('SELECT x FROM vfl WHERE x < ''NaN''');
SELECT vexec_check('SELECT x FROM vfl WHERE x = 0');
SELECT vexec_check('SELECT x FROM vfl WHERE y >= x');
SELECT vexec_check('SELECT x + 1, x * 2, -x FROM vfl');
SELECT vexec_check('SELECT x - ''Infinity'' FROM vfl WHERE x = ''Infinity''');
SELECT vexec_check('SELECT x, y FROM vfl WHERE x IN (''NaN'', ''-0'', 2, 3, 4, 5, 6, 7, 8)');
SELECT vexec_check('SELECT x, y FROM vfl WHERE y = ANY (''{NaN,0,2,3,4,5,6,7,-Infinity}''::float4[])');
SELECT vexec_check('SELECT x, y FROM vfl WHERE x NOT IN (''NaN'', 0, 2, 3, 4, 5, 6, 7, ''Infinity'')');
SELECT vexec_check(format('SELECT x, y FROM vfl WHERE x = ANY (%L::float8[])',
	'{NaN,-0,' || (SELECT string_agg(g::text, ',') FROM generate_series(2, 70) g) || '}'));
SELECT vexec_check(format('SELECT x, y FROM vfl WHERE y = ANY (%L::float4[])',
	'{NaN,0,-Infinity,' || (SELECT string_agg(g::text, ',') FROM generate_series(2, 70) g) || '}'));
SELECT vexec_check(format('SELECT x, y FROM vfl WHERE x <> ALL (%L::float8[])',
	'{NaN,0,Infinity,' || (SELECT string_agg(g::text, ',') FROM generate_series(2, 70) g) || '}'));

-- Cover complete comparison words and a partial batch. Include a double
-- between two adjacent real values to detect accidental narrowing.
CREATE TEMP TABLE float_pairs AS
SELECT i, a[i%9+1] x, a[(i/9)%9+1]::real y
FROM generate_series(1,2051) i,
     (SELECT ARRAY['-Infinity'::float8,-1,'-0',0,1,1.00000001,'Infinity','NaN',NULL]::float8[] a) s;
DO $$
DECLARE q text; fmt text; ref text;
BEGIN
  SET LOCAL vexec.batch_rows=1024;
  FOREACH q IN ARRAY ARRAY[
    'SELECT i,x=y,x<>y,x<y,x<=y,x>y,x>=y FROM float_pairs',
    'SELECT i,y=x,y<>x,y<x,y<=x,y>x,y>=x FROM float_pairs',
    'SELECT i,y=1.00000001::float8,y<1.00000001::float8,y>=1.00000001::float8,
            x>0::real,x<=0::real,x<>0::real FROM float_pairs',
    'SELECT i,x=''NaN''::float8,x<>''NaN''::float8,x<''NaN''::float8,
            x<=''NaN''::float8,x>''NaN''::float8,x>=''NaN''::float8 FROM float_pairs',
    'SELECT i,''NaN''::real=y,''NaN''::real<>y,''NaN''::real<y,
            ''NaN''::real<=y,''NaN''::real>y,''NaN''::real>=y FROM float_pairs']
  LOOP
    ref := vexec_run(q,'off','postgres');
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      IF ref LIKE 'ERROR %' OR vexec_run(q,'force',fmt) IS DISTINCT FROM ref THEN
        RAISE EXCEPTION 'float comparison mismatch in % for %',fmt,q;
      END IF;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE float_pairs;

-- collations: bytes, varstr_cmp, and a nondeterministic one left to fmgr
CREATE COLLATION vexec_und (provider = icu, locale = 'und');
CREATE COLLATION vexec_ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false);
CREATE TABLE vco (s text);
INSERT INTO vco VALUES ('a'), ('B'), ('b'), ('A'), ('ä'), ('ab'), (''), (NULL), ('Ab');
SELECT vexec_check('SELECT s FROM vco WHERE s < ''b'' COLLATE "C"');
SELECT vexec_check('SELECT s FROM vco WHERE s < ''b'' COLLATE "POSIX"');
SELECT vexec_check('SELECT s FROM vco WHERE s < ''b'' COLLATE vexec_und');
SELECT vexec_check('SELECT s FROM vco WHERE s = ''a'' COLLATE vexec_und');
SELECT vexec_check('SELECT s FROM vco WHERE s = ''a'' COLLATE vexec_ci');
SELECT vexec_check('SELECT s FROM vco WHERE s >= ''A'' COLLATE vexec_ci');
SELECT vexec_check('SELECT s FROM vco WHERE s LIKE ''a%'' COLLATE vexec_und');
SELECT vexec_check('SELECT s FROM vco WHERE s <> ''''');
SELECT vexec_check('SELECT s FROM vco WHERE s COLLATE "C" IN (''a'', ''A'', ''ä'', ''x1'', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'')');
SELECT vexec_check('SELECT s FROM vco WHERE s COLLATE vexec_und IN (''a'', ''B'', ''ä'', '''', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'')');
SELECT vexec_check('SELECT s FROM vco WHERE s COLLATE vexec_ci IN (''a'', ''B'', ''x1'', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'', ''x7'')');
SELECT vexec_check('SELECT s FROM vco WHERE s COLLATE vexec_ci NOT IN (''a'', ''B'', ''x1'', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'', ''x7'')');

COPY (SELECT vexec_check($$SELECT count(*) FILTER (WHERE '' = s),
    count(*) FILTER (WHERE 'ä' <> s), count(*) FILTER (WHERE s IS DISTINCT FROM 'Ab') FROM vco$$)) TO STDOUT;
-- bpchar's trailing blanks
CREATE TABLE vbp (c char(6), v varchar(6));
INSERT INTO vbp VALUES ('ab', 'ab'), ('ab  ', 'ab  '), ('ab c', 'ab c'), ('', ''), (NULL, NULL);
SELECT vexec_check('SELECT c, v FROM vbp WHERE c = ''ab''');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c = ''ab    ''');
SELECT vexec_check('SELECT c, v FROM vbp WHERE v = ''ab''');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c < ''ab c''');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c LIKE ''ab''');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c LIKE ''ab%''');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c LIKE ''%  ''');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c IN (''ab'', ''x1'', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'', ''x7'', '''')');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c IN (''ab   '', ''ab c'', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'', ''x7'', ''x8'')');
SELECT vexec_check('SELECT c, v FROM vbp WHERE v IN (''ab'', ''x1'', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'', ''x7'', ''x8'')');
SELECT vexec_check('SELECT c, v FROM vbp WHERE c NOT IN (''ab'', ''x1'', ''x2'', ''x3'', ''x4'', ''x5'', ''x6'', ''x7'', ''x8'')');

-- LIKE: literal, prefix, suffix, substring, the general pattern, escapes
-- Each underscore consumes one character, including across UTF-8 widths.
CREATE TEMP TABLE vwild AS
  SELECT g, (ARRAY['','a','é','_','中','😀','a😀x','aéx','é中😀','a_x','a%x',NULL])[g%12+1] AS s
  FROM generate_series(1,2051) g;
DO $$
DECLARE pat text; q text; ref text; fmt text;
BEGIN
  FOREACH pat IN ARRAY ARRAY['_','__','___','a_x','_x','é__','_中_','__😀','a__x','_%x','a\_x'] LOOP
    q := format('SELECT g,s LIKE %L,s NOT LIKE %L,s::char(4) LIKE %L FROM vwild',pat,pat,pat);
    ref := vexec_run(q,'off','postgres');
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      IF ref LIKE 'ERROR %' OR vexec_run(q,'force',fmt) IS DISTINCT FROM ref THEN
        RAISE EXCEPTION 'wildcard mismatch for % in %',pat,fmt;
      END IF;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE vwild;
-- One-byte anchors may touch, but cannot use the same input byte.
COPY (SELECT vexec_check($$SELECT count(*) FILTER (WHERE s LIKE 'a%b'),
    count(*) FILTER (WHERE s LIKE 'a%a'), count(*) FILTER (WHERE s NOT LIKE 'A%b') FROM vco$$)) TO STDOUT;
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''text 1''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''text 1%''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''%0''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''%xt 9%''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''t_xt _''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t NOT LIKE ''%1%''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''%''');
COPY (SELECT vexec_check($$SELECT s LIKE '%',s NOT LIKE '%%',s LIKE '' FROM vco$$)) TO STDOUT;
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''%%%''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''text\_1'' ESCAPE ''\''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''te#%%'' ESCAPE ''#''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''text 1\''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE t LIKE ''xyz\''');

-- X4: a substring searched a batch at a time, with AVX2 where the CPU has
-- it (expr/strsearch.c), and, where the values lie end to end, the
-- column's bytes at once, a hit across two values none: literals of one
-- byte and around the search's 32, multibyte characters, values shorter
-- than the literal, empty ones and NULLs.  The heap reader's checks off,
-- so that the kernel decides every row; then on, the reader's search.
CREATE TABLE vlk (id int, s text);
INSERT INTO vlk SELECT g, CASE g % 9
	WHEN 0 THEN NULL
	WHEN 1 THEN repeat('ab', g % 40) || 'needle' || repeat('cd', g % 23)
	WHEN 2 THEN 'goo'
	WHEN 3 THEN 'gle' || repeat('x', g % 70)
	WHEN 4 THEN repeat('é', g % 50) || 'n' || repeat('ü', g % 30)
	WHEN 5 THEN ''
	WHEN 6 THEN repeat('y', g % 100) || 'needl'
	WHEN 7 THEN 'eedle' || repeat('z', g % 33) || 'needle'
	ELSE md5(g::text) || md5((g * 7)::text) END
FROM generate_series(1, 5000) g;
ANALYZE vlk;
SET vexec.enable_prefilter = off;
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%needle%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s NOT LIKE ''%needle%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%google%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%n%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%ü%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%éé%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%cdcdcdcdcdcdcdcdcdcdcdcdcdcdcd%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%abababababababababababababababab%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%ababababababababababababababababa%''');
SELECT vexec_check('SELECT id FROM vlk WHERE s LIKE ''%eedle%ne%'' AND id < 200');
-- Every alignment of a final match and a near miss after a full vector.
CREATE TEMP TABLE vtail AS
SELECT repeat('a',i) || CASE WHEN i%2=0 THEN 'aba' ELSE 'aca' END AS s
FROM generate_series(0,129) i;
COPY (SELECT vexec_check('SELECT count(*) FILTER (WHERE s LIKE ''%aba%''),
    count(*) FILTER (WHERE s NOT LIKE ''%aca%'') FROM vtail')) TO STDOUT;
-- Two-byte anchors can touch, but 'aba' is too short for 'ab%ba'.
COPY (SELECT vexec_check($$SELECT count(*) FILTER (WHERE s LIKE 'aa%ba'),
    count(*) FILTER (WHERE s NOT LIKE 'aa%ca'), count(*) FILTER (WHERE s LIKE 'ab%ba') FROM vtail$$)) TO STDOUT;
-- The third byte distinguishes anchors with identical leading pairs.
COPY (SELECT vexec_check($$SELECT count(*) FILTER (WHERE s LIKE 'aaa%aba'),
    count(*) FILTER (WHERE s LIKE 'aaa%aca'), count(*) FILTER (WHERE s LIKE 'aab%aba') FROM vtail$$)) TO STDOUT;
-- All lanes have matching endpoints. Length 32 still overlaps, length
-- 33 can span two different runs and match away from the first lane.
INSERT INTO vtail VALUES (repeat('a',64)), (repeat('a',32) || repeat('b',32));
COPY (SELECT vexec_check($$SELECT
    count(*) FILTER (WHERE s LIKE '%aaaaaaaaaaaaaaabaaaaaaaaaaaaaaaa%'),
    count(*) FILTER (WHERE s LIKE '%aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbbb%'),
    count(*) FILTER (WHERE s LIKE '%aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa%')
    FROM vtail$$)) TO STDOUT;
-- Fixed-width comparisons that overlap, touch, or leave a remainder.
COPY (SELECT vexec_check($$SELECT
    count(*) FILTER (WHERE s LIKE 'aaaa%aaaa'),
    count(*) FILTER (WHERE s LIKE 'aaaaa%bbbbb'),
    count(*) FILTER (WHERE s LIKE 'aabaa%aaaaa'),
    count(*) FILTER (WHERE s LIKE 'aaaaaaaa%bbbbbbbb'),
    count(*) FILTER (WHERE s LIKE 'aaaaaaaab%bbbbbbbbb')
    FROM vtail$$)) TO STDOUT;
DROP TABLE vtail;
SET vexec.batch_varlena_layout = offsets;
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%needle%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%google%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%gle%'' OR s LIKE ''%oog%''');
-- The last selected row precedes several empty words.
COPY (SELECT vexec_check('SELECT count(*) FILTER (WHERE CASE WHEN id IN (1,64,65) THEN s LIKE ''%needle%'' END)
    FROM vlk')) TO STDOUT;
SELECT vexec_check('SELECT sum(id) FROM vlk WHERE s NOT LIKE ''%dle%'' AND id % 3 = 0');
RESET vexec.batch_varlena_layout;
RESET vexec.enable_prefilter;
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%needle%''');
SELECT vexec_check('SELECT count(*) FROM vlk WHERE s LIKE ''%google%''');
DROP TABLE vlk;

-- numerics: the scaled layout's edges, and what it cannot hold
CREATE TABLE vnum (n numeric(18,0), m numeric(38,2), k numeric(10,4), f numeric);
INSERT INTO vnum VALUES (999999999999999999, 999999999999999999999999999999999999.99, 123456.7891, 1.5),
	(-999999999999999999, -1, 'NaN', 'NaN'), (0, 0.01, 0, '-Infinity'), (NULL, NULL, NULL, NULL);
SELECT vexec_check('SELECT n, m, k, f FROM vnum WHERE n > 0 OR m < 1');
SELECT vexec_check('SELECT n + 1, m * 2, k - 1 FROM vnum');
SELECT vexec_check('SELECT n * n FROM vnum');
SELECT vexec_check('SELECT count(*) FROM vnum WHERE k = ''NaN'' OR k > 100');
SELECT vexec_check('SELECT count(*) FROM vnum WHERE f > 1');
SELECT vexec_check('SELECT n = 999999999999999999.0, k = 123456.78910 FROM vnum');
SELECT vexec_check('SELECT n, k, f FROM vnum WHERE n IN (999999999999999999, 0.0, 1, 2, 3, 4, 5, 6, 7)');
SELECT vexec_check('SELECT m FROM vnum WHERE m IN (999999999999999999999999999999999999.990, -1.00, 0.01, 1, 2, 3, 4, 5, 6)');
SELECT vexec_check('SELECT k FROM vnum WHERE k IN (123456.78910, ''NaN'', 0, 1, 2, 3, 4, 5, 6)');
SELECT vexec_check('SELECT f FROM vnum WHERE f IN (1.50, ''NaN'', ''-Infinity'', 1, 2, 3, 4, 5, 6)');
SELECT vexec_check('SELECT f FROM vnum WHERE f NOT IN (1.50, ''NaN'', 1, 2, 3, 4, 5, 6, 7, NULL)');
SET vexec.batch_numeric_layout = varlena;
SELECT vexec_check('SELECT count(*) FROM vs WHERE n IN (0.143, 0.1430, 0.286, 1.000, 1.143, 2, 3.5, 140.143, 141.000)');
RESET vexec.batch_numeric_layout;
SELECT vexec_check('SELECT count(*) FROM vs WHERE n > 100.5 AND n <= 120.25');
SELECT vexec_check('SELECT sum(n * 2), sum(nb - 10::numeric ^ 37), sum(nf + i4) FROM vs');
SELECT vexec_check('SELECT i4::numeric, i8::numeric, i2::numeric FROM vs WHERE id < 3');

-- dates and timestamps: comparisons, their limits, and their fields
CREATE TABLE vdt (d date, ts timestamp);
INSERT INTO vdt VALUES ('infinity', 'infinity'), ('-infinity', '-infinity'),
	('4713-11-24 BC', '4713-11-24 00:00:00 BC'), ('5874897-12-31', '294276-12-31 23:59:59.999999'),
	('294247-01-10', '294247-01-10 04:00:54.775807'), ('2000-01-01', '2000-01-01'),
	('1970-01-01', '1970-01-01'), (NULL, NULL);
SELECT vexec_check('SELECT d, ts FROM vdt WHERE d > ''2000-01-01''');
SELECT vexec_check('SELECT d, ts FROM vdt WHERE ts < ''1999-12-31''');
SELECT vexec_check('SELECT d, ts FROM vdt WHERE d IN (''infinity'', ''-infinity'', ''2000-01-01'', ''5874897-12-31'', ''1970-01-01'', ''2001-01-01'', ''2002-01-01'', ''2003-01-01'', ''2004-01-01'')');
SELECT vexec_check('SELECT d, ts FROM vdt WHERE ts IN (''infinity'', ''2000-01-01'', ''294276-12-31 23:59:59.999999'', ''4713-11-24 00:00:00 BC'', ''1970-01-01'', ''2001-01-01'', ''2002-01-01'', ''2003-01-01'', ''2004-01-01'')');
SELECT vexec_check(format('SELECT d, ts FROM vdt WHERE d = ANY (%L::date[])',
	(SELECT (array_agg(DATE '2001-01-01' + g) || '{infinity,-infinity,2000-01-01,5874897-12-31,1970-01-01}'::date[])::text
	 FROM generate_series(1, 70) g)));
SELECT vexec_check(format('SELECT d, ts FROM vdt WHERE ts = ANY (%L::timestamp[])',
	(SELECT (array_agg(TIMESTAMP '2001-01-01' + g * interval '1 day') ||
			 '{infinity,2000-01-01,"294276-12-31 23:59:59.999999","4713-11-24 00:00:00 BC",1970-01-01}'::timestamp[])::text
	 FROM generate_series(1, 70) g)));
SELECT vexec_check('SELECT d FROM vdt WHERE d < ts');
SELECT vexec_check('SELECT d FROM vdt WHERE d = ''2000-01-01''::timestamp');
SELECT vexec_check('SELECT d::timestamp FROM vdt');
SELECT vexec_check('SELECT ts::date FROM vdt');
-- Microseconds on both sides of midnight, including negative exact days.
CREATE TEMP TABLE vday AS
SELECT i, timestamp '2000-01-01' + i * interval '1 microsecond' AS t
FROM unnest(ARRAY[-86400000001,-86400000000,-86399999999,-1,0,1,86399999999,86400000000]) i;
COPY (SELECT vexec_check('SELECT i,t::date FROM vday')) TO STDOUT;
COPY (SELECT vexec_check('SELECT extract(isoyear FROM t), date_part(''week'',t),
    extract(year FROM t), date_part(''month'',t), extract(day FROM t) FROM vday')) TO STDOUT;
COPY (SELECT vexec_check('SELECT date_part(''dow'',t), extract(isodow FROM t) FROM vday')) TO STDOUT;
COPY (SELECT vexec_check('SELECT extract(doy FROM t::date), date_part(''doy'',t) FROM vday')) TO STDOUT;
-- Remainders on both sides of a minute, with fractional seconds.
INSERT INTO vday VALUES (101, '1999-12-31 23:58:59.999999'), (102, '1999-12-31 23:59:00'),
    (103, '1999-12-31 23:59:00.000001'), (104, '2000-01-01 01:02:03.456789');
COPY (SELECT vexec_check('SELECT i, extract(hour FROM t), extract(minute FROM t),
    extract(second FROM t), date_part(''milliseconds'',t), date_part(''microseconds'',t)
    FROM vday')) TO STDOUT;
-- The last microseconds on either side of int64 Unix time.
INSERT INTO vday VALUES (105, '294247-01-10 04:00:54.775806'), (106, '294247-01-10 04:00:54.775807'),
    (107, '294247-01-10 04:00:54.775808'), (108, 'infinity'), (109, '-infinity'), (110, NULL);
COPY (SELECT vexec_check('SELECT i, extract(epoch FROM t), date_part(''epoch'',t)
    FROM vday')) TO STDOUT;
DROP TABLE vday;
-- Whole batches in one calendar year, mixed with dispersed batches and
-- outliers at the AD/BC boundary, the timestamp limits and infinity.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL TIME ZONE 'UTC';
CREATE TEMP TABLE year_interval AS
SELECT g AS id,
  CASE WHEN g%101=0 THEN NULL
       WHEN g%103=0 THEN 'infinity'::timestamp
       WHEN g%107=0 THEN '-infinity'::timestamp
       WHEN g%109=0 THEN '4714-11-24 00:00:00 BC'::timestamp
       WHEN g%113=0 THEN '294276-12-31 23:59:59.999999'::timestamp
       WHEN g%127=0 THEN '0001-12-31 23:59:59.999999 BC'::timestamp
       WHEN g%131=0 THEN '0001-01-01'::timestamp
       ELSE (ARRAY['4714-11-24 BC'::timestamp,'0001-01-01 BC','0001-01-01',
             '1970-01-01','2024-01-01','294276-01-01'])
               [1+CASE WHEN g<=49152 THEN (g-1)/8192 ELSE g%6 END]
             + (g%17)*interval '1 day'
  END AS ts
FROM generate_series(1,53248) g;
DO $$
DECLARE q text; result text; p jsonb;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT id,date_part(''year'',ts) AS y FROM year_interval',
    'SELECT id,date_part(''year'',ts::timestamptz) AS y FROM year_interval WHERE id%3<>0',
    'SELECT id,CASE WHEN id%101=0 THEN date_part(''year'',ts) ELSE 0 END AS y FROM year_interval',
    'SELECT date_part(''year'',ts) AS y,count(*) FROM year_interval GROUP BY y'
  ] LOOP
    result := vexec_check(q);
    IF result LIKE 'DIFFERS%' OR result LIKE 'ERROR%' THEN RAISE EXCEPTION '%: %',q,result; END IF;
  END LOOP;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) SELECT date_part(''year'',ts) FROM year_interval' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Kernel Steps" ? (@ > 0)') THEN
    RAISE EXCEPTION 'year kernel was not exercised';
  END IF;
END $$;
ROLLBACK;
-- The end of a 400-year cycle, leap and common centuries, BC and date limits.
CREATE TEMP TABLE vcalendar (d date);
INSERT INTO vcalendar VALUES ('4714-11-24 BC'), ('0001-12-31 BC'), ('0001-01-01'),
    ('1900-02-28'), ('1900-03-01'), ('1999-12-31'), ('2000-01-01'), ('2000-02-29'),
    ('2100-03-01'), ('2399-12-31'), ('2400-01-01'), ('5874897-12-31'), (NULL);
COPY (SELECT vexec_check('SELECT d, extract(year FROM d), extract(quarter FROM d),
    extract(month FROM d), extract(day FROM d), extract(doy FROM d),
    extract(decade FROM d), extract(century FROM d), extract(millennium FROM d)
    FROM vcalendar')) TO STDOUT;
-- Week 53 and dates whose ISO year differs from the calendar year.
INSERT INTO vcalendar VALUES ('2015-12-31'), ('2016-01-03'), ('2016-01-04'), ('2018-12-31');
COPY (SELECT vexec_check('SELECT d, extract(isoyear FROM d), extract(week FROM d)
    FROM vcalendar')) TO STDOUT;
-- Both Sunday conventions, including the first seven Julian days.
INSERT INTO vcalendar SELECT date '4714-11-24 BC' + i FROM generate_series(1,6) i;
COPY (SELECT vexec_check('SELECT d, extract(dow FROM d), extract(isodow FROM d)
    FROM vcalendar')) TO STDOUT;
DROP TABLE vcalendar;
-- The last representable day and the first one past the limit.
CREATE TEMP TABLE vcast_dates (d date);
INSERT INTO vcast_dates VALUES ('294276-12-31'), ('294277-01-01'), ('infinity'), ('-infinity'), (NULL);
COPY (SELECT vexec_check('SELECT d::timestamp FROM vcast_dates WHERE d <> ''294277-01-01''')) TO STDOUT;
COPY (SELECT vexec_check('SELECT d::timestamp FROM vcast_dates')) TO STDOUT;
DROP TABLE vcast_dates;
SELECT vexec_check('SELECT extract(year FROM d), extract(dow FROM d), extract(julian FROM d) FROM vdt');
SELECT vexec_check('SELECT extract(year FROM ts), extract(second FROM ts), extract(epoch FROM ts) FROM vdt');
SELECT vexec_check('SELECT date_part(''month'', ts), date_part(''epoch'', ts), date_part(''decade'', ts) FROM vdt');
SELECT vexec_check('SELECT extract(hour FROM d) FROM vdt');
SELECT vexec_check('SELECT count(*) FROM vs WHERE d BETWEEN ''2002-01-01'' AND ''2003-01-01'' AND ts > ''2001-06-01''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE tz < ''2002-01-01 00:00:00+00''');
SELECT vexec_check('SELECT extract(month FROM d), extract(doy FROM ts), extract(isodow FROM ts) FROM vs WHERE id IN (1, 500, 1024, 2999)');

-- other types: bool, uuid, oid, "char", interval
SELECT vexec_check('SELECT count(*) FROM vs WHERE b = true AND c > ''M''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE u > ''80000000-0000-0000-0000-000000000000''');
SELECT vexec_check('SELECT count(*) FROM vs WHERE o < 100 OR o >= 2990');
SELECT vexec_check('SELECT iv, b, u, c FROM vs WHERE id IN (1, 2, 63)');

-- InitPlans, and an InitPlan no row reaches
SELECT vexec_check('SELECT count(*) FROM vs WHERE i4 > (SELECT avg(i4) FROM vs)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE id < 0 AND i4 > (SELECT 1 / (count(*) - count(*))::int4 FROM edge1023)');
SELECT vexec_check('SELECT count(*) FROM vs WHERE id < 3 AND i4 > (SELECT 1 / (count(*) - count(*))::int4 FROM edge1023)');
SELECT vexec_check('SELECT id, (SELECT count(*) FROM edge1023 WHERE a < vs.id) FROM vs WHERE id < 4');

-- rescans: a lateral scan, rescanned for each outer row
SELECT vexec_check('SELECT e.a, s.n FROM edge1023 e, LATERAL (SELECT count(*) AS n FROM vs WHERE vs.id < e.a) s WHERE e.a < 5');
SELECT vexec_check('SELECT e.a FROM edge1023 e WHERE EXISTS (SELECT 1 FROM vs WHERE vs.id = e.a * 1000)');

-- the system columns and a whole row
SELECT vexec_check('SELECT ctid, tableoid::regclass FROM edge1023 WHERE a IN (1, 1023)');
SELECT vexec_check('SELECT e FROM edge1023 e WHERE a < 3');
SELECT vexec_check('SELECT row_to_json(r) FROM vbp r WHERE c IS NOT NULL');

-- a volatile function: every call PostgreSQL makes, in its order, each of
-- the three runs making as many: here the planner puts the cheap qual first
CREATE SEQUENCE vseq;
SELECT vexec_check('SELECT count(*) FROM edge1023 WHERE nextval(''vseq'') > 0 AND a < 10');
SELECT nextval('vseq') - 1 AS calls;
-- and here a dear one second, so that nextval() is called for every row
CREATE FUNCTION vexec_dear(int4) RETURNS bool LANGUAGE plpgsql IMMUTABLE COST 1000 AS
$$ BEGIN RETURN $1 < 10; END $$;
SELECT vexec_check('SELECT count(*) FROM edge1023 WHERE nextval(''vseq'') > 0 AND vexec_dear(a)');
SELECT nextval('vseq') - 28 - 1 AS calls;

-- security: a qual that would fail on a hidden row never sees it
CREATE TABLE vsec (a int4, secret int4);
INSERT INTO vsec SELECT g, g % 4 FROM generate_series(1, 2000) g;
CREATE FUNCTION vexec_leak(int4) RETURNS bool LANGUAGE plpgsql COST 0.0000001 AS
$$ BEGIN IF $1 = 0 THEN RAISE EXCEPTION 'saw a hidden row'; END IF; RETURN true; END $$;
CREATE VIEW vsec_view WITH (security_barrier) AS SELECT * FROM vsec WHERE secret > 0;
SELECT vexec_check('SELECT count(*) FROM vsec_view WHERE vexec_leak(secret)');
ALTER TABLE vsec ENABLE ROW LEVEL SECURITY;
ALTER TABLE vsec FORCE ROW LEVEL SECURITY;
CREATE POLICY vsec_p ON vsec USING (secret > 0);
CREATE ROLE regress_vexec_rls;
GRANT SELECT ON vsec TO regress_vexec_rls;
GRANT EXECUTE ON FUNCTION vexec_check(text), vexec_run(text, text, text), vexec_leak(int4) TO regress_vexec_rls;
SET ROLE regress_vexec_rls;
SELECT vexec_check('SELECT count(*) FROM vsec WHERE vexec_leak(secret)');
RESET ROLE;

-- long and compressed values, and the functions that read their stored form
CREATE TABLE vlong (id int4, s text);
INSERT INTO vlong SELECT g, repeat(md5(g::text), 2000) FROM generate_series(1, 30) g;
INSERT INTO vlong SELECT g, repeat('x', g) FROM generate_series(31, 40) g;
SELECT vexec_check('SELECT id, length(s), pg_column_compression(s) IS NOT NULL FROM vlong WHERE s LIKE ''%a%'' OR id > 35');
SELECT vexec_check('SELECT count(*) FROM vlong WHERE s = repeat(md5(''7''), 2000)');

-- dropped columns, and one added with a default
ALTER TABLE vbp ADD COLUMN w int4 DEFAULT 7;
ALTER TABLE vbp DROP COLUMN v;
SELECT vexec_check('SELECT c, w FROM vbp WHERE w = 7');

-- a kernel's failure on a row the quals removed is no row of PostgreSQL's
-- evaluator: EXPLAIN ANALYZE counts none sent to it
CREATE FUNCTION vexec_sent(q text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE
	l text;
	r text := 'none sent';
BEGIN
	PERFORM set_config('vexec.mode', 'force', true);
	FOR l IN EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF) ' || q LOOP
		IF l LIKE '%Rows Sent to PostgreSQL%' THEN
			r := btrim(l);
		END IF;
	END LOOP;
	RETURN r;
END
$$;
SELECT vexec_check('SELECT id, i2 + 32700::int2 FROM vs WHERE i2 < 50 AND id < 400');
SELECT vexec_sent('SELECT id, i2 + 32700::int2 FROM vs WHERE i2 < 50 AND id < 400');
SELECT vexec_sent('SELECT id FROM vs WHERE i2 < 50 AND 1000 / (i2 - 70) > -100 AND id < 400');

-- CASE, COALESCE and NULLIF as kernels (pg_vector_executor.md §3.22's
-- T5): each WHEN's condition over the rows no condition before it took,
-- each result and the ELSE over the rows that take it, so that what would
-- raise on another row raises only where PostgreSQL computes it; a simple
-- CASE's argument computed once; COALESCE's arguments over the rows still
-- NULL; NULLIF's equality by its kernel.  Every type's result -- fixed,
-- varlena, numeric, bool -- NULLs, nested CASEs, a CASE in a qual, and the
-- aggregate of a CASE a pivot sums.  A projection ends in OFFSET 0:
-- vexec_run() reads the query as a subquery, which PostgreSQL would
-- otherwise pull up into the ROW() it reads the rows as -- a target with
-- no vector form, which PostgreSQL's evaluator computes whole, row by row
SELECT vexec_check('SELECT id, CASE WHEN i4 < 0 THEN -1 WHEN i4 > 0 THEN 1 WHEN i4 = 0 THEN 0 END FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT CASE WHEN id % 3 = 0 THEN t WHEN id % 3 = 1 THEN v ELSE NULL END FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT CASE WHEN b THEN n ELSE n * 2 END, CASE WHEN b IS NULL THEN f8 END FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT id FROM vs WHERE CASE WHEN i2 > 0 THEN b ELSE NOT b END AND id < 500');
SELECT vexec_check('SELECT CASE i2 % 3 WHEN 0 THEN ''zero'' WHEN 1 THEN ''one'' WHEN -1 THEN ''minus'' ELSE ''other'' END AS c, count(*) FROM vs GROUP BY 1');
SELECT vexec_check('SELECT CASE t WHEN ''text 1'' THEN 1 WHEN ''text 2'' THEN 2 END FROM vs WHERE id < 400 OFFSET 0');
SELECT vexec_check('SELECT CASE iv WHEN interval ''5 minutes'' THEN 1 ELSE 0 END FROM vs WHERE id < 10 OFFSET 0');
SELECT vexec_check('SELECT CASE WHEN id < 100 THEN CASE id % 2 WHEN 0 THEN ''e'' ELSE ''o'' END ELSE CASE WHEN b THEN ''big'' END END FROM vs WHERE id < 150 OFFSET 0');
SELECT vexec_check('SELECT CASE i2 % 3 WHEN CASE id % 2 WHEN 0 THEN 1 ELSE 0 END THEN ''same'' WHEN CASE WHEN b THEN -1 END THEN ''minus'' END FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT CASE id % 4 WHEN 0 THEN CASE i2 % 2 WHEN 0 THEN ''e'' WHEN 1 THEN ''o'' END WHEN 1 THEN coalesce(t, ''none'') END FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT CASE WHEN i2 = 0 THEN 0 ELSE 1000 / i2 END FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT CASE WHEN i2 = 5 THEN 1000 / (i2 - 5) ELSE 0 END FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT coalesce(i2, i4, -1), coalesce(t, v, ''none''), coalesce(n, 0) FROM vs WHERE id < 200 OFFSET 0');
SELECT vexec_check('SELECT coalesce(i4, 1000 / (i4 - i4)) FROM vs WHERE i4 IS NOT NULL AND id < 300 OFFSET 0');
SELECT vexec_check('SELECT coalesce(i4, 1000 / (id - id)) FROM vs WHERE id < 1100 OFFSET 0');
SELECT vexec_check('SELECT nullif(i2, 0), nullif(t, ''text 5''), nullif(n, 1.000) FROM vs WHERE id < 300 OFFSET 0');
SELECT vexec_check('SELECT i2 % 7, sum(CASE WHEN t = ''text 3'' THEN n ELSE NULL END), count(CASE WHEN b THEN 1 END), sum(CASE WHEN i4 > 0 THEN i8 ELSE 0 END) FROM vs GROUP BY 1');
-- their steps kernels' where their arguments' are, PostgreSQL's evaluator
-- none; a simple CASE whose condition has no kernel PostgreSQL's whole
CREATE FUNCTION vexec_steps(q text) RETURNS SETOF text
LANGUAGE plpgsql AS $$
DECLARE
	l text;
BEGIN
	PERFORM set_config('vexec.mode', 'force', true);
	FOR l IN EXECUTE 'EXPLAIN (VERBOSE, COSTS OFF) ' || q LOOP
		IF l ~ 'Vec Seq Scan|Fallback Steps' THEN
			RETURN NEXT regexp_replace(btrim(l), ' on .*', '');
		END IF;
	END LOOP;
END
$$;
SELECT vexec_steps('SELECT CASE WHEN i4 < 0 THEN -1 ELSE i4 END, coalesce(i2, 0), nullif(i8, 0), CASE t WHEN ''text 1'' THEN 1 END FROM vs');
SELECT vexec_steps('SELECT CASE iv WHEN interval ''5 minutes'' THEN 1 ELSE 0 END FROM vs');
-- Dense words, mixed NULLs around word boundaries, a short final batch,
-- and a skipped division. Include layouts that need per-row conversion.
DO $$
DECLARE q text; fmt text; ref text;
BEGIN
  SET LOCAL vexec.batch_rows=1024;
  FOREACH q IN ARRAY ARRAY[
    'SELECT id,CASE WHEN id<=1024 THEN i4 WHEN id%2=0 THEN -1 END,
     coalesce(i2,(-1)::int2),nullif(i8,1000000007) FROM vs',
    'SELECT id,i4,nullif(i4,i2),nullif(i2,i4),nullif(f8,f8),
     nullif(nullif(id%7,3),i4) FROM vs OFFSET 0',
    'SELECT id,CASE WHEN id%7=2 THEN nullif(i4%3,i2%3) END,
     nullif(i8,CASE WHEN b THEN i8 END) FROM vs WHERE id%5=2 OFFSET 0',
    'SELECT id,CASE WHEN b THEN f8 ELSE ''-0''::float8 END,
     CASE WHEN i4<1 THEN b ELSE true END,coalesce(t,''?''),coalesce(d,''epoch'') FROM vs',
    'SELECT id,CASE WHEN i2=0 THEN NULL ELSE 17/i2 END,
     CASE WHEN id%2=0 THEN u END FROM vs WHERE id%7=3']
  LOOP
    ref := vexec_run(q,'off','postgres');
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      IF ref LIKE 'ERROR %' OR vexec_run(q,'force',fmt) IS DISTINCT FROM ref THEN
        RAISE EXCEPTION 'conditional result mismatch in % for %',fmt,q;
      END IF;
    END LOOP;
  END LOOP;
END $$;

-- NULLIF over an equality that is not strict, found ahead of pg_catalog's:
-- PostgreSQL calls it on two non-NULL arguments alone, so its evaluator
-- takes the NULLIF whole -- with a kernel's form, a row whose second
-- argument is NULL would be NULL, where PostgreSQL gives the first
CREATE SCHEMA vexec_ops;
CREATE FUNCTION vexec_ops.eq_or_null(int4, int4) RETURNS bool
LANGUAGE sql IMMUTABLE LEAKPROOF CALLED ON NULL INPUT
AS 'SELECT $1 IS NULL OR $2 IS NULL OR $1 OPERATOR(pg_catalog.=) $2';
CREATE OPERATOR vexec_ops.= (LEFTARG = int4, RIGHTARG = int4, FUNCTION = vexec_ops.eq_or_null);
SET search_path = vexec_ops, pg_catalog, public;
SELECT vexec_check('SELECT id, nullif(id, i4) FROM vs WHERE id BETWEEN 1000 AND 1100 OFFSET 0');
SELECT vexec_steps('SELECT nullif(id, i4) FROM vs');
RESET search_path;
DROP OPERATOR vexec_ops.= (int4, int4);
DROP FUNCTION vexec_ops.eq_or_null(int4, int4);
DROP SCHEMA vexec_ops;

DROP POLICY vsec_p ON vsec;
REVOKE ALL ON vsec FROM regress_vexec_rls;
REVOKE ALL ON FUNCTION vexec_check(text), vexec_run(text, text, text), vexec_leak(int4) FROM regress_vexec_rls;
DROP ROLE regress_vexec_rls;
DROP VIEW vsec_view;
DROP TABLE vs, edge1023, edge1024, edge1025, vfl, vco, vbp, vnum, vdt, vsec, vlong;
DROP COLLATION vexec_und;
DROP COLLATION vexec_ci;
DROP SEQUENCE vseq;
DROP FUNCTION vexec_leak(int4);
DROP FUNCTION vexec_dear(int4);
DROP FUNCTION vexec_sent(text);
DROP FUNCTION vexec_steps(text);
DROP FUNCTION vexec_check(text);
DROP FUNCTION vexec_run(text, text, text);
