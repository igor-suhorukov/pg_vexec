-- SPDX-License-Identifier: Apache-2.0
--
-- VecAgg (pg_vector_executor.md §3.8): aggregation, plain and hashed, of
-- every split, against PostgreSQL's own Agg.  Each query runs off and in
-- force mode and its answers are compared row for row: the same rows, the
-- same bits.  Errors are compared as they are raised.

CREATE TABLE at AS
  SELECT g AS id, g % 10 AS k, (g % 7)::int2 AS s, g::int8 * 1000 AS b,
         (g % 13)::numeric(10,2) / 4 AS n, (g % 11)::float8 / 3 AS f,
         ((g % 9) - 4)::float4 / 7 AS r,
         CASE WHEN g % 5 = 0 THEN NULL ELSE 'v' || (g % 17) END AS t,
         g % 3 = 0 AS bo, date '2020-01-01' + (g % 100) AS d,
         timestamp '2020-01-01 00:00' + (g % 50) * interval '1 hour' AS ts,
         CASE WHEN g % 4 = 0 THEN NULL ELSE (g % 23)::numeric END AS u,
         (g % 6)::oid AS o, (g % 19)::money AS m
  FROM generate_series(1, 20000) g;
ALTER TABLE at ADD PRIMARY KEY (id);
CREATE TABLE ae (LIKE at);
ANALYZE at, ae;

-- off and force, compared: 'same' and whether force's plan has a VecAgg.
-- Rows compare as their text, which prints every bit of a float.
CREATE FUNCTION agg_check(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
	n bigint;
	plan text := '';
	r record;
BEGIN
	PERFORM set_config('vexec.mode', 'off', true);
	EXECUTE 'CREATE TEMP TABLE agg_off AS SELECT q::text AS r FROM (' || q || ') q';
	PERFORM set_config('vexec.mode', 'force', true);
	FOR r IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
		plan := plan || r."QUERY PLAN" || E'\n';
	END LOOP;
	EXECUTE 'CREATE TEMP TABLE agg_on AS SELECT q::text AS r FROM (' || q || ') q';
	EXECUTE 'SELECT count(*) FROM ((TABLE agg_off EXCEPT ALL TABLE agg_on) UNION ALL '
		'(TABLE agg_on EXCEPT ALL TABLE agg_off)) d' INTO n;
	DROP TABLE agg_off;
	DROP TABLE agg_on;
	RETURN CASE WHEN n = 0 THEN 'same' ELSE n || ' rows differ' END ||
		CASE WHEN plan ~ 'Vec [A-Za-z ]*Aggregate' THEN ', VecAgg' ELSE ', no VecAgg' END;
END $$;

-- a query's answer or its error, off and in force mode
CREATE FUNCTION agg_error(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
	res text[];
	got text;
	mode text;
BEGIN
	FOREACH mode IN ARRAY ARRAY['off', 'force'] LOOP
		PERFORM set_config('vexec.mode', mode, true);
		BEGIN
			EXECUTE 'SELECT coalesce(string_agg(q::text, '' ''), ''no rows'') FROM (' || q || ') q'
				INTO STRICT got;
			res := res || got;
		EXCEPTION WHEN OTHERS THEN
			res := res || ('ERROR ' || SQLSTATE || ': ' || SQLERRM);
		END;
	END LOOP;
	RETURN CASE WHEN res[1] = res[2] THEN 'both ' || res[1]
		ELSE 'off ' || res[1] || ', force ' || res[2] END;
END $$;

-- an EXPLAIN ANALYZE line of force mode's plan
CREATE FUNCTION agg_explain(q text, pattern text) RETURNS SETOF text LANGUAGE plpgsql AS $$
DECLARE
	r record;
BEGIN
	PERFORM set_config('vexec.mode', 'force', true);
	FOR r IN EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF) ' || q LOOP
		IF r."QUERY PLAN" ~ pattern THEN
			RETURN NEXT regexp_replace(r."QUERY PLAN", '[0-9]+', 'N', 'g');
		END IF;
	END LOOP;
END $$;

SET vexec.mode = force;

-- plain and hashed, every vectorized transition
EXPLAIN (COSTS OFF, VERBOSE)
SELECT count(*), count(t), sum(k), sum(s), sum(b), sum(n), sum(f), sum(r),
       avg(k), avg(s), avg(b), avg(n), avg(f), avg(r), min(id), max(id), min(f), max(r),
       min(t), max(t), min(d), max(ts), bool_and(bo), bool_or(bo), every(bo), min(o), max(m)
FROM at;
SELECT agg_check($$SELECT count(*), count(t), sum(k), sum(s), sum(b), sum(n), sum(f), sum(r),
       avg(k), avg(s), avg(b), avg(n), avg(f), avg(r), min(id), max(id), min(f), max(r),
       min(t), max(t), min(d), max(ts), bool_and(bo), bool_or(bo), every(bo), min(o), max(m)
FROM at$$);
SELECT agg_check($$SELECT k, count(*), count(t), sum(k), sum(s), sum(b), sum(n), sum(f), sum(r),
       avg(k), avg(s), avg(b), avg(n), avg(f), avg(r), min(id), max(id), min(f), max(r),
       min(t), max(t), min(d), max(ts), bool_and(bo), bool_or(bo), every(bo), min(o), max(m)
FROM at GROUP BY k$$);
SELECT agg_check($$SELECT variance(f), stddev(f), var_pop(r), stddev_samp(r), sum(u), avg(u),
       sum(n * 3), avg(n * n) FROM at GROUP BY s$$);
\pset format unaligned
SELECT agg_check($$SELECT k, bit_and(s), bit_and(id), bit_and(b), bit_and(id) FILTER (WHERE false),
       var_pop(s), variance(id), stddev_samp(b), var_pop(b) FILTER (WHERE false),
       covar_pop(f, r), covar_samp(f, r), regr_count(f, r), corr(f, r)
FROM at GROUP BY k$$);
SELECT agg_check($$SELECT bit_and(NULL::int), var_pop(NULL::int),
       var_samp(CASE WHEN k = 0 THEN '-9223372036854775808'::bigint
                     WHEN k = 1 THEN 9223372036854775807::bigint END),
       stddev_pop(id), covar_pop(f, NULL::float8),
       regr_slope(f, CASE WHEN k <> 3 THEN r::float8 END)
FROM at$$);
SELECT agg_check($$SELECT t::name::text, length(t::name), count(*) FROM at GROUP BY 1,2$$);
SELECT agg_check($$SELECT s,k,sum(s),avg(s),count(s),min(s),max(s) FROM at GROUP BY CUBE(k,s)$$);
SELECT agg_check($$SELECT CASE WHEN k < 3 THEN NULL ELSE k * 2 END, count(DISTINCT s), count(DISTINCT k) FROM at GROUP BY 1$$);
SELECT agg_check($$SELECT count(*) FROM at CROSS JOIN LATERAL generate_series(1,k) g$$);
\pset format aligned
-- keys of each kind: bits, bytes, and through the type's functions
SELECT agg_check('SELECT s, d, bo, count(*), sum(id) FROM at GROUP BY s, d, bo');
-- One bytewise grouping key, with both inline and external values.
CREATE TEMP TABLE ag_bytes(i int, t text, b bytea);
ALTER TABLE ag_bytes ALTER COLUMN t SET STORAGE EXTERNAL;
INSERT INTO ag_bytes
  SELECT i, v, convert_to(v,'UTF8')
  FROM (SELECT i, CASE i%31 WHEN 0 THEN NULL WHEN 1 THEN ''
               WHEN 2 THEN repeat('long',900) ELSE 'key'||(i%97) END AS v
        FROM generate_series(1,4099) i) a;
ANALYZE ag_bytes;
DO $$
DECLARE q text; fmt text; result text;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT t,count(*),sum(i) FROM ag_bytes GROUP BY t',
      'SELECT b,count(*),sum(i) FROM ag_bytes GROUP BY b',
      'SELECT t,count(*) FROM ag_bytes WHERE i%3=0 GROUP BY t'
    ] LOOP
      result := agg_check(q);
      IF result IS DISTINCT FROM 'same, VecAgg' THEN
        RAISE EXCEPTION 'byte grouping mismatch in % for %: %',fmt,q,result;
      END IF;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE ag_bytes;
SELECT agg_check('SELECT t, count(*), max(id) FROM at GROUP BY t');
SELECT agg_check('SELECT t COLLATE "C", count(*), min(t COLLATE "C") FROM at GROUP BY 1');
SELECT agg_check('SELECT n, u, count(*), sum(b) FROM at GROUP BY n, u');
SELECT agg_check('SELECT ts, o, count(*), max(m) FROM at GROUP BY ts, o');
-- money has no hash operator class: PostgreSQL's sorted aggregation
SELECT agg_check('SELECT m, count(*) FROM at GROUP BY m');
SELECT agg_check('SELECT f, r, count(*) FROM at GROUP BY f, r');
SELECT agg_check($$SELECT x, count(*) FROM (VALUES (0.0::float8), (-0.0), ('NaN'), ('NaN'),
       ('Infinity'), ('-Infinity'), (NULL), (0.0)) v(x) GROUP BY x$$);
-- expressions over keys and aggregates, HAVING, the first row's columns
SELECT agg_check('SELECT k + 1, sum(id) * 2, avg(f) + max(f) FROM at GROUP BY k HAVING count(*) > 10');
SELECT agg_check('SELECT k % 3, count(*) FROM at GROUP BY k % 3 HAVING sum(id) > 0');
SELECT agg_check('SELECT id, k, t, count(*) FROM at WHERE id < 100 GROUP BY id');
SELECT agg_check('SELECT count(*) FROM at HAVING count(*) > 1');
SELECT agg_check('SELECT count(*) FROM at HAVING count(*) < 1');
SELECT agg_check('SELECT 1 FROM at HAVING sum(k) > 0');
-- M3 (§3.21): a key that is an immutable expression of other keys --
-- columns compared by identity: integers, dates, timestamps, text under a
-- deterministic collation -- makes no group the others do not, and is left
-- out of the hash's keys; the output computes it from them, NULLs and all,
-- HAVING and ORDER BY too.  Kept: a key over a column compared otherwise --
-- a float, a numeric -- or over no other key, or a volatile one
SELECT agg_check('SELECT k, k - 1, k - 2, k - 3, count(*) FROM at GROUP BY 1, 2, 3, 4');
SELECT agg_check('SELECT s, s::int8 * 2, b, b / 1000, count(*), sum(id) FROM at GROUP BY 1, 2, 3, 4');
SELECT agg_check($$SELECT d, extract(year FROM d), ts, date_trunc('day', ts), count(*) FROM at GROUP BY 1, 2, 3, 4$$);
SELECT agg_check($$SELECT t, length(t), upper(t), t || 'x', coalesce(t, 'none'), count(*), min(id) FROM at GROUP BY 1, 2, 3, 4, 5$$);
SELECT agg_check('SELECT k, s, k + s, k * s, count(*) FROM at GROUP BY k, s, k + s, k * s');
SELECT agg_check('SELECT k, k * 2 AS k2, count(*) FROM at GROUP BY 1, 2 HAVING k * 2 > 6 ORDER BY k2 DESC');
SELECT agg_check('SELECT k + 1, k + 2, count(*) FROM at GROUP BY 1, 2');
SELECT agg_check('SELECT f, f * 2, n, n * 2, count(*) FROM at GROUP BY 1, 2, 3, 4');
SELECT agg_check('SELECT k, k + (random() * 0)::int, count(*) FROM at GROUP BY 1, 2');
SELECT agg_explain('SELECT k, k - 1, k - 2, count(*) FROM at GROUP BY 1, 2, 3', 'Group Key|Vec [A-Za-z ]*Aggregate');
SELECT agg_explain('SELECT f, f * 2, count(*) FROM at GROUP BY 1, 2', 'Group Key|Vec [A-Za-z ]*Aggregate');
SET vexec.drop_implied_keys = off;
SELECT agg_explain('SELECT k, k - 1, k - 2, count(*) FROM at GROUP BY 1, 2, 3', 'Group Key');
RESET vexec.drop_implied_keys;
-- F22 (§3.38): the keys M3 leaves out of the hash's, out of the vector
-- scan below too, which then computes none of them -- the aggregation's
-- output computes them from k; with vexec.drop_implied_key_inputs off, and
-- where M3 keeps the keys, the scan computes them as before
SELECT agg_explain('SELECT k, k - 1, k - 2, count(*) FROM at GROUP BY 1, 2, 3', 'Vec Seq Scan|Output');
SELECT agg_check('SELECT k - 2, k, sum(k - 1), count(*) FROM at GROUP BY 1, 2 HAVING max(k - 2) >= 0');
SET vexec.drop_implied_key_inputs = off;
SELECT agg_explain('SELECT k, k - 1, k - 2, count(*) FROM at GROUP BY 1, 2, 3', 'Vec Seq Scan|Output');
RESET vexec.drop_implied_key_inputs;
SET vexec.drop_implied_keys = off;
SELECT agg_explain('SELECT k, k - 1, k - 2, count(*) FROM at GROUP BY 1, 2, 3', 'Vec Seq Scan|Output');
RESET vexec.drop_implied_keys;
-- F20 (§3.38): in auto mode, a grouping of fewer input rows than
-- vexec.min_rows by the estimate is VecAgg's where it reads a vector
-- scan's batches; over rows -- a function's here -- PostgreSQL's as before,
-- and with vexec.enable_agg_below_min_rows off
SET vexec.mode = auto;
EXPLAIN (COSTS OFF) SELECT k, count(*), sum(id) FROM at WHERE b < 300000 GROUP BY k;
SET vexec.enable_agg_below_min_rows = off;
EXPLAIN (COSTS OFF) SELECT k, count(*), sum(id) FROM at WHERE b < 300000 GROUP BY k;
RESET vexec.enable_agg_below_min_rows;
EXPLAIN (COSTS OFF) SELECT x % 3, count(*) FROM generate_series(1, 300) x GROUP BY 1;
SET vexec.mode = force;
-- no rows: a plain aggregation's one row, a hashed one's none
SELECT agg_check('SELECT count(*), sum(id), avg(n), min(t), bool_and(bo), sum(f), variance(r) FROM ae');
SELECT agg_check('SELECT k, count(*) FROM ae GROUP BY k');
SELECT agg_check('SELECT count(*), sum(u), avg(u), max(t) FROM at WHERE u IS NULL');
-- FILTER, through the selection
SELECT agg_check($$SELECT k, count(*) FILTER (WHERE bo), sum(n) FILTER (WHERE id > 50),
       avg(f) FILTER (WHERE t IS NULL), min(t) FILTER (WHERE s > 3), max(b) FILTER (WHERE false)
FROM at GROUP BY k$$);
-- Empty words and batches, a decisive last bit and a later argument error.
CREATE TEMP TABLE agg_flags AS SELECT id,
  CASE WHEN id>4096 THEN id=8193 END AS flag FROM at WHERE id<=8193 ORDER BY id;
DO $$
DECLARE fmt text; q text;
BEGIN
  SET LOCAL vexec.batch_rows=4096;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    q := 'SELECT bool_or(flag),bool_and(flag),bool_or(id=8193),every(id<8193),
            bool_or(flag) FILTER (WHERE id<8193),bool_and(flag) FILTER (WHERE id=8193),
            bool_or(flag) FILTER (WHERE id<=4096),bool_and(flag) FILTER (WHERE id<=4096)
          FROM agg_flags';
    IF agg_check(q) <> 'same, VecAgg' THEN
      RAISE EXCEPTION 'boolean aggregate mismatch in %',fmt;
    END IF;
    IF agg_error('SELECT bool_or(1/(id-8193)=0) FROM agg_flags') <> 'both ERROR 22012: division by zero' THEN
      RAISE EXCEPTION 'boolean aggregate lost argument error in %',fmt;
    END IF;
  END LOOP;
END $$;
DROP TABLE agg_flags;
-- aggregates through fmgr, beside the vectorized ones
SELECT agg_check($$SELECT k, count(*), json_agg(s)::text, array_agg(id)::text IS NOT NULL,
       string_agg(t, ',') IS NOT NULL, max(d), bit_or(id), sum(id)
FROM at WHERE id < 2000 GROUP BY k$$);
SELECT agg_check('SELECT s, sum(interval ''1 hour'' * k), avg(interval ''1 day'' * s), max(t || k) FROM at GROUP BY s');
-- numeric: NaN, the infinities, display scales that differ, more than 38 digits
CREATE TABLE an (g int, x numeric);
INSERT INTO an SELECT g % 4, (g % 97)::numeric / 8 FROM generate_series(1, 5000) g;
INSERT INTO an VALUES (0, 'NaN'), (1, 'Infinity'), (1, '-Infinity'), (2, 'Infinity'),
  (3, 1.123456789), (3, 12345678901234567890123456789012345678901234567890.5),
  (3, -0.000000000000000000000000000000000000000001);
ANALYZE an;
SELECT agg_check('SELECT g, sum(x), avg(x), count(x), min(x), max(x) FROM an GROUP BY g');
SELECT agg_check('SELECT sum(x), avg(x) FROM an');
SELECT g, sum(x), avg(x) FROM an GROUP BY g ORDER BY g;
-- constant arguments: one value for every row
SELECT agg_check($$SELECT max('a'::text COLLATE "C"), min(42), sum(1.5), count(NULL::int),
       bool_or(true) FILTER (WHERE id > 5) FROM at$$);
SELECT agg_check($$SELECT max(foo COLLATE "C") FILTER (WHERE (bar COLLATE "POSIX") > '0')
       FROM (VALUES ('a', 'b')) AS v(foo, bar)$$);
-- a comparison of two constants -- an InitPlan's value and a literal, as a
-- column a storage hands over as one value for every row: one answer for
-- every row
SELECT agg_check($$SELECT count(*) FILTER (WHERE (SELECT 7) = 7), count(*) FILTER (WHERE (SELECT 6) = 7),
       count(*) FILTER (WHERE (SELECT 7::int8) < 9), sum(k) FILTER (WHERE (SELECT 2.5::float8) >= 2.5) FROM at$$);
-- GROUP BY keys the planner proves constant: a grouping on no keys, one
-- group where there are rows and none where there are none
SELECT agg_check('SELECT k, t, count(*) FROM at WHERE k = 3 AND t = ''v3'' GROUP BY k, t');
SELECT agg_check('SELECT k, count(*) FROM at WHERE k = 3 AND id < 0 GROUP BY k');
-- H8: SUM(x + k), an int2 x and an int4 constant no int2 overflows with, as
-- SUM(x) + k * COUNT(x): x read once for every such sum, x + k never
-- computed; a constant past the bound keeps PostgreSQL's x + k, which can
-- raise
EXPLAIN (COSTS OFF, VERBOSE) SELECT sum(s), sum(s + 1), sum(1 + s), sum(s - 3) FROM at;
SELECT agg_check($$SELECT sum(s), sum(s + 1), sum(s + 2), sum(1 + s), sum(s - 3),
       sum(s + 2147450000), sum(s - 2147450000), count(*) FROM at$$);
SELECT agg_check('SELECT k, sum(s + 7), sum(s + 9), avg(s), count(s) FROM at GROUP BY k');
SELECT agg_check('SELECT sum(s + 1) FROM ae');
SELECT agg_check('SELECT sum(s + 1), sum(s + 1) FILTER (WHERE id > 10) FROM at');
SELECT agg_error('SELECT sum(s + 2147483000) FROM at');
-- H7 and H8's kernels, under aggregates: length, octet_length, date_trunc
SELECT agg_check('SELECT k, sum(length(t)), max(char_length(t)), sum(octet_length(t)) FROM at GROUP BY k');
SELECT agg_check($$SELECT date_trunc('minute', ts), count(*), min(date_trunc('hour', ts)),
       max(date_trunc('day', ts)), max(date_trunc('second', ts)) FROM at GROUP BY 1$$);
CREATE TABLE ak (x text, y timestamp);
INSERT INTO ak VALUES ('h' || chr(233) || 'llo', '1999-12-31 23:59:59.999999'),
  ('', '1960-02-29 12:34:56.789'), (NULL, 'infinity'), (repeat(chr(26085), 3), '-infinity'),
  ('plain', NULL), ('a' || chr(128512) || 'b', '2000-01-01 00:00:00');
EXPLAIN (COSTS OFF, VERBOSE) SELECT length(x), date_trunc('minute', y) FROM ak;
SELECT agg_check($$SELECT x, length(x), char_length(x), character_length(x), octet_length(x),
       date_trunc('minute', y), date_trunc('day', y), date_trunc('milliseconds', y),
       date_trunc('hour', y), date_trunc('second', y), date_trunc('microseconds', y),
       date_trunc('month', y) FROM ak$$);
-- W43 (pg_vector_executor.md §3.35): to_timestamp() of a float8 -- an
-- integer's seconds through its cast -- and a timestamptz's fields and
-- truncation under UTC, as kernels: the same rows, an infinity the
-- timestamp's, its errors PostgreSQL's; under another time zone the
-- timestamptz's bind no kernel
CREATE TABLE au (s int8, f float8);
INSERT INTO au VALUES (0, 0), (1373811234, 1373811234.5), (-1, -0.0000005), (NULL, NULL),
  (946684800, 'infinity'), (9007199254, '-infinity'), (2147483647, 1e10), (-62135596800, 253402300799.999999);
CREATE TABLE au_bad (f float8);
INSERT INTO au_bad VALUES (1), ('NaN');
SET TimeZone = 'UTC';
EXPLAIN (COSTS OFF, VERBOSE) SELECT date_trunc('minute', to_timestamp(s)), extract(hour FROM to_timestamp(s)) FROM au;
SELECT agg_check($$SELECT to_timestamp(s), to_timestamp(f), date_trunc('minute', to_timestamp(s)),
       date_trunc('day', to_timestamp(f)), extract(hour FROM to_timestamp(s)), extract(epoch FROM to_timestamp(s)),
       extract(dow FROM to_timestamp(f)), count(*) FROM au GROUP BY 1, 2, 3, 4, 5, 6, 7$$);
SELECT agg_error('SELECT max(to_timestamp(f)) FROM au_bad');
SELECT agg_error('SELECT max(to_timestamp(f * 1e300)) FROM au_bad WHERE f = 1');
SET TimeZone = 'Europe/Moscow';
EXPLAIN (COSTS OFF, VERBOSE) SELECT date_trunc('minute', to_timestamp(s)), extract(hour FROM to_timestamp(s)) FROM au;
SELECT agg_check($$SELECT date_trunc('hour', to_timestamp(s)), extract(hour FROM to_timestamp(s)), count(*)
       FROM au GROUP BY 1, 2$$);
RESET TimeZone;
DROP TABLE au, au_bad;
-- int8 sums past int64, as int128 holds them
SELECT agg_check($$SELECT sum(x), avg(x) FROM (VALUES (9223372036854775807::int8),
       (9223372036854775807), (9223372036854775807), (-1)) v(x)$$);

-- the batch formats
SET vexec.batch_format = arrow;
SELECT agg_check($$SELECT k, count(*), sum(b), sum(n), avg(f), min(t), max(t), min(d), max(ts),
       bool_and(bo) FROM at GROUP BY k$$);
SELECT agg_check('SELECT t, d, count(*), sum(n) FROM at GROUP BY t, d');
RESET vexec.batch_format;
SET vexec.batch_numeric_layout = varlena;
SELECT agg_check('SELECT k, sum(n), avg(n), sum(n * 2), max(n) FROM at GROUP BY k');
RESET vexec.batch_numeric_layout;

-- errors are PostgreSQL's own, from the row PostgreSQL raises them at
SELECT agg_error('SELECT sum(100 / (id % 7)) FROM at');
SELECT agg_error('SELECT k, sum(100 / (id % 7)) FROM at GROUP BY k');
SELECT agg_error('SELECT sum(100 / (id % 7)) FILTER (WHERE id % 7 <> 0) FROM at');
SELECT agg_error('SELECT k, sum(100 / (id % 7)) FILTER (WHERE id % 7 <> 0) FROM at GROUP BY k ORDER BY k');
SELECT agg_error('SELECT sum(f * 1e308) FROM at');
SELECT agg_error('SELECT sum(x) FROM (VALUES (1e308::float8), (1e308), (1)) v(x)');
SELECT agg_error('SELECT k, sum(1e308::float8 + f) FROM at GROUP BY k');
SELECT agg_error('SELECT avg(x) FROM (VALUES (1e308::float8), (1e308)) v(x)');
SELECT agg_error('SELECT sum(x) FROM (VALUES (3.0e38::float4), (3.0e38)) v(x)');
SELECT agg_error('SELECT k, count(*), sum(1e308::float8 * id) FILTER (WHERE id = 9999 OR id = 3) FROM at GROUP BY k ORDER BY k');
-- the error of the first row that raises one, whichever aggregate's
SELECT agg_error('SELECT sum(1e308::float8 * (id % 3)), sum(100 / (id - 5)) FROM at');
SELECT agg_error('SELECT sum(100 / (id - 1)), sum(1e308::float8 * (id % 3)) FROM at');
SELECT agg_error('SELECT k, sum(100 / (id - 1)), sum(1e308::float8 * (id % 3)) FROM at GROUP BY k');
SELECT agg_error('SELECT k, sum(1e308::float8 * (id % 3)), json_agg(100 / (id - 1)) FROM at GROUP BY k');
-- a float sum's own overflow at the second row, before the fifth row's error
SELECT agg_error('SELECT sum(1e308::float8), sum(100 / (id - 5)) FROM at');
SELECT agg_error('SELECT sum(100 / (id - 5)), sum(1e308::float8) FROM at');
SELECT agg_error('SELECT json_agg(100 / (id - 5)), sum(1e308::float8) FROM at');
SELECT agg_error('SELECT sum(1e308::float8), json_agg(100 / (id - 5)) FROM at WHERE id > 3');
-- an InitPlan behind a FILTER runs only where PostgreSQL would run it
SELECT agg_error('SELECT sum(id + (SELECT 1 / (count(*) - count(*))::int FROM ae)) FILTER (WHERE false) FROM at');
SELECT agg_error('SELECT sum(id + (SELECT 1 / (count(*) - count(*))::int FROM ae)) FILTER (WHERE id > 0) FROM at');
SELECT agg_error('SELECT k, sum(id + (SELECT 1 / (count(*) - count(*))::int FROM ae)) FILTER (WHERE id < 0) FROM at GROUP BY k ORDER BY k');

-- volatile arguments and FILTERs, row by row in PostgreSQL's order: each
-- aggregate's argument in turn for a row, a FILTER before its arguments
CREATE SEQUENCE aseq;
SELECT count(*), sum(nextval('aseq')) - sum(nextval('aseq')) AS interleaved,
       max(currval('aseq')) AS calls FROM at;
SELECT k, count(*) FILTER (WHERE nextval('aseq') % 2 = 0), sum(nextval('aseq') % 7)
FROM at GROUP BY k ORDER BY k;
SELECT currval('aseq');
SET vexec.mode = off;
ALTER SEQUENCE aseq RESTART;
SELECT count(*), sum(nextval('aseq')) - sum(nextval('aseq')) AS interleaved,
       max(currval('aseq')) AS calls FROM at;
SELECT k, count(*) FILTER (WHERE nextval('aseq') % 2 = 0), sum(nextval('aseq') % 7)
FROM at GROUP BY k ORDER BY k;
SELECT currval('aseq');
SET vexec.mode = force;

-- spill: past hash_mem, rows of new groups to partitions, read back.  A
-- group's rows come in their input order in each, PostgreSQL's hashed
-- aggregation spilling too, and its float sums are the same bits.
SET work_mem = '64kB';
SET hash_mem_multiplier = 1;
SET enable_sort = off;
SELECT agg_check('SELECT id, count(*), sum(n), max(t) FROM at GROUP BY id');
SELECT agg_check('SELECT id % 5000, t, count(*), avg(f), sum(b) FROM at GROUP BY 1, 2');
SELECT agg_check('SELECT id, json_agg(k)::text FROM at GROUP BY id');
SELECT agg_explain('SELECT id, count(*), sum(n) FROM at GROUP BY id', 'Spill|Vec');
RESET work_mem;
RESET hash_mem_multiplier;
RESET enable_sort;

-- the partial and final pair, under a Gather.  Which rows each worker
-- sums is the workers' race: a float's sum is compared to 10 digits.
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
EXPLAIN (COSTS OFF) SELECT k, count(*), sum(n), avg(f) FROM at GROUP BY k;
SELECT agg_check('SELECT k, count(*), sum(b), avg(b), sum(n), avg(n), min(t), max(d), bool_or(bo) FROM at GROUP BY k');
SELECT agg_check($$SELECT count(*), sum(n), round(avg(f)::numeric, 10), round(variance(f)::numeric, 10),
       max(t), json_agg(k)::text IS NOT NULL FROM at$$);
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;

-- H5: the final stage in each participant too, below the Gather, over a
-- VecRepartition that deals the partial groups out by their keys' hash
-- (exec/vecrepart.c): the Gather receives final groups only.  A group's
-- partial states all meet in one partition, whichever participants made
-- them: sums of integers and numerics are the same bits.
CREATE TABLE ah AS
  SELECT g AS id, (g::int8 * 7919 % 40000)::int AS k, (g % 13)::numeric(10,2) / 4 AS n,
         'v' || (g % 25000) AS t, date '2020-01-01' + (g % 100) AS d
  FROM generate_series(1, 120000) g;
ANALYZE ah;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0.01;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
EXPLAIN (COSTS OFF) SELECT k, count(*), sum(n) FROM ah GROUP BY k;
SELECT agg_check('SELECT k, count(*), sum(id), sum(n), max(t), min(d) FROM ah GROUP BY k');
SELECT agg_check('SELECT t, k % 3, count(*), sum(n) FROM ah GROUP BY 1, 2 HAVING count(*) > 1');
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k', 'Repartition|^ *Partitions:');
-- X9: the partial VecAgg hands its groups up as batches, dealt into the
-- partitions, which hold them as Arrow IPC frames; vexec.enable_motion_frames
-- off, the partitions hold tuples made from the batches
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k', 'Repartition|Input|Partition Format');
SET vexec.enable_motion_frames = off;
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k', 'Repartition|Input|Partition Format');
SELECT agg_check('SELECT k, count(*), sum(id), sum(n), max(t), min(d) FROM ah GROUP BY k');
SELECT agg_check('SELECT t, k % 3, count(*), sum(n) FROM ah GROUP BY 1, 2 HAVING count(*) > 1');
RESET vexec.enable_motion_frames;
-- ordered: sorted in each participant too, under a Gather Merge
EXPLAIN (COSTS OFF) SELECT k, count(*), sum(n) FROM ah GROUP BY k ORDER BY 3 DESC, 1;
SELECT agg_check('SELECT k, count(*), sum(n) FROM ah GROUP BY k ORDER BY 3 DESC, 1 LIMIT 7 OFFSET 3');
-- no worker launched: the leader writes every group, and reads them
SET max_parallel_workers = 0;
SELECT agg_check('SELECT k, count(*), sum(id), sum(n) FROM ah GROUP BY k');
RESET max_parallel_workers;
-- the plan run serially, as a SQL function's last query runs a row at a
-- time (functions.c): no DSM, and the node passes its child's groups on.
-- The function's plan is cached at its first call, in force mode.
CREATE FUNCTION ah_total() RETURNS numeric LANGUAGE sql
  AS 'SELECT sum(c * s) FROM (SELECT k, count(*) c, sum(n) s FROM ah GROUP BY k) x';
EXPLAIN (COSTS OFF) SELECT sum(c * s) FROM (SELECT k, count(*) c, sum(n) s FROM ah GROUP BY k) x;
SELECT ah_total();
SET vexec.mode = off;
SELECT sum(c * s) FROM (SELECT k, count(*) c, sum(n) s FROM ah GROUP BY k) x;
SET vexec.mode = force;
DROP FUNCTION ah_total();
-- rescanned: the Gather a nested loop's inner, the partitions made again
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
EXPLAIN (COSTS OFF) WITH o AS MATERIALIZED (SELECT i FROM generate_series(0, 3) i)
SELECT o.i, count(x.k), sum(x.s) FROM o LEFT JOIN (SELECT k, count(*) c, sum(n) s FROM ah GROUP BY k) x
  ON x.c >= o.i + 2 GROUP BY o.i;
SELECT agg_check($$WITH o AS MATERIALIZED (SELECT i FROM generate_series(0, 3) i)
SELECT o.i, count(x.k), sum(x.s) FROM o LEFT JOIN (SELECT k, count(*) c, sum(n) s FROM ah GROUP BY k) x
  ON x.c >= o.i + 2 GROUP BY o.i$$);
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;
-- C1: the final stage combines the partial states by kernels -- counts,
-- integer sums, avg's arrays, int8's serialized sums, min, max, bool_and
-- -- floats' and numerics' through fmgr
SELECT agg_explain($$SELECT k, count(*), sum(id::int4), avg((id % 100)::int2), avg(id::int8), max(d), bool_or(id > 3)
       FROM ah GROUP BY k$$, 'Aggregate|Transitions:');
SELECT agg_check($$SELECT k % 7, count(*), count(n), sum(id::int4), avg((id % 100)::int2), sum(id::int8),
       avg(id::int8), min(t), max(d), min(id), bool_and(id > 3), bool_or(id > 119990), sum(n), max(k)
       FROM ah GROUP BY 1$$);
-- C2: a first stage under a VecRepartition stops taking new keys past
-- vexec.partial_agg_limit groups, and hands a batch's others on, as
-- partial states the final stage combines: by-reference states, FILTERs,
-- NULL keys
SET vexec.partial_agg_limit = 100;
SELECT agg_check('SELECT k, count(*), sum(id), sum(n), max(t), min(d) FROM ah GROUP BY k');
SELECT agg_check($$SELECT k % 997, count(*) FILTER (WHERE id % 2 = 0), avg(n), min(t), max(t),
       bool_or(d > '2020-03-01') FROM ah GROUP BY 1$$);
SELECT agg_check('SELECT nullif(k % 300, 7), count(*), sum(id) FROM ah GROUP BY 1');
SELECT agg_check('SELECT k % 50, count(DISTINCT t), sum(id) FROM ah GROUP BY 1');
-- (whether a participant's table thaws and is frozen again, F16, is the
-- participants' share of the rows: not shown)
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k', 'Partial|Frozen At|Handed On');
-- the frozen table thaws where the groups it hands on repeat their keys:
-- the leader alone reads ah's 40,000 keys three times over, and thaws once
-- it has handed on 1.5 groups a key; past 50 frequent keys, a key a row,
-- it stays frozen
SET max_parallel_workers = 0;
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k', 'Frozen|Handed On|Thawed');
SELECT agg_check('SELECT k, count(*), sum(id), sum(n), max(t), min(d) FROM ah GROUP BY k');
SELECT agg_check($$SELECT k % 20000, avg(n), min(t), count(*) FILTER (WHERE id % 3 = 0)
       FROM ah GROUP BY 1$$);
CREATE TABLE af AS
  SELECT g AS id, CASE WHEN g % 4 = 0 THEN g ELSE g % 50 END AS c FROM generate_series(1, 120000) g;
ANALYZE af;
SELECT agg_explain('SELECT c, count(*) FROM af GROUP BY c', 'Frozen|Thawed');
SELECT agg_check('SELECT c, count(*), sum(id) FROM af GROUP BY c');
DROP TABLE af;
-- F16 (pg_vector_executor.md §3.37): the thawed table freezes again, for
-- good, at 8 times the bounds it froze at -- 800 groups here -- and a first
-- stage spills nothing: one that fills its memory freezes then, for good
-- (the first stage's lines alone, by their indent)
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k', '^ {20}(Table|Spill|Groups Handed)');
SET work_mem = '64kB';
SET hash_mem_multiplier = 1;
-- four workers planned, none launched: at 64 kB two make the parallel plan
-- cheaper by 2% only, four by 40%
SET max_parallel_workers_per_gather = 4;
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k', '^ {20}(Table|Spill|Groups Handed)');
SELECT agg_check('SELECT k, count(*), sum(id), sum(n), max(t), min(d) FROM ah GROUP BY k');
SET max_parallel_workers_per_gather = 2;
RESET hash_mem_multiplier;
RESET work_mem;
RESET max_parallel_workers;
RESET vexec.partial_agg_limit;
-- D2: a first stage whose every state is one of vexec's own without a
-- pointer packs its groups into the partitions, and the final stage merges
-- them as they lie: counts, integer sums and averages, int8's sums, min and
-- max of by-value types, bool_and and bool_or; keys of bits, bytes and the
-- type's functions, NULL keys, the first row's columns, compressed text
-- among them; in shared memory, or past vexec.repartition_shared_memory in
-- files; a frozen table's batch groups made packed, or, where its rows are
-- groups of their own, each row one with no lookup (the bypass); either
-- stage spilling; no worker; rescanned.  Not where a state holds a pointer
-- the group cannot take: sum(n).  A text's minimum and maximum (F5 of
-- §3.28) are packed by their values' bytes, each group by a copy, never
-- made where it is handed on: a frozen table's batch groups packed as the
-- batch ends, and no bypass
CREATE TABLE ap (id int PRIMARY KEY, k int, t text, big text, n numeric, d date);
INSERT INTO ap
  SELECT g, (g::int8 * 7919 % 30000)::int, CASE WHEN g % 7 = 0 THEN NULL ELSE 'v' || (g % 9000) END,
         repeat(md5((g % 500)::text), 80), (g % 97)::numeric / 8, date '2020-01-01' + (g % 365)
  FROM generate_series(1, 200000) g;
-- big's values, too wide for ANALYZE to count, are 500
ALTER TABLE ap ALTER COLUMN big SET (n_distinct = 500);
CREATE TABLE apk (id int PRIMARY KEY, big text, t text);
INSERT INTO apk
  SELECT g, repeat(md5(g::text), 80), CASE WHEN g % 9 = 0 THEN NULL ELSE 'w' || g END
  FROM generate_series(1, 5000) g;
ANALYZE ap, apk;
SET cpu_operator_cost = 0.25;
SELECT agg_explain($$SELECT k, count(*), sum(id), avg((id % 1000)::int2), sum(id::int8), max(d)
       FROM ap GROUP BY k$$, 'Input|Partition Format');
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ap GROUP BY k', 'Partition Format');
SELECT agg_explain('SELECT k, count(*), min(t) FROM ap GROUP BY k', 'Partition Format');
-- F14 (§3.32): a numeric key packed as its scaled integer
SELECT agg_explain('SELECT n, k % 50, count(*), sum(id) FROM ap GROUP BY 1, 2', 'Partition Format');
SELECT agg_explain($$SELECT s.id, s.big, s.t, count(*), sum(a.k) FROM ap a JOIN apk s ON s.id = a.id % 5000
       GROUP BY s.id$$, 'Repartition|Partition Format');
-- ORDER BY can put a grouping key first even when the output column
-- is later. A partial aggregate's column permutation remains packable.
DO $$
DECLARE q text; p jsonb; budget text;
BEGIN
  FOREACH budget IN ARRAY ARRAY['64MB','0'] LOOP
    PERFORM set_config('vexec.repartition_shared_memory',budget,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT k,d,count(*) n,sum(id) s,avg(id) a FROM ap GROUP BY k,d ORDER BY d,n DESC,k',
      'SELECT k%10 AS k,t,sum(id) s,count(*) n FROM ap GROUP BY 1,t ORDER BY t,n DESC,1'
    ] LOOP
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE projection_ref AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON) '||q INTO p;
      IF NOT jsonb_path_exists(p,'$.** ? (@."Partition Format" == "packed groups")')
        THEN RAISE EXCEPTION 'missing packed projection: %',q; END IF;
      EXECUTE 'CREATE TEMP TABLE projection_got AS '||q;
      SET LOCAL vexec.mode=off;
      IF EXISTS ((TABLE projection_got EXCEPT ALL TABLE projection_ref)
        UNION ALL (TABLE projection_ref EXCEPT ALL TABLE projection_got))
        THEN RAISE EXCEPTION 'packed projection differs: %',q; END IF;
      DROP TABLE projection_ref,projection_got;
    END LOOP;
  END LOOP;
END $$;
CREATE FUNCTION agg_packed() RETURNS SETOF text LANGUAGE sql AS $f$
SELECT agg_check($$SELECT k, count(*), count(t), sum(id), avg((id % 1000)::int2), sum(id::int8),
       avg(id::int8), min(id), max(d), bool_and(id > 5), bool_or(id % 1000 = 0) FROM ap GROUP BY k$$)
UNION ALL
SELECT agg_check('SELECT t, k % 5, count(*), sum(id) FROM ap GROUP BY 1, 2')
UNION ALL
SELECT agg_check('SELECT n, d, count(*), max(id) FROM ap GROUP BY n, d')
UNION ALL
SELECT agg_check('SELECT big, count(*), sum(k), min(d) FROM ap GROUP BY big')
UNION ALL
SELECT agg_check($$SELECT s.id, s.big, s.t, count(*), sum(a.k) FROM ap a JOIN apk s ON s.id = a.id % 5000
       GROUP BY s.id$$)
UNION ALL
SELECT agg_check('SELECT k % 100, count(DISTINCT t), count(*), sum(id) FROM ap GROUP BY 1')
UNION ALL
SELECT agg_check('SELECT k, d, count(*), sum(id), max(id) FROM ap GROUP BY k, d')
UNION ALL
SELECT agg_check('SELECT k % 3000, count(*), min(t), max(t), max(big), min(id) FROM ap GROUP BY 1')
UNION ALL
SELECT agg_check('SELECT k, min(t COLLATE "C"), max(t), count(*) FROM ap GROUP BY k')
UNION ALL
-- F14 (§3.32): a numeric key's groups packed and kept as its scaled
-- integers, the numeric made as a group is projected; one value at two
-- scales, numeric(10,2)'s and numeric(10,4)'s, one group -- shown at one
-- scale, a group's display scale its first row's, which a plan's order
-- chooses
SELECT agg_check('SELECT n, k % 50, count(*), sum(id) FROM ap GROUP BY 1, 2')
UNION ALL
SELECT agg_check($$SELECT (x * 10000)::int8, count(*), sum(id) FROM (SELECT (k % 97)::numeric(10,2) AS x, id FROM ap
       UNION ALL SELECT (k % 97)::numeric(10,4), id FROM ap) v GROUP BY x$$)
$f$;
SELECT agg_packed();
SET vexec.repartition_shared_memory = 0;
SELECT agg_packed();
SET vexec.repartition_shared_memory = '64kB';
SELECT agg_packed();
RESET vexec.repartition_shared_memory;
-- a frozen table whose rows are groups of their own, (k, d)'s, bypassed
SET vexec.partial_agg_limit = 100;
SELECT agg_packed();
SET vexec.partial_agg_bypass = off;
SELECT agg_check('SELECT k, d, count(*), sum(id), max(id) FROM ap GROUP BY k, d');
RESET vexec.partial_agg_bypass;
RESET vexec.partial_agg_limit;
SET work_mem = '64kB';
SELECT agg_packed();
RESET work_mem;
SET max_parallel_workers = 0;
SELECT agg_packed();
RESET max_parallel_workers;
-- F23 (§3.38): the final stage's packed groups scattered into sub-buffers by
-- their hash and merged a run of them at a time, each run's groups handed on
-- before the next -- every query above so, by default -- or, past the
-- memory, merged into one table a window at a time; off, one table of every
-- group as before.  The counts the leader's, alone here
SET vexec.enable_final_subpartitions = off;
SELECT agg_packed();
RESET vexec.enable_final_subpartitions;
SET max_parallel_workers = 0;
SELECT agg_explain('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Sub-buffer');
SET work_mem = '64kB';
SELECT agg_explain('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Sub-buffer');
RESET work_mem;
SET vexec.enable_final_subpartitions = off;
SELECT agg_explain('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Sub-buffer');
RESET vexec.enable_final_subpartitions;
RESET max_parallel_workers;
-- F29 (§3.38): the final stage's sub-buffers hold references to the packed
-- groups where the exchange keeps them -- its chunks, which it gives back
-- once the groups are out -- a file's records copied; a group of keys and
-- states by value, where its run first meets it, the packed group itself --
-- every query above so, by default; off, F23's copies.  The counts the
-- leader's, alone here: integer and text keys' groups the records, a text
-- minimum's groups made; in windows past the memory; the chunks in files
CREATE FUNCTION agg_figure(q text, label text) RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE
	r record;
	v bigint := 0;
BEGIN
	PERFORM set_config('vexec.mode', 'force', true);
	FOR r IN EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF) ' || q LOOP
		IF r."QUERY PLAN" ~ ('^ *' || label || ': ') THEN
			v := v + substring(r."QUERY PLAN" FROM ': ([0-9]+)')::bigint;
		END IF;
	END LOOP;
	RETURN v;
END $$;
SET vexec.enable_final_references = off;
SELECT agg_packed();
RESET vexec.enable_final_references;
SET max_parallel_workers = 0;
SELECT q, agg_figure(q, 'Records Referenced') > 0 AS referenced,
       agg_figure(q, 'Records Made Groups') > 0 AS made_groups,
       agg_figure(q, 'Chunks Kept for References') > 0 AS kept
  FROM (VALUES ('SELECT k, count(*), sum(id), avg((id % 1000)::int2), sum(id::int8), min(id), bool_or(id > 9) FROM ap GROUP BY k'),
               ('SELECT k, d, count(*), max(id) FROM ap GROUP BY k, d'),
               ('SELECT t, count(*), sum(id) FROM ap GROUP BY t'),
               ('SELECT k % 3000, count(*), min(t), max(id) FROM ap GROUP BY 1')) v(q);
SET vexec.enable_final_references = off;
SELECT agg_figure('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Records Referenced') AS referenced;
RESET vexec.enable_final_references;
SET work_mem = '64kB';
SELECT agg_explain('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Sub-buffer Windows');
SELECT agg_figure('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Records Made Groups') > 0 AS made_groups;
SELECT agg_check('SELECT k, count(*), sum(id), max(d) FROM ap GROUP BY k');
SELECT agg_check('SELECT t, k % 5, count(*), sum(id) FROM ap GROUP BY 1, 2');
RESET work_mem;
SET vexec.repartition_shared_memory = 0;
SELECT agg_figure('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Records Referenced') AS referenced,
       agg_figure('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Records Copied') > 0 AS copied;
SELECT agg_check('SELECT k, count(*), sum(id), max(d) FROM ap GROUP BY k');
RESET vexec.repartition_shared_memory;
RESET max_parallel_workers;
SELECT agg_check('SELECT k, d, count(*), sum(id), max(id), bool_and(id > 5) FROM ap GROUP BY k, d');
SELECT agg_check('SELECT k, count(*), sum(id) FROM ap GROUP BY k ORDER BY sum(id) DESC, k LIMIT 9');
SELECT agg_check('SELECT k, count(*), max(d) FROM ap GROUP BY k ORDER BY count(*) DESC, k LIMIT 7');
SELECT agg_check('SELECT k, count(*) FROM ap GROUP BY k HAVING count(*) > 6');
-- F26 (§3.38): a row whose keys -- compared by their bits or bytes -- are
-- the row before's takes that row's group with no lookup: rows in their
-- keys' order, integer, text and NULL keys; a frozen table's batch groups;
-- off, each row looked up.  The counts the leader's, alone
CREATE TABLE ac AS
  SELECT g / 4 AS u, CASE WHEN g % 50 < 8 THEN NULL ELSE 's' || (g / 8) END AS s, g AS x
  FROM generate_series(1, 100000) g;
ANALYZE ac;
SELECT agg_check('SELECT u, count(*), sum(x) FROM ac GROUP BY u');
SELECT agg_check('SELECT u, s, count(*), min(x) FROM ac GROUP BY u, s');
SELECT agg_check('SELECT s, count(*), max(x) FROM ac GROUP BY s');
SET vexec.partial_agg_limit = 100;
SELECT agg_check('SELECT u, s, count(*), min(x) FROM ac GROUP BY u, s');
RESET vexec.partial_agg_limit;
SET max_parallel_workers = 0;
SELECT agg_explain('SELECT u, s, count(*), min(x) FROM ac GROUP BY u, s', 'Row Before');
SET vexec.enable_consecutive_keys = off;
SELECT agg_explain('SELECT u, s, count(*), min(x) FROM ac GROUP BY u, s', 'Row Before');
SELECT agg_check('SELECT u, s, count(*), min(x) FROM ac GROUP BY u, s');
RESET vexec.enable_consecutive_keys;
RESET max_parallel_workers;
DROP TABLE ac;
-- F31 (§3.38): a batch whose rows are of one key -- its key columns' values
-- the first row's, by their bits, bytes or dictionary codes, NULLs alike --
-- takes its group once and its transitions as a plain aggregation's, over
-- the batch at once: integer, text and NULL keys, two keys, a frozen table's
-- batch groups -- a text's bytes where its batch holds them, offsets or
-- views; batches of two keys a row at a time; off, as F26.  The counts the
-- leader's, alone
CREATE TABLE aok AS
  SELECT g / 5000 AS u, 'k' || (g / 7000) AS s, CASE WHEN g / 6000 % 3 = 0 THEN NULL ELSE g / 6000 END AS n,
         g AS x, (g % 1000)::int2 AS y, 'v' || (g / 5000) AS v
  FROM generate_series(1, 100000) g;
ANALYZE aok;
-- With a constant grouping expression even an empty input has to retain
-- GROUP BY semantics. Test dense, sparse and partial final batches.
DO $$
DECLARE q text;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT 42 AS k, count(*) FROM aok GROUP BY 1',
    'SELECT 42 AS k, sum(x), count(*) FILTER (WHERE n IS NULL) FROM aok GROUP BY 1',
    'SELECT 42 AS k, count(*), avg(y) FROM aok WHERE x%3=1 GROUP BY 1',
    'SELECT 42 AS k, count(*) FROM aok WHERE x<0 GROUP BY 1'
  ] LOOP
    IF agg_check(q) <> 'same, VecAgg' THEN
      RAISE EXCEPTION 'constant grouping mismatch for %',q;
    END IF;
  END LOOP;
END $$;
SELECT agg_check('SELECT u, count(*), sum(x), avg(y), min(x), max(y), count(n) FROM aok GROUP BY u');
SELECT agg_check('SELECT s, count(*), sum(x), bool_and(x > 9) FROM aok GROUP BY s');
SELECT agg_check('SELECT n, count(*), sum(x), count(n) FROM aok GROUP BY n');
SELECT agg_check('SELECT u, s, count(*), max(x) FROM aok GROUP BY u, s');
SELECT agg_check('SELECT u % 2, count(*), sum(y) FROM aok GROUP BY 1');
SET max_parallel_workers = 0;
SELECT agg_explain('SELECT u, count(*), sum(x) FROM aok GROUP BY u', 'One Key');
SET vexec.batch_varlena_layout = offsets;
SELECT agg_explain('SELECT u, v, count(*), max(x) FROM aok GROUP BY u, v', 'One Key');
SELECT agg_explain('SELECT v, count(*), sum(x) FROM aok GROUP BY v', 'One Key');
SELECT agg_check('SELECT u, v, count(*), max(x) FROM aok GROUP BY u, v');
SELECT agg_check('SELECT v, s, count(*), sum(x) FROM aok GROUP BY v, s');
RESET vexec.batch_varlena_layout;
SET vexec.enable_one_key_batches = off;
SELECT agg_explain('SELECT u, count(*), sum(x) FROM aok GROUP BY u', 'One Key|Row Before');
SELECT agg_check('SELECT u, count(*), sum(x), avg(y), min(x), max(y), count(n) FROM aok GROUP BY u');
RESET vexec.enable_one_key_batches;
-- F30 (§3.38): a batch's integer keys with no NULL read from their columns --
-- their hashes made over them, a row's keys compared with the row before's
-- by their values, a probe made only for a row looked up; off, a probe a row.
-- Shuffled dense integer keys take their occupied slots with run detection on.
SELECT agg_figure('SELECT x % 1000, count(*), sum(y) FROM aok GROUP BY 1', 'Direct Group Hits') > 0 AS keyed;
SET vexec.enable_key_runs = off;
SELECT agg_figure('SELECT x % 100, y, count(*), max(x) FROM aok GROUP BY 1, 2', 'Batches Keyed by Columns') > 0 AS keyed;
SET vexec.enable_vector_keys = off;
SELECT agg_figure('SELECT x % 1000, count(*), sum(y) FROM aok GROUP BY 1', 'Batches Keyed by Columns') AS keyed;
RESET vexec.enable_vector_keys;
RESET max_parallel_workers;
SELECT agg_check('SELECT x % 1000, count(*), sum(y), avg(y), min(x) FROM aok GROUP BY 1');
SELECT agg_check('SELECT x % 100, y, count(*), max(x) FROM aok GROUP BY 1, 2');
SELECT agg_check('SELECT (x % 50)::int8, (x % 7)::int2, count(*) FROM aok GROUP BY 1, 2');
SELECT agg_check('SELECT n, x % 3, count(*) FROM aok GROUP BY 1, 2');
SET vexec.enable_vector_keys = off;
SELECT agg_check('SELECT x % 1000, count(*), sum(y), avg(y), min(x) FROM aok GROUP BY 1');
RESET vexec.enable_vector_keys;
RESET vexec.enable_key_runs;
DROP TABLE aok;
-- F32 (§3.38): a batch's rows cut into runs of one key before any row is
-- hashed -- integers of each width, F10's scaled numerics, text as offsets and
-- as views, short and past a view's inlined bytes, NULLs, two keys -- each run's
-- first row alone hashed and looked up, a count(*) added by the run's length;
-- rows a qual filtered, C5's bound, a table spilling; off, as F30 and F26.  The
-- counts the leader's, alone: a run's first row and its repeats are the rows
CREATE TABLE ar AS
  SELECT g / 4 AS u, (g / 4)::int8 AS b, (g / 4 % 30000)::int2 AS h,
         CASE WHEN g % 50 < 8 THEN NULL ELSE 's' || (g / 8) END AS s,
         'a key past a view''s inlined bytes ' || (g / 16) AS l,
         timestamp '2020-01-01' + (g / 400) * interval '1 minute' AS ts,
         g AS x, (g % 1000)::int2 AS y
  FROM generate_series(1, 100000) g;
ANALYZE ar;
SET max_parallel_workers = 0;
-- (the first batch's rows the array's decision's, X5's: 1,025 looked up by no run)
SELECT agg_figure('SELECT u, count(*) FROM ar GROUP BY u', 'Key Runs') + 1025 +
       agg_figure('SELECT u, count(*) FROM ar GROUP BY u', 'Rows Taking the Row Before''s Group') AS every_row,
       agg_figure('SELECT u, count(*) FROM ar GROUP BY u', 'Key Runs') + 1025 AS one_run_a_key;
SELECT agg_figure('SELECT u, count(*), sum(x) FROM ar WHERE x % 3 <> 0 GROUP BY u', 'Key Runs') + 1025 +
       agg_figure('SELECT u, count(*), sum(x) FROM ar WHERE x % 3 <> 0 GROUP BY u', 'Rows Taking the Row Before''s Group')
       AS every_row_left;
SELECT agg_figure('SELECT u, count(*), sum(x) FROM ar GROUP BY u', 'Batches Keyed by Runs') > 0 AS by_runs;
SET vexec.batch_varlena_layout = offsets;
SELECT agg_figure('SELECT s, l, count(*) FROM ar GROUP BY s, l', 'Batches Keyed by Runs') > 0 AS by_runs;
SET vexec.batch_varlena_layout = view;
SELECT agg_figure('SELECT s, l, count(*) FROM ar GROUP BY s, l', 'Batches Keyed by Runs') > 0 AS by_runs;
SELECT agg_figure('SELECT s, count(*) FROM ar GROUP BY s', 'Key Runs') +
       agg_figure('SELECT s, count(*) FROM ar GROUP BY s', 'Rows Taking the Row Before''s Group') AS every_text_row;
RESET vexec.batch_varlena_layout;
SELECT agg_figure('SELECT extract(minute FROM ts), u, count(*) FROM ar GROUP BY 1, 2', 'Batches Keyed by Runs') > 0 AS by_runs;
SELECT agg_figure('SELECT u, count(*) FROM ar GROUP BY u LIMIT 7', 'Groups Kept by Hash') AS kept,
       agg_figure('SELECT u, count(*) FROM ar GROUP BY u LIMIT 7', 'Batches Keyed by Runs') > 0 AS by_runs;
SET vexec.enable_key_runs = off;
SELECT agg_figure('SELECT u, count(*), sum(x) FROM ar GROUP BY u', 'Batches Keyed by Runs') AS by_runs,
       agg_figure('SELECT u, count(*), sum(x) FROM ar GROUP BY u', 'Batches Keyed by Columns') > 0 AS by_columns;
RESET vexec.enable_key_runs;
-- F38 (§3.38): C5's table sized by the groups its LIMIT keeps, not the
-- planner's estimate of all of them; off, by the estimate. Sparse keys
-- require buckets rather than the array representation.
SELECT agg_figure('SELECT u*1000003::bigint, count(*) FROM ar GROUP BY 1 LIMIT 7', 'Buckets') <= 2048 AS few_buckets;
SET vexec.enable_topk_table_bound = off;
SELECT agg_figure('SELECT u*1000003::bigint, count(*) FROM ar GROUP BY 1 LIMIT 7', 'Buckets') > 2048 AS many_buckets;
RESET vexec.enable_topk_table_bound;
RESET max_parallel_workers;
CREATE FUNCTION agg_runs() RETURNS SETOF text LANGUAGE sql AS $f$
SELECT agg_check('SELECT u, count(*) FROM ar GROUP BY u')
UNION ALL
SELECT agg_check('SELECT u, count(*), sum(x), avg(y), min(x), max(y), count(s) FROM ar GROUP BY u')
UNION ALL
SELECT agg_check('SELECT b, count(*), sum(y) FROM ar GROUP BY b')
UNION ALL
SELECT agg_check('SELECT h, count(*), sum(y) FROM ar GROUP BY h')
UNION ALL
SELECT agg_check('SELECT u, s, count(*), min(x) FROM ar GROUP BY u, s')
UNION ALL
SELECT agg_check('SELECT s, count(*), max(x) FROM ar GROUP BY s')
UNION ALL
SELECT agg_check('SELECT l, count(*), max(x) FROM ar GROUP BY l')
UNION ALL
SELECT agg_check('SELECT l, s, b, count(*) FROM ar GROUP BY l, s, b')
UNION ALL
SELECT agg_check('SELECT extract(minute FROM ts), u, count(*), sum(y) FROM ar GROUP BY 1, 2')
UNION ALL
SELECT agg_check('SELECT u, count(*), sum(x) FROM ar WHERE x % 3 <> 0 GROUP BY u')
UNION ALL
SELECT agg_check('SELECT s, l, count(*) FROM ar WHERE x % 3 <> 0 GROUP BY s, l')
UNION ALL
SELECT agg_check('SELECT count(*), min(c), max(c) FROM (SELECT u, count(*) AS c FROM ar WHERE u BETWEEN 1 AND 1000 GROUP BY u LIMIT 7) q')
UNION ALL
SELECT agg_check('SELECT count(*), min(c), max(c), sum(z) > 0 FROM (SELECT l, count(*) AS c, sum(x) AS z FROM ar WHERE x BETWEEN 16 AND 16015 GROUP BY l LIMIT 7) q')
$f$;
SELECT agg_runs();
SET vexec.batch_varlena_layout = offsets;
SELECT agg_runs();
SET vexec.batch_varlena_layout = view;
SELECT agg_runs();
RESET vexec.batch_varlena_layout;
SET vexec.partial_agg_limit = 100;
SELECT agg_runs();
RESET vexec.partial_agg_limit;
SET work_mem = '64kB';
SELECT agg_runs();
RESET work_mem;
SET max_parallel_workers = 0;
SELECT agg_runs();
SET work_mem = '64kB';
SELECT agg_runs();
RESET work_mem;
RESET max_parallel_workers;
SET vexec.enable_key_runs = off;
SELECT agg_runs();
RESET vexec.enable_key_runs;
-- F33 (§3.38): a frozen table's bypass measured over the rows it looks up, a
-- run's repeats out of them: keys of five rows each, every run a group of its
-- own, bypassed; off, the repeats among the rows measured, no bypass.  F34's
-- prefetch off, the same answers
CREATE TABLE abr AS SELECT g / 5 AS u, 'k' || (g / 5) AS s, g AS x FROM generate_series(1, 400000) g;
ANALYZE abr;
SET vexec.partial_agg_limit = 100;
SELECT agg_figure('SELECT u, count(*), sum(x) FROM abr GROUP BY u', 'Rows Bypassing the Table') > 0 AS bypassed;
SET vexec.batch_varlena_layout = offsets;
SELECT agg_figure('SELECT s, count(*), max(x) FROM abr GROUP BY s', 'Rows Bypassing the Table') > 0 AS bypassed_text;
SELECT agg_check('SELECT s, count(*), max(x) FROM abr GROUP BY s');
RESET vexec.batch_varlena_layout;
SELECT agg_check('SELECT u, count(*), sum(x) FROM abr GROUP BY u');
SET vexec.enable_bypass_over_runs = off;
SELECT agg_figure('SELECT u, count(*), sum(x) FROM abr GROUP BY u', 'Rows Bypassing the Table') AS not_bypassed;
SELECT agg_check('SELECT u, count(*), sum(x) FROM abr GROUP BY u');
RESET vexec.enable_bypass_over_runs;
SET vexec.enable_pack_prefetch = off;
SELECT agg_check('SELECT u, count(*), sum(x) FROM abr GROUP BY u');
RESET vexec.enable_pack_prefetch;
RESET vexec.partial_agg_limit;
DROP FUNCTION agg_runs();
DROP FUNCTION agg_figure(text, text);
DROP TABLE ar, abr;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT agg_check($$WITH o AS MATERIALIZED (SELECT i FROM generate_series(0, 3) i)
SELECT o.i, count(x.k), sum(x.s) FROM o LEFT JOIN (SELECT k, count(*) c, sum(id) s FROM ap GROUP BY k) x
  ON x.c >= o.i + 6 GROUP BY o.i$$);
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;
-- M3 under the partitions: the partial groups made and packed without the
-- keys the others imply, which the final stage computes from its keys for
-- the groups it hands up; a bound above it ranks them by one
SELECT agg_check('SELECT k, k - 1, k - 2, count(*), sum(id) FROM ap GROUP BY 1, 2, 3');
SELECT agg_check($$SELECT d, d + 1, t, t || '!', count(*), max(id) FROM ap GROUP BY 1, 2, 3, 4$$);
SELECT agg_check('SELECT k, k - 1 AS k1, count(*) FROM ap GROUP BY 1, 2 ORDER BY k1 DESC LIMIT 7');
SELECT agg_check('SELECT k, k - 1 AS k1, sum(id) s FROM ap GROUP BY 1, 2 ORDER BY s DESC, k1 LIMIT 7');
SELECT agg_explain('SELECT k, k - 1, k - 2, count(*), sum(id) FROM ap GROUP BY 1, 2, 3',
                   'Group Key|Partition Key|Partition Format');
-- F22: the parallel scan under the partial stage computes no implied key
SELECT agg_explain('SELECT k, k - 1, k - 2, count(*), sum(id) FROM ap GROUP BY 1, 2, 3',
                   'Parallel Vec Seq Scan|Output:');
-- M1 (§3.21): the suite's server has an exchange area of two blocks
-- (test/vexec/suite.sh), which the partitions above took: a participant's
-- chunks cut from a block where one is free, from a segment of its own
-- where none is.  Each block is given back as its query ends, and after an
-- error in the partial stage or the final one: every block is free between
-- queries.  With vexec.enable_exchange_area off, none is taken
SELECT blocks, block_bytes, free = blocks AS all_free FROM vexec.exchange_area();
SET max_parallel_workers = 0;
SELECT agg_explain('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Exchange Area');
SET vexec.enable_exchange_area = off;
SELECT agg_explain('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Exchange Area');
RESET vexec.enable_exchange_area;
RESET max_parallel_workers;
SELECT agg_error('SELECT k, count(*), sum(1 / (id - 150000)) FROM ap GROUP BY k');
SELECT agg_error('SELECT k, sum(id) / (count(*) - count(*)) FROM ap GROUP BY k');
SELECT free = blocks AS all_free FROM vexec.exchange_area();
SET vexec.enable_exchange_area = off;
SELECT agg_packed();
RESET vexec.enable_exchange_area;
SELECT free = blocks AS all_free FROM vexec.exchange_area();
SET vexec.enable_packed_groups = off;
DO $$
DECLARE p json;
BEGIN
  SET LOCAL vexec.mode = force;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON)
           SELECT k,count(*),sum(id) FROM ap GROUP BY k' INTO p;
  IF p::text !~ '"Frame Preparation Slot Rows": 0' THEN
    RAISE EXCEPTION 'expected slot-free partial states %', p;
  END IF;
END $$;
SELECT agg_explain('SELECT k, count(*), sum(id) FROM ap GROUP BY k', 'Input|Partition Format');
SELECT agg_packed();
RESET vexec.enable_packed_groups;
RESET cpu_operator_cost;
DROP FUNCTION agg_packed();
DROP TABLE ap, apk;
-- C3: a bounded VecSort lends the final VecAgg below it its keys and bound,
-- and the aggregation keeps its n best groups, ranked after HAVING, finishing
-- only those; not where the output holds a volatile function
SELECT agg_check('SELECT k, count(*), sum(n) FROM ah GROUP BY k ORDER BY 3 DESC, 1 LIMIT 7');
SELECT agg_check('SELECT k, avg(n) a FROM ah GROUP BY k HAVING count(*) > 2 ORDER BY a DESC, k LIMIT 5 OFFSET 2');
SELECT agg_check($$SELECT t, sum(id)::float8 / count(*) r FROM ah GROUP BY t ORDER BY r DESC NULLS FIRST, t LIMIT 6$$);
SELECT agg_check($$SELECT k % 1000, min(nullif(id % 13, 0)) m FROM ah GROUP BY 1 ORDER BY m NULLS FIRST, 1 LIMIT 9$$);
SELECT agg_check($$SELECT k % 1000, min(nullif(id % 13, 0)) m FROM ah GROUP BY 1 ORDER BY m ASC NULLS LAST, 1 DESC LIMIT 9$$);
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k ORDER BY 3 DESC, 1 LIMIT 7', 'Finalize|Top N|Ranked');
SELECT agg_explain('SELECT k, count(*) + random() * 0 c FROM ah GROUP BY k ORDER BY 2 DESC, 1 LIMIT 7',
                   'Vec [A-Za-z ]*Aggregate|Top N|Ranked');
-- C5: GROUP BY ... LIMIT n without ORDER BY, whose answer is any n groups:
-- each stage keeps those of the n smallest hashes of their keys and passes
-- over the rows of keys past them, the participants sharing the boundary;
-- the final stage returns only groups within it, each with every one of its
-- rows -- checked against PostgreSQL's whole aggregation
CREATE FUNCTION agg_topk(q text, whole text, keys text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
	r text;
BEGIN
	PERFORM set_config('vexec.mode', 'force', true);
	EXECUTE 'CREATE TEMP TABLE agg_topk_r AS ' || q;
	PERFORM set_config('vexec.mode', 'off', true);
	EXECUTE format('SELECT count(*) || '' returned, '' || count(w.*) || '' whole'' FROM agg_topk_r r '
				   'LEFT JOIN (%s) w ON (%s) IS NOT DISTINCT FROM (%s) AND r::text = w::text',
				   whole, 'ROW(' || regexp_replace(keys, '([a-z]+)', 'r.\1', 'g') || ')',
				   'ROW(' || regexp_replace(keys, '([a-z]+)', 'w.\1', 'g') || ')')
	INTO r;
	DROP TABLE agg_topk_r;
	PERFORM set_config('vexec.mode', 'force', true);
	RETURN r;
END $$;
SELECT agg_topk('SELECT k, count(*), sum(n) FROM ah GROUP BY k LIMIT 7',
                'SELECT k, count(*), sum(n) FROM ah GROUP BY k', 'k');
SELECT agg_topk('SELECT t, k % 3 AS m, count(*), max(id) FROM ah GROUP BY 1, 2 LIMIT 5 OFFSET 3',
                'SELECT t, k % 3 AS m, count(*), max(id) FROM ah GROUP BY 1, 2', 't, m');
SELECT agg_topk('SELECT nullif(k % 5, 0) AS z, count(*) FROM ah GROUP BY 1 LIMIT 3',
                'SELECT nullif(k % 5, 0) AS z, count(*) FROM ah GROUP BY 1', 'z');
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k LIMIT 7', 'Aggregate|Kept by Hash');
SET max_parallel_workers_per_gather = 0;
SELECT agg_topk('SELECT k, count(*), sum(n) FROM ah GROUP BY k LIMIT 7',
                'SELECT k, count(*), sum(n) FROM ah GROUP BY k', 'k');
SELECT agg_explain('SELECT k, count(*), sum(n) FROM ah GROUP BY k LIMIT 7', 'Aggregate|Kept by Hash');
SET max_parallel_workers_per_gather = 2;
-- not under ORDER BY, HAVING, a raising argument, or the setting off
SELECT agg_explain('SELECT k, count(*) FROM ah GROUP BY k ORDER BY k LIMIT 7', 'Kept by Hash');
SELECT agg_explain('SELECT k, count(*) FROM ah GROUP BY k HAVING count(*) > 1 LIMIT 7', 'Kept by Hash');
SELECT agg_explain('SELECT k, sum(100 / (id % 7 + 1)) FROM ah GROUP BY k LIMIT 7', 'Kept by Hash');
SET vexec.enable_group_topk = off;
SELECT agg_explain('SELECT k, count(*) FROM ah GROUP BY k LIMIT 7', 'Kept by Hash');
RESET vexec.enable_group_topk;
DROP FUNCTION agg_topk(text, text, text);
-- vexec.enable_repartition off: the plans without it
SET vexec.enable_repartition = off;
EXPLAIN (COSTS OFF) SELECT k, count(*), sum(n) FROM ah GROUP BY k;
RESET vexec.enable_repartition;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;

-- X10: a subtree of kernels the aggregates' arguments share, computed once
-- a batch -- TPC-H Q1's l_extendedprice * (1 - l_discount) -- and again
-- where an argument asks for other rows, under its FILTER
SELECT agg_check($$SELECT k, sum(n * (1 - n)), sum(n * (1 - n) * (1 + n)), avg(n * (1 - n)),
       sum(n * (1 - n)) FILTER (WHERE id % 3 = 0), count(*) FROM at GROUP BY k$$);
SELECT agg_explain('SELECT k, sum(n * (1 - n)), sum(n * (1 - n) * (1 + n)) FROM at GROUP BY k',
                   'Shared Steps');
SET vexec.enable_shared_exprs = off;
SELECT agg_explain('SELECT k, sum(n * (1 - n)), sum(n * (1 - n) * (1 + n)) FROM at GROUP BY k',
                   'Shared Steps');
RESET vexec.enable_shared_exprs;

-- X5: a table whose keys are all integers in a small range is an array of
-- groups, indexed by the keys (vecagg.c): its range taken from the first
-- batch, half its width again on either side, a slot for NULL.  A key past
-- the range later -- here the rows after the first thousand -- turns it into
-- the hash table; and so does the table's memory, before it spills
CREATE TABLE aa AS
  SELECT g AS id, CASE WHEN g % 97 = 0 THEN NULL ELSE (g % 41 - 20)::int2 END AS k1,
         CASE WHEN g <= 1000 THEN g % 13 ELSE g END::int8 AS k2,
         date '2021-01-01' + g % 30 AS d, (g % 7)::numeric AS n
  FROM generate_series(1, 20000) g;
ANALYZE aa;
SET max_parallel_workers_per_gather = 0;
SELECT agg_check('SELECT k1, count(*), sum(n), min(id) FROM aa GROUP BY k1');
SELECT agg_check('SELECT k1, d, count(*), max(id) FROM aa GROUP BY k1, d');
SELECT agg_explain('SELECT k1, d, count(*), max(id) FROM aa GROUP BY k1, d', 'Group Table');
SELECT agg_check('SELECT k1, k2, count(*), sum(id) FROM aa GROUP BY k1, k2');
SELECT agg_explain('SELECT k1, k2, count(*), sum(id) FROM aa GROUP BY k1, k2', 'Group Table');
SET work_mem = '64kB';
SELECT agg_check('SELECT k2, count(*), sum(id) FROM aa WHERE id <= 1000 OR id % 3 = 0 GROUP BY k2');
SELECT agg_explain('SELECT id % 30000, count(*) FROM aa GROUP BY 1', 'Group Table|Spill Depth');
SELECT agg_check('SELECT id % 30000, count(*) FROM aa GROUP BY 1');
RESET work_mem;
RESET max_parallel_workers_per_gather;

-- C6: a hashed VecAgg's table begins as large as the same node's grew to
-- the last time (exec/aggsizes.c): the planner's estimate of the rows a
-- filter on an expression passes, 0.5%, is 66 times low here.  Off, the
-- sparse integer keys keep this on the hash path where the table grows.
SET max_parallel_workers_per_gather = 0;
SET vexec.remember_agg_sizes = off;
SELECT agg_explain('SELECT id * 19, count(*) FROM ah WHERE id % 3 = 0 GROUP BY 1', 'Vec|Buckets');
SELECT agg_explain('SELECT id * 19, count(*) FROM ah WHERE id % 3 = 0 GROUP BY 1', 'Buckets');
RESET vexec.remember_agg_sizes;
SELECT count(*) FROM agg_explain('SELECT id * 19, count(*) FROM ah WHERE id % 3 = 0 GROUP BY 1', 'Buckets');
SELECT agg_explain('SELECT id * 19, count(*) FROM ah WHERE id % 3 = 0 GROUP BY 1', 'Buckets');
SELECT agg_check('SELECT id * 19, count(*) FROM ah WHERE id % 3 = 0 GROUP BY 1');
RESET max_parallel_workers_per_gather;

-- rescanned: in a correlated subquery, a parameter changing each time
SELECT agg_check($$SELECT o.k, (SELECT count(*) FROM at WHERE at.k = o.k AND at.id < 1000),
       (SELECT sum(b) FROM at WHERE at.s = o.k) FROM (SELECT DISTINCT k FROM at) o$$);
SELECT agg_check($$SELECT o.k, (SELECT max(t) FROM at WHERE at.id % 10 = o.k GROUP BY at.s
       ORDER BY 1 LIMIT 1) FROM (SELECT DISTINCT k FROM at) o$$);

-- rows in from a row node, which is never called past its end: an index
-- scan called again would begin again
CREATE INDEX at_k ON at (k, id);
SET enable_seqscan = off;
SELECT agg_check('SELECT count(*) FROM at WHERE k = 3 AND id < 50');
SELECT agg_check('SELECT k, count(*) FROM at WHERE k IN (3, 4) GROUP BY k');
RESET enable_seqscan;
DROP INDEX at_k;

-- H3: count(DISTINCT x) in two VecAggs: the lower groups by the keys and
-- x, the other aggregates' partial states beside; the upper counts x once a
-- distinct value and combines the others
EXPLAIN (COSTS OFF) SELECT k, count(DISTINCT s), sum(n) FROM at GROUP BY k;
SELECT agg_check('SELECT k, count(DISTINCT s), sum(n), count(*), avg(b), max(t), min(d) FROM at GROUP BY k');
SELECT agg_check('SELECT count(DISTINCT t), count(t), count(*) FROM at');
SELECT agg_check('SELECT k, count(DISTINCT t) FROM at GROUP BY k HAVING count(DISTINCT t) > 3');
SELECT agg_check('SELECT count(DISTINCT u), sum(u) FROM at');
SELECT agg_check('SELECT count(DISTINCT s) FROM ae');
SELECT agg_check('SELECT k, count(DISTINCT s) FROM ae GROUP BY k');
SELECT agg_check('SELECT id % 100, count(DISTINCT k), count(DISTINCT k) + 1 FROM at GROUP BY 1');
-- Separate pair sets with mixed aggregates and empty input.
SELECT agg_check('SELECT k, count(DISTINCT s), count(DISTINCT t), sum(n), count(*) FROM at GROUP BY k');
SELECT agg_check('SELECT count(DISTINCT s), count(DISTINCT t), count(*) FROM ae');
-- A sibling DISTINCT branch has no combine function. Its transition
-- must never be costed as part of the count branch.
CREATE AGGREGATE pg_temp.local_avg(int4) (
  SFUNC = int4_avg_accum, STYPE = int8[], FINALFUNC = int8_avg, INITCOND = '{0,0}');
CREATE AGGREGATE pg_temp.local_count(int4) (
  SFUNC = int8inc_any, STYPE = bigint, INITCOND = '3');
DO $$
BEGIN
  IF agg_check('SELECT count(DISTINCT k), pg_temp.local_avg(DISTINCT k) FROM ae') NOT LIKE 'same%'
     OR agg_check('SELECT pg_temp.local_count(DISTINCT k) FROM at') NOT LIKE 'same%' THEN
    RAISE EXCEPTION 'DISTINCT with a non-combinable aggregate';
  END IF;
END $$;
-- left to PostgreSQL's Agg: any other DISTINCT aggregate, one beside a
-- float's sum, which a second stage would add in another order, ORDER BY in
-- an aggregate, ordered-set aggregates, grouping sets
SELECT agg_check('SELECT k, sum(DISTINCT s) FROM at GROUP BY k');
SELECT agg_check('SELECT k, count(DISTINCT s), avg(f) FROM at GROUP BY k');
SELECT agg_check('SELECT k, count(DISTINCT s), count(DISTINCT t) FROM at GROUP BY k');
EXPLAIN (VEXEC, COSTS OFF) SELECT k, count(DISTINCT s), avg(f) FROM at GROUP BY k;
SELECT agg_check('SELECT k, string_agg(t, '','' ORDER BY id) FROM at GROUP BY k');
SELECT agg_check('SELECT percentile_disc(0.5) WITHIN GROUP (ORDER BY id) FROM at');
SELECT agg_check('SELECT k, s, count(*) FROM at GROUP BY GROUPING SETS ((k), (s))');

-- X1: H3's stages in every participant of a parallel plan.  The lower
-- stage partial, its pairs dealt out by the keys and x (VecRepartition) and
-- combined where they meet; the upper stage partial, a count of the
-- participant's distinct values, which are no other participant's; the
-- counts added above the Gather, or, with keys, in each participant over a
-- second VecRepartition by the keys.  Integer and numeric sums are the
-- same bits whichever participants add them.
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0.01;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 4;
EXPLAIN (COSTS OFF) SELECT count(DISTINCT t) FROM ah;
EXPLAIN (COSTS OFF) SELECT k % 100, count(DISTINCT t), sum(n) FROM ah GROUP BY 1;
SELECT agg_check('SELECT count(DISTINCT t), count(*), sum(n), max(t), min(d) FROM ah');
SELECT agg_check('SELECT k % 100, count(DISTINCT t), sum(n), count(*), avg(id), max(t), min(d) FROM ah GROUP BY 1');
SELECT agg_check('SELECT k % 100, count(DISTINCT t) FROM ah GROUP BY 1 HAVING count(DISTINCT t) > 1190');
SELECT agg_check('SELECT d, count(DISTINCT k), count(DISTINCT k) * 2 FROM ah GROUP BY d');
-- F10 (§3.31): a numeric key of a batch's scaled integers -- a numeric(10,2)
-- column's, extract()'s -- in X1's stages: the partial groups' hashes, which
-- VecRepartition deals them by, hash_numeric()'s, as the stages above
-- compute them from the numerics
SELECT agg_check('SELECT n, count(DISTINCT t), count(*), sum(id) FROM ah GROUP BY n');
SELECT agg_check('SELECT extract(dow FROM d) AS w, n, count(DISTINCT t), sum(n) FROM ah GROUP BY 1, 2');
-- NULL arguments and keys, and an empty input
SELECT agg_check('SELECT t, count(DISTINCT u), count(*), sum(b) FROM at GROUP BY t');
SELECT agg_check('SELECT count(DISTINCT u), sum(u), max(t) FROM at');
SELECT agg_check('SELECT k, count(DISTINCT t) FROM at WHERE id < 0 GROUP BY k');
SELECT agg_check('SELECT count(DISTINCT t), count(*) FROM at WHERE id < 0');
-- ordered with a LIMIT: sorted in each participant too, under a Gather Merge
EXPLAIN (COSTS OFF) SELECT k % 100, count(DISTINCT t) AS u FROM ah GROUP BY 1 ORDER BY u DESC, 1 LIMIT 5;
SELECT agg_check('SELECT k % 100, count(DISTINCT t) AS u FROM ah GROUP BY 1 ORDER BY u DESC, 1 LIMIT 5');
-- no worker launched: the leader deals out every pair and reads them
SET max_parallel_workers = 0;
SELECT agg_check('SELECT k % 100, count(DISTINCT t), sum(n) FROM ah GROUP BY 1');
SELECT agg_check('SELECT count(DISTINCT t), sum(id) FROM ah');
RESET max_parallel_workers;
-- the other aggregates apart (VecAggJoin): H5's pair for them by the keys
-- alone, X1's stages for the DISTINCT one with no other state, the two
-- gathered and joined by their keys -- NULL keys meeting -- the HAVING
-- above; where the pairs are many to a group, d's 100 days over 25,000
-- t's; the same answers either way
SET vexec.enable_agg_split = off;
EXPLAIN (COSTS OFF) SELECT d, count(DISTINCT t), sum(id::numeric), avg(id), count(*) FROM ah GROUP BY d;
RESET vexec.enable_agg_split;
EXPLAIN (COSTS OFF) SELECT d, count(DISTINCT t), sum(id::numeric), avg(id), count(*) FROM ah GROUP BY d;
SELECT agg_check('SELECT d, count(DISTINCT t), sum(id), count(*), avg(id), max(k), sum(n) FROM ah GROUP BY d');
SELECT agg_check($$SELECT d, count(DISTINCT t) AS u, sum(n) FROM ah GROUP BY d
       HAVING count(DISTINCT t) > 1190 AND sum(id) > 0$$);
SELECT agg_check($$SELECT d, count(DISTINCT t) + count(*), min(id) FROM ah GROUP BY d ORDER BY 2 DESC, 1 LIMIT 5$$);
SELECT agg_check('SELECT t, count(DISTINCT id), count(*), sum(b), max(d) FROM at GROUP BY t');
SELECT agg_check('SELECT t, count(DISTINCT id), count(*) FROM at WHERE id < 0 GROUP BY t');
-- These fixed-width states fit inline in the packed groups of one scan.
\pset format unaligned
SELECT count(*) AS split_nodes FROM agg_explain(
  'SELECT t, count(DISTINCT id), count(*), sum(b) FROM at GROUP BY t', 'Aggregate Join');
\pset format aligned
SET max_parallel_workers = 0;
SELECT agg_check('SELECT d, count(DISTINCT t), sum(id), count(*) FROM ah GROUP BY d');
RESET max_parallel_workers;
-- rescanned: the Gather a nested loop's inner, both repartitions' files
-- made again
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
SET enable_memoize = off;
SELECT agg_check($$WITH o AS MATERIALIZED (SELECT i FROM generate_series(0, 3) i)
SELECT o.i, count(x.k), sum(x.c) FROM o LEFT JOIN (SELECT k % 50 AS k, count(DISTINCT t) c FROM ah GROUP BY 1) x
  ON x.c >= o.i + 2398 GROUP BY o.i$$);
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_material;
RESET enable_memoize;
-- vexec.enable_repartition off: H3's stages, serial
SET vexec.enable_repartition = off;
EXPLAIN (COSTS OFF) SELECT count(DISTINCT t) FROM ah;
RESET vexec.enable_repartition;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;

-- F10 (§3.31): extract()'s fields within the day from the time of day --
-- before 2000 and after, an infinity's NULL, date_part()'s floats -- and a
-- numeric key of a batch's scaled integers hashed and compared by them, a
-- group's numeric made once: extract()'s, a numeric(10,3) column's; one value
-- at two display scales, 5 and 5.000000, one group, as numeric_eq() makes it
CREATE TABLE af AS
  SELECT g AS id, timestamp '1999-12-31 22:00' + g * interval '7.123457 seconds' AS ts,
         (g % 37)::numeric(10,3) / 8 AS n3
  FROM generate_series(1, 30000) g
  UNION ALL SELECT 0, 'infinity', NULL
  UNION ALL SELECT -1, '-infinity', 0;
ANALYZE af;
EXPLAIN (COSTS OFF, VERBOSE) SELECT extract(minute FROM ts), count(*) FROM af GROUP BY 1;
SELECT agg_check($$SELECT extract(hour FROM ts), extract(minute FROM ts), count(*), sum(id) FROM af GROUP BY 1, 2$$);
SELECT agg_check($$SELECT extract(second FROM ts), extract(milliseconds FROM ts), extract(microseconds FROM ts),
       count(*), min(id) FROM af GROUP BY 1, 2, 3$$);
SELECT agg_check($$SELECT date_part('hour', ts), date_part('second', ts), date_part('milliseconds', ts),
       count(*) FROM af GROUP BY 1, 2, 3$$);
SELECT agg_check('SELECT n3, count(*), sum(id) FROM af GROUP BY n3');
SELECT agg_check($$SELECT (x * 1000000)::int8, count(*) FROM (SELECT extract(second FROM ts) AS x FROM af
       UNION ALL SELECT extract(minute FROM ts) FROM af) v GROUP BY x$$);
SELECT agg_check($$SELECT (x * 1000)::int8, count(*) FROM (SELECT n3 AS x FROM af
       UNION ALL SELECT (id % 5)::numeric FROM af) v GROUP BY x$$);
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec_test;
RESET client_min_messages;
SELECT count(*) AS keys, count(*) FILTER (WHERE r = 'none') AS none,
       count(*) FILTER (WHERE r NOT IN ('ok', 'none')) AS differ
FROM (SELECT vexec_test.scaled_key(round(v, s), s, o) AS r
      FROM generate_series(0, 18) s,
           (VALUES (0::numeric), (1), (-1), (5), (9999), (10000), (100000000), (123456789.123456789),
                   (-0.0001), (0.5), (12.25), (99999999.99999), (1e-18), (9.223372036854775807),
                   (9223372036854775807), (-9223372036854775808), (1234567890123.4567)) x(v),
           LATERAL (VALUES (round(v, s)), (round(v, s) * 1.000), (round(v, s) + 1), (-round(v, s)),
                           (round(v, s) + 0.000000000000000001), (0), ('NaN'), ('Infinity')) y(o)) z;
-- F14 (§3.32): Q18's shape -- extract()'s minute and another key, nearly
-- every row a group of its own -- in parallel, the first stage frozen and
-- its rows bypassed, each a group packed with its key's scaled integer, the
-- final stage's groups so too, C3's ten projected; a key of scale 6
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
SET vexec.partial_agg_limit = 100;
SELECT agg_check($$SELECT id % 7000, extract(minute FROM ts), count(*) FROM af GROUP BY 1, 2
       ORDER BY 3 DESC, 1, 2 LIMIT 10$$);
SELECT agg_check($$SELECT extract(second FROM ts), count(*), sum(id) FROM af GROUP BY 1$$);
SELECT agg_check($$SELECT extract(minute FROM ts) AS m, count(*) FROM af GROUP BY 1 HAVING count(*) > 400$$);
RESET vexec.partial_agg_limit;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;
DROP TABLE af;

-- explain mode: costed, recorded, never built
SET vexec.mode = explain;
EXPLAIN (COSTS OFF) SELECT k, count(*) FROM at GROUP BY k;

DROP FUNCTION agg_check(text);
DROP FUNCTION agg_error(text);
DROP FUNCTION agg_explain(text, text);
DROP TABLE at, ae, an, ak, ah, aa;
DROP SEQUENCE aseq;
-- The running count and row number share one counter, reset on NULL-safe partition changes.
BEGIN;
CREATE TEMP TABLE running_input AS SELECT i, nullif(i % 11,0) g FROM generate_series(1,5000) i;
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE running_ref AS SELECT i, row_number() OVER w rn, count(*) OVER w ct
  FROM running_input WINDOW w AS (PARTITION BY g ORDER BY i ROWS UNBOUNDED PRECEDING);
SET LOCAL vexec.mode = force;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) SELECT row_number() OVER (PARTITION BY g ORDER BY i) FROM running_input' INTO p;
  IF p::text NOT LIKE '%StreamingWindow%' THEN RAISE EXCEPTION 'expected streaming window'; END IF;
  IF EXISTS (WITH got AS (SELECT i,row_number() OVER w rn,count(*) OVER w ct FROM running_input
                         WINDOW w AS (PARTITION BY g ORDER BY i ROWS UNBOUNDED PRECEDING))
             (TABLE got EXCEPT ALL TABLE running_ref) UNION ALL (TABLE running_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'running window differs'; END IF;
END $$;
ROLLBACK;
-- A growing dense domain extends the initial array in either direction; an outlier falls back.
BEGIN;
CREATE TEMP TABLE dense_keys(k int) USING vexec_test_am;
INSERT INTO dense_keys SELECT CASE WHEN i%71=0 THEN NULL ELSE (i/50)*(1-2*(i%2)) END FROM generate_series(1,16000) i;
SET LOCAL max_parallel_workers_per_gather=0;
DO $$
DECLARE p json;
BEGIN
  SET LOCAL vexec.mode=off;
  CREATE TEMP TABLE dense_ref AS SELECT k,count(*),sum(k) FROM dense_keys GROUP BY k;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT k,count(*),sum(k) FROM dense_keys GROUP BY k' INTO p;
  IF p::text NOT LIKE '%array of %' OR p::text LIKE '%then hashed%' THEN RAISE EXCEPTION 'expected dense array'; END IF;
  IF EXISTS (WITH got AS (SELECT k,count(*),sum(k) FROM dense_keys GROUP BY k)
    (TABLE got EXCEPT ALL TABLE dense_ref) UNION ALL (TABLE dense_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'dense groups differ'; END IF;
  INSERT INTO dense_keys VALUES (2147483647);
  IF (SELECT count(*) FROM (SELECT k FROM dense_keys GROUP BY k) g) <> (SELECT count(*)+1 FROM dense_ref)
  THEN RAISE EXCEPTION 'outlier lost a group'; END IF;
END $$;
ROLLBACK;
-- Later batches introduce new regions inside the proven composite domain.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
CREATE TEMP TABLE bounded_groups(region bigint, status smallint) USING vexec_test_am;
INSERT INTO bounded_groups SELECT 9223372036854775800::bigint + i/8192, (i%8)::smallint
  FROM generate_series(0,65535) i;
DO $$
DECLARE p jsonb;
  q text := 'SELECT region,status,count(*) FROM bounded_groups
    WHERE region BETWEEN 9223372036854775800 AND 9223372036854775807
      AND -1 < status AND status <= 7 GROUP BY region,status';
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE bounded_ref AS ' || q;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) ' || q INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Group Count Array" ? (@ == 81)') THEN
    RAISE EXCEPTION 'expected a bounded multi-key array'; END IF;
  EXECUTE 'CREATE TEMP TABLE bounded_got AS ' || q;
  IF EXISTS ((TABLE bounded_got EXCEPT ALL TABLE bounded_ref) UNION ALL
             (TABLE bounded_ref EXCEPT ALL TABLE bounded_got)) THEN RAISE EXCEPTION 'bounded groups differ'; END IF;
END $$;
ROLLBACK;
-- A bounded frame crosses input batches and restarts at NULL-safe partition boundaries.
BEGIN;
CREATE TEMP TABLE sliding_input AS SELECT i, i/3200 AS g, nullif(i%13,0) AS x FROM generate_series(1,12000)i;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE window_ref AS SELECT i, count(x) OVER w, sum(x) OVER w, count(*) OVER w AS rows
  FROM sliding_input WINDOW w AS (PARTITION BY g ORDER BY i ROWS 63 PRECEDING);
SET LOCAL vexec.mode=force;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT sum(x) OVER (ORDER BY i ROWS 63 PRECEDING) FROM sliding_input' INTO p;
  IF p::text NOT LIKE '%Window Frame Rows%' THEN RAISE EXCEPTION 'missing bounded window'; END IF;
  IF EXISTS (WITH got AS (SELECT i,count(x) OVER w,sum(x) OVER w,count(*) OVER w AS rows FROM sliding_input
                           WINDOW w AS (PARTITION BY g ORDER BY i ROWS 63 PRECEDING))
             (TABLE got EXCEPT ALL TABLE window_ref) UNION ALL (TABLE window_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'bounded window differs'; END IF;
END $$;
ROLLBACK;
-- Expiring extrema, ties, all-NULL frames, and repeated ring wraparound.
BEGIN;
CREATE TEMP TABLE frame_input AS SELECT i, CASE WHEN i > 2400 THEN NULL ELSE i / 800 END AS g,
  CASE WHEN i % 177 < 40 THEN NULL WHEN i % 47 = 0 THEN -2147483648
       WHEN i % 53 = 0 THEN 2147483647 ELSE (i%31)-15 END::integer AS x FROM generate_series(1,4000) i;
DO $$
DECLARE p jsonb;
  q text := 'SELECT i, min(x) OVER w AS lo, max(x) OVER w AS hi, sum(x) OVER w AS total
             FROM frame_input WINDOW w AS (PARTITION BY g ORDER BY i ROWS 31 PRECEDING)';
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE frame_ref AS ' || q;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) ' || q INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Window Frame Rows" ? (@ == 32)') THEN
    RAISE EXCEPTION 'expected streaming frame extrema'; END IF;
  EXECUTE 'CREATE TEMP TABLE frame_got AS ' || q;
  IF EXISTS ((TABLE frame_got EXCEPT ALL TABLE frame_ref) UNION ALL (TABLE frame_ref EXCEPT ALL TABLE frame_got))
    THEN RAISE EXCEPTION 'streaming extrema differ'; END IF;
  IF EXISTS (SELECT FROM (SELECT x, min(x) OVER (ORDER BY i ROWS 0 PRECEDING) AS lo FROM frame_input) f
             WHERE x IS DISTINCT FROM lo) THEN RAISE EXCEPTION 'single row frame differs'; END IF;
  SET LOCAL work_mem='64kB';
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT min(x) OVER (ORDER BY i ROWS 20000 PRECEDING) FROM frame_input' INTO p;
  IF p::text LIKE '%StreamingWindow%' THEN RAISE EXCEPTION 'frame exceeds work_mem'; END IF;
END $$;
ROLLBACK;
-- A bytea bitmap crosses the Gather; overlapping values in different workers
-- and NULL-only groups must count exactly once or zero.
BEGIN;
CREATE TABLE bitmap_input AS SELECT (i % 5)::smallint AS g, CASE WHEN i % 5 = 0 THEN NULL
  WHEN i % 13 = 0 THEN -32768 WHEN i % 17 = 0 THEN 32767 ELSE i % 257 - 128 END::smallint AS x
  FROM generate_series(1,120000) i;
ANALYZE bitmap_input;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE bitmap_ref AS SELECT g,count(DISTINCT x) FROM bitmap_input GROUP BY g;
SET LOCAL vexec.mode=force;
SET LOCAL max_parallel_workers_per_gather=0;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM bitmap_input' INTO p;
  IF p::text NOT LIKE '%smallint distinct bitmap%' THEN RAISE EXCEPTION 'expected distinct bitmap'; END IF;
  IF (SELECT count(DISTINCT x) FROM bitmap_input) <> 259 OR
     (SELECT count(DISTINCT x) FROM bitmap_input WHERE g=9) <> 0
  THEN RAISE EXCEPTION 'plain bitmap count differs'; END IF;
  IF EXISTS (WITH got AS (SELECT g,count(DISTINCT x) FROM bitmap_input GROUP BY g)
    (TABLE got EXCEPT ALL TABLE bitmap_ref) UNION ALL (TABLE bitmap_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'grouped bitmap counts differ'; END IF;
END $$;
SET LOCAL min_parallel_table_scan_size=0;
SET LOCAL parallel_setup_cost=0;
SET LOCAL parallel_tuple_cost=0;
SET LOCAL max_parallel_workers_per_gather=2;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT g,count(DISTINCT x) FROM bitmap_input GROUP BY g' INTO p;
  IF p::text NOT LIKE '%Gather%' OR regexp_count(p::text, 'smallint distinct bitmap') <> 2
  THEN RAISE EXCEPTION 'expected parallel bitmap aggregation'; END IF;
  IF EXISTS (WITH got AS (SELECT g,count(DISTINCT x) FROM bitmap_input GROUP BY g)
    (TABLE got EXCEPT ALL TABLE bitmap_ref) UNION ALL (TABLE bitmap_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'parallel bitmap counts differ'; END IF;
END $$;
SET LOCAL work_mem='64kB';
SET LOCAL max_parallel_workers_per_gather=0;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT x,count(DISTINCT g) FROM bitmap_input GROUP BY x' INTO p;
  IF p::text NOT LIKE '%smallint distinct bitmap%' THEN RAISE EXCEPTION 'expected sparse states'; END IF;
END $$;
-- Understated NDV admits sparse groups. Most then promote after the table
-- is full. Interleaving them exercises disk bitmap eviction and readback.
CREATE TEMP TABLE promote AS SELECT i % 80 AS g,
  CASE WHEN i % 80 < 10 THEN (i % 80)::smallint ELSE (i / 80 % 100)::smallint END AS x
  FROM generate_series(0,15999) i;
ALTER TABLE promote ALTER COLUMN x SET (n_distinct=2);
ANALYZE promote;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT g,count(DISTINCT x) FROM promote GROUP BY g' INTO p;
  IF p::text NOT LIKE '%Distinct Bitmaps Spilled%' THEN RAISE EXCEPTION 'expected dense promotions on disk'; END IF;
  IF (SELECT count(*) FROM (SELECT g,count(DISTINCT x) AS n FROM promote GROUP BY g) q
      WHERE n = CASE WHEN g < 10 THEN 1 ELSE 100 END) <> 80
  THEN RAISE EXCEPTION 'spilled distinct counts differ'; END IF;
END $$;
ROLLBACK;
-- Signed halves, swapped halves and NULL positions remain distinct after spill.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL work_mem='64kB';
CREATE TEMP TABLE pair_input AS SELECT
  CASE WHEN i%17<>0 THEN ((i%4001)-2000)*10103 END AS a,
  CASE WHEN i%19<>0 THEN ((i%4001)-2000)*-20113 END AS b
  FROM generate_series(1,24006) i;
INSERT INTO pair_input VALUES(-2147483648,2147483647),(2147483647,-2147483648),(0,NULL),(NULL,0),(0,0);
ANALYZE pair_input;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE pair_ref AS SELECT a,b,count(*) FROM pair_input GROUP BY a,b;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT a,b,count(*) FROM pair_input GROUP BY a,b' INTO p;
  IF p::text NOT LIKE '%packed int4 pair%' OR p::text NOT LIKE '%Spilled Rows%'
  THEN RAISE EXCEPTION 'expected packed pair and spill'; END IF;
  IF EXISTS (WITH got AS (SELECT a,b,count(*) FROM pair_input GROUP BY a,b)
    (TABLE got EXCEPT ALL TABLE pair_ref) UNION ALL (TABLE pair_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'packed groups differ'; END IF;
END $$;
ROLLBACK;
-- Literal base restrictions bound the int4 distinct bitmap in every worker.
BEGIN;
CREATE TABLE bounded_ids AS SELECT i % 7 AS g,
  CASE WHEN i % 11 <> 0 THEN i % 503 - 251 END AS x FROM generate_series(1,180000) i;
INSERT INTO bounded_ids VALUES (0,2147483647),(0,-2147483648);
ANALYZE bounded_ids;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE bounded_ref AS SELECT g,count(DISTINCT x) FROM bounded_ids
  WHERE -129 < x AND x <= 127 GROUP BY g;
SET LOCAL vexec.mode=force;
SET LOCAL max_parallel_workers_per_gather=0;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM bounded_ids
           WHERE -129 < x AND x <= 127' INTO p;
  IF p::text NOT LIKE '%bounded integer distinct bitmap (32 bytes)%'
  THEN RAISE EXCEPTION 'expected 256-bit distinct state'; END IF;
  IF (SELECT count(DISTINCT x) FROM bounded_ids WHERE x BETWEEN -128 AND 127) <> 256 OR
     (SELECT count(DISTINCT x) FROM bounded_ids WHERE x >= 2147483646) <> 1 OR
     (SELECT count(DISTINCT x) FROM bounded_ids WHERE x < -2147483646) <> 1 OR
     (SELECT count(DISTINCT x) FROM bounded_ids WHERE x BETWEEN 500 AND 501) <> 0
  THEN RAISE EXCEPTION 'bounded integer counts differ'; END IF;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT count(DISTINCT x) FROM bounded_ids
           WHERE x BETWEEN -10 AND 10 OR g=3' INTO p;
  IF p::text LIKE '%bounded integer distinct bitmap%' THEN RAISE EXCEPTION 'unproven bounds'; END IF;
END $$;
SET LOCAL parallel_setup_cost=0;
SET LOCAL parallel_tuple_cost=0;
SET LOCAL min_parallel_table_scan_size=0;
SET LOCAL max_parallel_workers_per_gather=2;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT g,count(DISTINCT x) FROM bounded_ids
           WHERE -129 < x AND x <= 127 GROUP BY g' INTO p;
  IF p::text NOT LIKE '%Gather%' OR regexp_count(p::text, 'bounded integer distinct bitmap') <> 2
  THEN RAISE EXCEPTION 'expected partial and final bounded distinct bitmaps'; END IF;
  IF EXISTS (WITH got AS (SELECT g,count(DISTINCT x) FROM bounded_ids
                          WHERE -129 < x AND x <= 127 GROUP BY g)
    (TABLE got EXCEPT ALL TABLE bounded_ref) UNION ALL (TABLE bounded_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'parallel bounded counts differ'; END IF;
END $$;
ROLLBACK;
-- Count slots cover the proven bigint range, including its upper boundary.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
CREATE TEMP TABLE count_slot_input(k bigint, s smallint) USING vexec_test_am;
INSERT INTO count_slot_input SELECT 9223372036854775807 - (i%1024),
  CASE WHEN i%9=0 THEN NULL ELSE ((i%32768)*2-32768)::smallint END
  FROM generate_series(1,98304) i;
ANALYZE count_slot_input;
DO $$
DECLARE
  q text;
  p jsonb;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT k,count(*) AS n FROM count_slot_input WHERE k>=9223372036854774784 GROUP BY k',
    'SELECT s,count(*) AS n FROM count_slot_input GROUP BY s HAVING count(*)>2'
  ] LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE slot_ref AS '||q;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    IF NOT jsonb_path_exists(p, '$.**."Group Count Array"') THEN
      RAISE EXCEPTION 'missing compact count array'; END IF;
    EXECUTE 'CREATE TEMP TABLE slot_got AS '||q;
    IF EXISTS ((TABLE slot_got EXCEPT ALL TABLE slot_ref) UNION ALL
               (TABLE slot_ref EXCEPT ALL TABLE slot_got)) THEN RAISE EXCEPTION 'compact count differs'; END IF;
    DROP TABLE slot_ref,slot_got;
  END LOOP;
  SET LOCAL work_mem='64kB';
  SET LOCAL hash_mem_multiplier=1;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT s,count(*) FROM count_slot_input GROUP BY s' INTO p;
  IF jsonb_path_exists(p, '$.**."Group Count Array"') THEN RAISE EXCEPTION 'count array exceeds budget'; END IF;
END $$;
ROLLBACK;
-- Both ranks share peer boundaries, including NULLs and ties longer than a batch.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=0;
CREATE TEMP TABLE rank_input AS SELECT i, CASE WHEN i%5=0 THEN NULL ELSE i%3 END AS p,
  NULLIF(i%2,0) AS k, CASE WHEN i%7=0 THEN 'NaN'::float8 ELSE (i%3)::float8 END AS z
  FROM generate_series(1,60000)i;
CREATE TEMP VIEW rank_values AS SELECT i, rank() OVER w AS r, dense_rank() OVER w AS d
  FROM rank_input WINDOW w AS (PARTITION BY p ORDER BY k DESC NULLS LAST,z);
CREATE TEMP TABLE rank_ref AS TABLE rank_values;
SET LOCAL vexec.mode=force;
DO $$
DECLARE plan_doc jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) TABLE rank_values' INTO plan_doc;
  IF NOT jsonb_path_exists(plan_doc,'$.**."Rank Peer Keys" ? (@ == 2)') THEN
    RAISE EXCEPTION 'ordered ranks did not stream'; END IF;
  IF EXISTS ((TABLE rank_ref EXCEPT ALL TABLE rank_values) UNION ALL
             (TABLE rank_values EXCEPT ALL TABLE rank_ref)) THEN
    RAISE EXCEPTION 'peer ranks differ'; END IF;
  IF EXISTS (SELECT FROM (SELECT rank() OVER w AS r,dense_rank() OVER w AS d
                         FROM rank_input WINDOW w AS (PARTITION BY p)) q WHERE r<>1 OR d<>1)
    THEN RAISE EXCEPTION 'rank without order keys differs'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT rank() OVER (ORDER BY i::text) FROM rank_input' INTO plan_doc;
  IF plan_doc::text LIKE '%StreamingWindow%' THEN RAISE EXCEPTION 'unexpected by-reference peer key'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT * FROM (SELECT rank() OVER (PARTITION BY p ORDER BY k) AS r FROM rank_input) q WHERE r<=3' INTO plan_doc;
  IF plan_doc::text LIKE '%StreamingWindow%' THEN RAISE EXCEPTION 'rank run condition lost'; END IF;
  BEGIN
    PERFORM rank() IGNORE NULLS OVER (ORDER BY i) FROM rank_input;
    RAISE EXCEPTION 'rank accepted unsupported null treatment';
  EXCEPTION WHEN feature_not_supported THEN NULL;
  END;
END $$;
ROLLBACK;
-- Scalar counts over the same join share its scan and retain independent filters.
BEGIN;
CREATE TEMP TABLE merge_sales(k int);
CREATE TEMP TABLE merge_hours(k int, h int);
INSERT INTO merge_sales VALUES (1),(1),(2),(3),(NULL);
INSERT INTO merge_hours VALUES (1,8),(1,8),(2,9),(3,NULL);
SET LOCAL vexec.mode=auto;
DO $$
DECLARE q text := 'SELECT * FROM
  (SELECT count(*) a FROM merge_sales s JOIN merge_hours h ON h.k=s.k WHERE h.h<=9) a,
  (SELECT count(*) b FROM merge_sales s JOIN merge_hours h ON h.k=s.k WHERE h.h=8) b,
  (SELECT count(*) c FROM merge_sales s JOIN merge_hours h ON h.k=s.k WHERE h.h=12) c';
  p jsonb; r record;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF regexp_count(p::text,'"Relation Name": "merge_sales"') <> 1
    THEN RAISE EXCEPTION 'expected one fact scan'; END IF;
  EXECUTE q INTO r;
  IF (r.a,r.b,r.c) IS DISTINCT FROM (5::bigint,4::bigint,0::bigint)
    THEN RAISE EXCEPTION 'filtered counts differ'; END IF;
  TRUNCATE merge_sales;
  EXECUTE q INTO r;
  IF (r.a,r.b,r.c) IS DISTINCT FROM (0::bigint,0::bigint,0::bigint)
    THEN RAISE EXCEPTION 'empty counts differ'; END IF;
END $$;
ROLLBACK;
-- ROLLUP combines exact states, including NULL keys and empty grand totals.
BEGIN;
CREATE TEMP TABLE roll_states AS SELECT nullif(i%7,1) AS k, (i%3)::varchar(10) AS b,
  nullif(i%5,3) AS c, CASE WHEN i%7=2 THEN NULL ELSE i END AS x FROM generate_series(1,16000)i;
ANALYZE roll_states;
DO $$
DECLARE q text; p jsonb; differs boolean;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT c,k,b,avg(x) v FROM roll_states GROUP BY ROLLUP(k,b,c)',
    'SELECT b,k,avg(x) v FROM roll_states GROUP BY ROLLUP(k,b)',
    'SELECT k,b,sum(x::numeric/3) v FROM roll_states GROUP BY ROLLUP(k,b)',
    'SELECT k,b,avg(x) v FROM roll_states WHERE x<0 GROUP BY ROLLUP(k,b)']
  LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE roll_ref AS '||q;
    SET LOCAL vexec.mode=auto;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF p::text NOT LIKE '%CTE l2%' AND p::text NOT LIKE '%CTE l3%' THEN RAISE EXCEPTION 'missing cascade'; END IF;
    IF p::text LIKE '%CTE l1%' THEN RAISE EXCEPTION 'short prefix was materialized'; END IF;
    EXECUTE 'CREATE TEMP TABLE roll_got AS '||q;
    SELECT EXISTS ((TABLE roll_got EXCEPT ALL TABLE roll_ref)
      UNION ALL (TABLE roll_ref EXCEPT ALL TABLE roll_got)) INTO differs;
    IF differs THEN RAISE EXCEPTION 'rollup differs'; END IF;
    DROP TABLE roll_ref,roll_got;
  END LOOP;
END $$;
ROLLBACK;
-- Compare exact frequency and bitmap states, including empty buckets and NaN.
BEGIN;
CREATE TEMP TABLE routed_price(k bigint, dense numeric(3,1), sparse numeric(8,2));
INSERT INTO routed_price
SELECT i%6, ((i%1999)-999)::numeric/10, ((i%509)-254)::numeric/100
FROM generate_series(1,24000) g(i);
INSERT INTO routed_price VALUES (1,'NaN','NaN'),(1,'NaN','NaN'),(5,NULL,NULL),(6,NULL,NULL);
ANALYZE routed_price;
DO $$
DECLARE col text; q text; p jsonb; want record; got record;
BEGIN
  FOREACH col IN ARRAY ARRAY['dense','sparse'] LOOP
    q := format('SELECT * FROM
      (SELECT avg(%1$I) a, count(%1$I) n, count(DISTINCT %1$I) d FROM routed_price WHERE k BETWEEN 0 AND 1) a,
      (SELECT avg(%1$I) b, count(%1$I) m, count(DISTINCT %1$I) e FROM routed_price WHERE k BETWEEN 2 AND 4) b,
      (SELECT avg(%1$I) c, count(%1$I) j, count(DISTINCT %1$I) f FROM routed_price WHERE k BETWEEN 6 AND 9) c,
      (SELECT avg(%1$I) h, count(%1$I) u, count(DISTINCT %1$I) z FROM routed_price WHERE k BETWEEN 10 AND 11) d', col);
    SET LOCAL vexec.mode=off;
    EXECUTE q INTO want;
    SET LOCAL vexec.mode=auto;
    EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||q INTO p;
    IF regexp_count(p::text,'"Relation Name": "routed_price"') <> 1 OR
       (col='dense' AND position('bit_or' in p::text)=0) OR
       (col='sparse' AND position('min(' in p::text)=0)
      THEN RAISE EXCEPTION 'missing price layout for %',col; END IF;
    EXECUTE q INTO got;
    IF got::text IS DISTINCT FROM want::text THEN RAISE EXCEPTION 'price states differ for %',col; END IF;
  END LOOP;
  q := 'SELECT * FROM (SELECT count(*) a FROM routed_price WHERE k BETWEEN 0 AND 2) a,
                       (SELECT count(*) b FROM routed_price WHERE k BETWEEN 2 AND 5) b';
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO want;
  SET LOCAL vexec.mode=auto;
  EXECUTE q INTO got;
  IF got IS DISTINCT FROM want THEN RAISE EXCEPTION 'overlapping ranges lost rows'; END IF;
END $$;
ROLLBACK;
-- A qualifying order sum remains weighted by duplicate dimension rows.
BEGIN;
CREATE TEMP TABLE reuse_detail(k int, x numeric(8,2));
CREATE TEMP TABLE reuse_dimension(k int);
INSERT INTO reuse_detail VALUES (1,3.10),(1,2.25),(1,NULL),(2,-3),(3,'NaN'),(NULL,4);
INSERT INTO reuse_dimension VALUES (1),(1),(2),(3),(NULL);
DO $$
DECLARE q text := 'SELECT d.k,sum(f.x) s FROM reuse_dimension d,reuse_detail f
  WHERE d.k IN (SELECT k FROM reuse_detail GROUP BY k HAVING sum(x)>0)
  AND d.k=f.k GROUP BY d.k'; p jsonb;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE reuse_ref AS '||q;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF regexp_count(p::text,'"Relation Name": "reuse_detail"') <> 1
    THEN RAISE EXCEPTION 'expected a single detail scan'; END IF;
  EXECUTE 'CREATE TEMP TABLE reuse_got AS '||q;
  IF EXISTS ((TABLE reuse_ref EXCEPT ALL TABLE reuse_got) UNION ALL
             (TABLE reuse_got EXCEPT ALL TABLE reuse_ref)) THEN RAISE EXCEPTION 'group reuse differs'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||replace(q,'AND d.k=f.k','AND random()<1 AND d.k=f.k') INTO p;
  IF regexp_count(p::text,'"Relation Name": "reuse_detail"') < 2
    THEN RAISE EXCEPTION 'volatile detail filtering was moved'; END IF;
END $$;
ROLLBACK;
-- Float8 grouping uses the native equality and hash of normalized zeros
-- and NaNs, including when groups cross a parallel exchange or spill.
BEGIN;
CREATE TABLE float_keys AS
SELECT g AS id, CASE WHEN g%5=0 THEN g::float8/3 ELSE
  (ARRAY['-Infinity'::float8,'Infinity'::float8,'NaN'::float8,-'NaN'::float8,
    '-0'::float8,'0'::float8,1.5::float8,-1.5::float8,NULL::float8])[1+g%9] END AS x,
  nullif(g%7,0) AS k
FROM generate_series(1,60000) g;
ANALYZE float_keys;
DO $$
DECLARE fmt text; q text; workers int; p jsonb;
BEGIN
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  SET LOCAL min_parallel_table_scan_size=0;
  SET LOCAL work_mem='128kB';
  FOREACH workers IN ARRAY ARRAY[0,2] LOOP
    PERFORM set_config('max_parallel_workers_per_gather',workers::text,true);
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      PERFORM set_config('vexec.batch_format',fmt,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT x,count(*) n,sum(id) s FROM float_keys GROUP BY x',
        'SELECT k,x,count(*) n,sum(id) s FROM float_keys GROUP BY k,x',
        'SELECT x,k,count(*) n FROM float_keys WHERE id%3<>0 GROUP BY x,k'
      ] LOOP
        SET LOCAL vexec.mode=off;
        EXECUTE 'CREATE TEMP TABLE float_ref AS '||q;
        SET LOCAL vexec.mode=force;
        EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
        IF p::text NOT LIKE '%VecAgg%' THEN RAISE EXCEPTION 'missing vector group: %',q; END IF;
        EXECUTE 'CREATE TEMP TABLE float_got AS '||q;
        SET LOCAL vexec.mode=off;
        IF EXISTS ((TABLE float_got EXCEPT ALL TABLE float_ref)
          UNION ALL (TABLE float_ref EXCEPT ALL TABLE float_got))
        THEN RAISE EXCEPTION 'float groups differ in % with % workers: %',fmt,workers,q; END IF;
        DROP TABLE float_ref,float_got;
      END LOOP;
    END LOOP;
  END LOOP;
END $$;
ROLLBACK;
-- Recurring raw keys can have the same SQL group (signed zeros and NaNs).
-- Let a later part of the input grow the table after the cache is in use.
BEGIN;
CREATE TABLE count_cache_keys AS
SELECT g::bigint AS id, nullif(g%7,0)::bigint AS a,
  (ARRAY['-Infinity'::float8,'Infinity'::float8,'NaN'::float8,-'NaN'::float8,
    '-0'::float8,'0'::float8,1.5::float8,-1.5::float8,NULL::float8])[1+g%9] AS b,
  CASE WHEN g>=100000 AND g%3=0 THEN g::float8/3
       ELSE (ARRAY[1::float8,-1::float8,'NaN'::float8,NULL::float8])[1+g%4] END AS c
FROM generate_series(1,200000) g;
ANALYZE count_cache_keys;
DO $$
DECLARE fmt text; q text; workers int; mem text; p jsonb; used bool := false;
BEGIN
  SET LOCAL parallel_setup_cost=0;
  SET LOCAL parallel_tuple_cost=0;
  SET LOCAL min_parallel_table_scan_size=0;
  SET LOCAL enable_sort=off;
  SET LOCAL vexec.partial_agg_limit=500;
  FOREACH workers IN ARRAY ARRAY[0,2] LOOP
    PERFORM set_config('max_parallel_workers_per_gather',workers::text,true);
    FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
      PERFORM set_config('vexec.batch_format',fmt,true);
      FOREACH mem IN ARRAY ARRAY['512kB','64MB'] LOOP
        PERFORM set_config('work_mem',mem,true);
        FOREACH q IN ARRAY ARRAY[
          'SELECT a,b,count(*) n FROM count_cache_keys GROUP BY a,b',
          'SELECT a,b,c,count(*) n FROM count_cache_keys GROUP BY a,b,c',
          'SELECT b,c,count(*) n FROM count_cache_keys WHERE id%3<>0 GROUP BY b,c',
          'SELECT a,b,c,count(*) FILTER (WHERE id%2=0) n FROM count_cache_keys GROUP BY a,b,c'
        ] LOOP
          SET LOCAL vexec.mode=off;
          EXECUTE 'CREATE TEMP TABLE cache_ref AS '||q;
          SET LOCAL vexec.mode=force;
          EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) '||q INTO p;
          IF p::text LIKE '%Count Group Cache Hits%' THEN used:=true; END IF;
          IF q LIKE '%FILTER%' AND p::text LIKE '%Count Group Cache Hits%' THEN
            RAISE EXCEPTION 'cache took a filtered count';
          END IF;
          EXECUTE 'CREATE TEMP TABLE cache_got AS '||q;
          SET LOCAL vexec.mode=off;
          IF EXISTS ((TABLE cache_ref EXCEPT ALL TABLE cache_got)
            UNION ALL (TABLE cache_got EXCEPT ALL TABLE cache_ref))
          THEN RAISE EXCEPTION 'cached groups differ in %, % workers, %: %',fmt,workers,mem,q; END IF;
          DROP TABLE cache_ref,cache_got;
        END LOOP;
      END LOOP;
    END LOOP;
  END LOOP;
  IF NOT used THEN RAISE EXCEPTION 'group cache was not exercised'; END IF;
  SET LOCAL vexec.mode=force;
  SET LOCAL vexec.enable_vector_keys=off;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT a,b,count(*) FROM count_cache_keys GROUP BY a,b' INTO p;
  IF p::text LIKE '%Count Group Cache Hits%' THEN RAISE EXCEPTION 'group cache stayed enabled'; END IF;
END $$;
ROLLBACK;
-- Within-batch constant float key, including new groups and non-bin values.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_sort=off;
CREATE TABLE count_bins AS
SELECT CASE WHEN i%15001=0 THEN -1 WHEN i%13001=0 THEN 32
            WHEN i%17=0 THEN NULL ELSE i%9 END::bigint AS a,
       CASE WHEN i>60000 THEN 'NaN'::float8 ELSE (i/30000)::float8 END AS b
FROM generate_series(1,65537) i;
ANALYZE count_bins;
DO $$
DECLARE q text; p jsonb;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT a,b,count(*) FROM count_bins GROUP BY a,b',
    'SELECT b,a,count(*) FROM count_bins WHERE a IS NULL OR a<>4 GROUP BY b,a'
  ] LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE bin_ref AS '||q;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) '||q INTO p;
    IF p::text NOT LIKE '%Count Histogram Rows%' THEN
      RAISE EXCEPTION 'histogram not exercised for %',q;
    END IF;
    EXECUTE 'CREATE TEMP TABLE bin_got AS '||q;
    SET LOCAL vexec.mode=off;
    IF EXISTS ((TABLE bin_ref EXCEPT ALL TABLE bin_got)
      UNION ALL (TABLE bin_got EXCEPT ALL TABLE bin_ref))
    THEN RAISE EXCEPTION 'histogram counts differ for %',q; END IF;
    DROP TABLE bin_ref,bin_got;
  END LOOP;
END $$;
ROLLBACK;
-- Dense batches can gather existing int8 groups in input order. Late
-- groups, a NULL key and a wide range exercise the regular path as well.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_sort=off;
CREATE TABLE array_avg AS
SELECT CASE WHEN i=65535 THEN '-9223372036854775808'::bigint
            WHEN i=65536 THEN '9223372036854775807'::bigint
            WHEN i%11=0 THEN NULL WHEN i=40000 THEN 15 ELSE i%8-3 END::bigint k,
       CASE WHEN i%13<>0 THEN (i%137-60)::float8/17 END x
FROM generate_series(1,65537) i;
ANALYZE array_avg;
DO $$
DECLARE q text; p jsonb;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT k,avg(x) FROM array_avg GROUP BY k',
    'SELECT k,avg(x) FILTER (WHERE x>0) FROM array_avg GROUP BY k',
    'SELECT k,variance(x) FROM array_avg WHERE x IS NOT NULL GROUP BY k'
  ] LOOP
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE avg_ref AS '||q;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,TIMING OFF,FORMAT JSON) '||q INTO p;
    IF q LIKE '%avg(x) FROM%' AND p::text NOT LIKE '%Direct Group Hits%' THEN
      RAISE EXCEPTION 'no direct group hits for %',q;
    END IF;
    EXECUTE 'CREATE TEMP TABLE avg_got AS '||q;
    SET LOCAL vexec.mode=off;
    IF EXISTS ((TABLE avg_ref EXCEPT ALL TABLE avg_got)
      UNION ALL (TABLE avg_got EXCEPT ALL TABLE avg_ref))
    THEN RAISE EXCEPTION 'array aggregation differs for %',q; END IF;
    DROP TABLE avg_ref,avg_got;
  END LOOP;
END $$;
ROLLBACK;
