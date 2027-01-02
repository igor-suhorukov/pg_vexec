-- SPDX-License-Identifier: Apache-2.0
--
-- VecHashJoin (pg_vector_executor.md §3.8): hash joins -- inner, left,
-- semi, anti and right -- against PostgreSQL's own HashJoin.  Each query runs
-- off and in force mode and its answers are compared row for row; errors
-- are compared as they are raised.

CREATE TABLE jo AS
  SELECT g AS id, g % 100 AS k, (g % 50)::int2 AS s, g::int8 % 300 AS b,
         (g % 13)::numeric(10,2) / 4 AS n, (g % 11)::float8 / 3 AS f,
         CASE WHEN g % 7 = 0 THEN NULL ELSE 'v' || (g % 37) END AS t,
         date '2020-01-01' + (g % 40) AS d,
         CASE WHEN g % 9 = 0 THEN NULL ELSE g % 250 END AS nk,
         g % 5 = 0 AS bo
  FROM generate_series(1, 6000) g;
CREATE TABLE ji AS
  SELECT g AS id, g % 120 AS k, (g % 60)::int8 AS s, (g % 300)::int4 AS b,
         (g % 17)::numeric(10,2) / 4 AS n, (g % 13)::float8 / 3 AS f,
         CASE WHEN g % 11 = 0 THEN NULL ELSE 'v' || (g % 41) END AS t,
         date '2020-01-01' + (g % 60) AS d,
         CASE WHEN g % 8 = 0 THEN NULL ELSE g % 300 END AS nk,
         repeat('x', g % 50) AS pad
  FROM generate_series(1, 2500) g;
CREATE TABLE je (LIKE ji);
ANALYZE jo, ji, je;

-- off and force, compared: 'same' and whether force's plan has a VecHashJoin.
-- Rows compare as their text, which prints every bit of a float.
CREATE FUNCTION join_check(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
	n bigint;
	plan text := '';
	r record;
BEGIN
	PERFORM set_config('vexec.mode', 'off', true);
	EXECUTE 'CREATE TEMP TABLE join_off AS SELECT q::text AS r FROM (' || q || ') q';
	PERFORM set_config('vexec.mode', 'force', true);
	FOR r IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
		plan := plan || r."QUERY PLAN" || E'\n';
	END LOOP;
	EXECUTE 'CREATE TEMP TABLE join_on AS SELECT q::text AS r FROM (' || q || ') q';
	EXECUTE 'SELECT count(*) FROM ((TABLE join_off EXCEPT ALL TABLE join_on) UNION ALL '
		'(TABLE join_on EXCEPT ALL TABLE join_off)) d' INTO n;
	DROP TABLE join_off;
	DROP TABLE join_on;
	RETURN CASE WHEN n = 0 THEN 'same' ELSE n || ' rows differ' END ||
		CASE WHEN plan ~ 'Vec Hash [A-Za-z ]*Join' THEN ', VecHashJoin' ELSE ', no VecHashJoin' END;
END $$;

-- a query's answer or its error, off and in force mode
CREATE FUNCTION join_error(q text) RETURNS text LANGUAGE plpgsql AS $$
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

-- EXPLAIN ANALYZE lines of force mode's plan, numbers masked
CREATE FUNCTION join_explain(q text, pattern text) RETURNS SETOF text LANGUAGE plpgsql AS $$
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

-- the join types, each a VecHashJoin, its sides vector scans
EXPLAIN (COSTS OFF) SELECT jo.id, ji.b FROM jo JOIN ji ON jo.id = ji.id;
EXPLAIN (COSTS OFF) SELECT jo.id, ji.b FROM jo LEFT JOIN ji ON jo.id = ji.id;
EXPLAIN (COSTS OFF) SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND ji.id > jo.id);
EXPLAIN (COSTS OFF) SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k);
EXPLAIN (COSTS OFF, VERBOSE) SELECT jo.id, ji.t FROM jo JOIN ji ON jo.k = ji.k AND jo.id < ji.id;

SELECT join_check('SELECT jo.id, jo.t, ji.id, ji.t FROM jo JOIN ji ON jo.id = ji.id');
SELECT join_check('SELECT jo.id, jo.t, ji.id, ji.t FROM jo LEFT JOIN ji ON jo.id = ji.id');
SELECT join_check('SELECT jo.id, jo.t, ji.id, ji.t FROM jo RIGHT JOIN ji ON jo.id = ji.id');
SELECT join_check('SELECT jo.* FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k)');
SELECT join_check('SELECT jo.* FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k)');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.k = ji.k');
SELECT join_check('SELECT jo.id, ji.id FROM jo LEFT JOIN ji ON jo.k = ji.k');
SELECT join_check('SELECT jo.id, ji.id FROM jo RIGHT JOIN ji ON jo.k = ji.k');

-- NULL keys meet no row: dropped from an inner join, null-extended by an
-- outer join, kept by an anti join, at the end where PostgreSQL 19 keeps
-- them aside
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.nk = ji.nk');
SELECT join_check('SELECT jo.id, ji.id FROM jo LEFT JOIN ji ON jo.nk = ji.nk');
SELECT join_check('SELECT jo.id, ji.id FROM jo RIGHT JOIN ji ON jo.nk = ji.nk');
SELECT join_check('SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.nk = jo.nk)');
SELECT join_check('SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.nk = jo.nk)');
SELECT join_check('SELECT jo.id, ji.id FROM jo FULL JOIN ji ON jo.nk = ji.nk');

-- keys of each kind: integers of other widths, bits, bytes, and through the
-- operators' own functions; several keys
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.s = ji.s');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.b = ji.b');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.d = ji.d AND jo.k = ji.k');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.t = ji.t');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.t COLLATE "C" = ji.t');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.t::varchar = ji.t::varchar');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.n = ji.n');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.f = ji.f');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.t::bytea = ji.t::bytea AND jo.s = ji.s');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.bo = (ji.id % 5 = 0) AND jo.k = ji.k');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON (jo.t || jo.k) = (ji.t || ji.k)');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.k + 1 = ji.k AND jo.d = ji.d - 1');
SELECT join_check($$SELECT x.v, y.v FROM (VALUES (0.0::float8), (-0.0), ('NaN'), ('NaN'),
       ('Infinity'), (NULL), (1)) x(v) JOIN (VALUES (-0.0::float8), ('NaN'), (0.0), (NULL),
       ('-Infinity'), ('Infinity')) y(v) ON x.v = y.v$$);
SELECT join_check($$SELECT x.v, y.v FROM (VALUES ('a '::bpchar), ('a'), ('b  '), (NULL)) x(v)
       JOIN (VALUES ('a  '::char(3)), ('b'), ('c')) y(v) ON x.v = y.v$$);
SELECT join_check($$SELECT x.v, y.v FROM (VALUES (1::numeric), (1.0), (1.00), ('NaN'), (2.5))
       x(v) JOIN (VALUES (1.000::numeric), ('NaN'), (2.50), (3)) y(v) ON x.v = y.v$$);
SELECT join_check($$SELECT x.v, y.v FROM (VALUES (32767::int2), (-1), (0)) x(v)
       JOIN (VALUES (32767::int8), (4294967295), (-1), (0)) y(v) ON x.v = y.v$$);

-- an outer row's many matches, past a batch: a long bucket taken in rounds
SELECT join_check('SELECT jo.k, count(*), sum(ji.id) FROM jo JOIN ji ON jo.bo = (ji.id % 3 = 0) GROUP BY jo.k');
SELECT join_check('SELECT jo.id, count(ji.id) FROM jo LEFT JOIN ji ON jo.bo = (ji.id % 3 = 0) AND jo.k < 3 GROUP BY jo.id');
SELECT join_check('SELECT count(*) FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE (ji.id % 3 = 0) = jo.bo AND ji.id > jo.id)');
SELECT join_check('SELECT count(*) FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE (ji.id % 3 = 0) = jo.bo AND ji.id > jo.id)');
-- batch edges: 1023, 1024 and 1025 rows a side
SELECT join_check('SELECT count(*), sum(a.id) FROM (SELECT * FROM jo WHERE id <= 1023) a JOIN (SELECT * FROM ji WHERE id <= 1024) b ON a.id = b.id');
SELECT join_check('SELECT count(*), sum(a.id), count(b.id) FROM (SELECT * FROM jo WHERE id <= 1025) a LEFT JOIN (SELECT * FROM ji WHERE id <= 1023) b ON a.id = b.id');

-- join quals beside the hash clauses: they decide a match, the other quals
-- decide what comes out; a semi or anti join stops at its first match
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.k = ji.k AND jo.id < ji.id');
SELECT join_check('SELECT jo.id, ji.id FROM jo LEFT JOIN ji ON jo.k = ji.k AND jo.id + 2000 < ji.id');
SELECT join_check('SELECT jo.id, ji.id FROM jo RIGHT JOIN ji ON jo.k = ji.k AND jo.id + 2000 < ji.id');
SELECT join_check('SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND ji.id > jo.id)');
SELECT join_check('SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND ji.id > jo.id)');
SELECT join_check('SELECT jo.id, ji.id, ji.t FROM jo LEFT JOIN ji ON jo.id = ji.id WHERE ji.t IS NULL');
SELECT join_check('SELECT jo.id, ji.s FROM jo LEFT JOIN ji ON jo.id = ji.id WHERE coalesce(ji.s, 0) < 5');
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.k = ji.k AND (jo.t = ji.t OR jo.d = ji.d)');
-- a join qual a kernel cannot decide for some pairs, and one that runs row
-- by row: decided as the pairs are reached
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.k = ji.k AND jo.s * 1000 + ji.b > 40000');
SELECT join_check('SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND jo.s::int2 * 600::int2 > ji.b)');
SELECT join_check('SELECT jo.id, ji.id FROM jo LEFT JOIN ji ON jo.k = ji.k AND ji.id / (jo.id % 4 + 1) > 300');
SELECT join_check('SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND ji.id / (jo.id % 4 + 1) > 300)');

-- errors are PostgreSQL's own, from the pair PostgreSQL raises them at, and
-- none from a pair it never reaches: a semi join's pairs after its match
SELECT join_error('SELECT count(*) FROM jo JOIN ji ON jo.k = ji.k AND 100 / (ji.id - 50) > 0');
SELECT join_error('SELECT count(*) FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND 100 / (ji.id - 50) > 0)');
SELECT join_error('SELECT count(*) FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND 100 / (ji.id - 50) > 0)');
SELECT join_error('SELECT count(*) FROM jo LEFT JOIN ji ON jo.k = ji.k AND 100 / (ji.id - 50) > 0');
SELECT join_error('SELECT count(*) FROM jo JOIN ji ON jo.k = ji.k AND jo.s::int2 * 1000::int2 > 0');
-- a kernel's failure on a pair a semi or anti join never reaches: its
-- buckets give the latest rows first, which match before it
SELECT join_error('SELECT count(*) FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND (ji.id > 100 OR jo.s::int2 * 1000::int2 > 0))');
SELECT join_error('SELECT count(*) FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k AND (ji.id > 100 OR jo.s::int2 * 1000::int2 > 0))');
SELECT join_error('SELECT count(*) FROM jo JOIN ji ON jo.k = ji.k AND (ji.id > 100 OR jo.s::int2 * 1000::int2 > 0)');
SELECT join_error('SELECT sum(jo.id / (ji.id - 50)) FROM jo JOIN ji ON jo.id = ji.id');
SELECT join_error('SELECT count(*) FROM jo JOIN (SELECT id, 100 / (id - 50) AS z FROM ji) q ON jo.id = q.id WHERE jo.id < 0');

-- empty sides: an inner side with no row leaves the outer side unread but
-- where its rows are kept; an outer side with none leaves the inner unread
SELECT join_check('SELECT jo.id, je.id FROM jo JOIN je ON jo.id = je.id');
SELECT join_check('SELECT jo.id, je.id FROM jo LEFT JOIN je ON jo.id = je.id');
SELECT join_check('SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM je WHERE je.k = jo.k)');
SELECT join_check('SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT 1 FROM je WHERE je.k = jo.k)');
SELECT join_check('SELECT jo.id, je.id FROM jo RIGHT JOIN je ON jo.id = je.id');
SELECT join_check('SELECT je.id, ji.id FROM je JOIN ji ON je.id = ji.id');
SELECT join_check('SELECT je.id, ji.id FROM je RIGHT JOIN ji ON je.id = ji.id');
SELECT join_check('SELECT a.id, ji.id FROM (SELECT * FROM jo WHERE id < 0) a JOIN ji ON a.id = ji.id');

-- inner-unique joins stop at an outer row's first match too
CREATE UNIQUE INDEX ji_id ON ji (id);
ANALYZE ji;
SELECT join_check('SELECT jo.id, ji.b FROM jo JOIN ji ON jo.id = ji.id');
SELECT join_check('SELECT jo.id, ji.b FROM jo LEFT JOIN ji ON jo.id = ji.id AND ji.b > 10');
DROP INDEX ji_id;

-- three tables, the joins one over the other, and an aggregation over them
EXPLAIN (COSTS OFF) SELECT ji.k, count(*), sum(jo.b) FROM jo JOIN ji ON jo.id = ji.id GROUP BY ji.k;
SELECT join_check('SELECT ji.k, count(*), sum(jo.b), max(jo.t) FROM jo JOIN ji ON jo.id = ji.id GROUP BY ji.k');
SELECT join_check($$SELECT a.id, b.id, c.id FROM jo a JOIN ji b ON a.k = b.k
       JOIN ji c ON b.id = c.b AND c.k = a.s$$);
SELECT join_check($$SELECT a.id, b.id, c.id FROM jo a LEFT JOIN ji b ON a.id = b.id
       LEFT JOIN jo c ON b.nk = c.nk WHERE a.id < 500$$);
SELECT join_check($$SELECT count(*), sum(a.id) FROM jo a JOIN ji b ON a.k = b.k
       WHERE EXISTS (SELECT 1 FROM ji c WHERE c.s = b.s AND c.id < 100)$$);

-- outer joins over outer joins: a nullable side's column, read below the
-- join that nulls it and above it, and placeholders -- a subquery's
-- expressions over a nullable side, which a join evaluates and the next
-- one up reads
SELECT join_check($$SELECT a.id, ss.id, ss.c, ss.m FROM jo a LEFT JOIN
       (SELECT b.id, coalesce(g.cnt, 0) AS c, -1 AS m FROM ji b LEFT JOIN
          (SELECT k, count(*) AS cnt FROM jo WHERE id < 3000 GROUP BY k) g ON b.s = g.k) ss
       ON a.id = ss.id WHERE a.id < 400$$);
SELECT join_check($$SELECT * FROM (SELECT 1 AS x) s1 LEFT JOIN
       (SELECT jo.id, coalesce(ji.b, jo.k) AS y FROM jo LEFT JOIN ji ON jo.id = ji.id
        WHERE jo.id < 200) s2 ON true$$);

-- eager aggregation: the join under a partial aggregate is a VecHashJoin,
-- and the grouped join over the aggregate PostgreSQL's own, though the
-- relation it groups has a VecHashJoin
CREATE TABLE jg1 AS SELECT g AS a, g AS b, g::float8 AS c FROM generate_series(1, 1000) g;
CREATE TABLE jg2 AS SELECT g AS a, g % 10 AS b, g::float8 AS c FROM generate_series(1, 1000) g;
CREATE TABLE jg3 AS SELECT g % 10 AS a, g % 10 AS b, g::float8 AS c FROM generate_series(1, 1000) g;
ANALYZE jg1, jg2, jg3;
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) SELECT jg1.a, avg(jg2.c + jg3.c) FROM jg1 JOIN jg2 ON jg1.b = jg2.b
  JOIN jg3 ON jg2.a = jg3.a GROUP BY jg1.a;
SELECT join_check($$SELECT jg1.a, avg(jg2.c + jg3.c) FROM jg1 JOIN jg2 ON jg1.b = jg2.b
       JOIN jg3 ON jg2.a = jg3.a GROUP BY jg1.a$$);
RESET enable_hashagg;
DROP TABLE jg1, jg2, jg3;

-- keys PostgreSQL's evaluator computes, as the rows are reached: behind an
-- InitPlan, which runs where a row reaches it, and with no vector form;
-- and an outer side read a row at a time, its rows not to be read ahead
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.k + (SELECT 1) = ji.k');
SELECT join_check('SELECT jo.id, ji.id FROM jo LEFT JOIN ji ON jo.k = ji.k + (SELECT 1) AND jo.id < 300');
SELECT join_check('SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.k = jo.k + (SELECT 2) AND ji.id > jo.id)');
SELECT join_check('SELECT g, ji.id FROM generate_series(1, 3000) g JOIN ji ON g = ji.id');
SELECT join_check('SELECT g, ji.id FROM generate_series(-5, 3000) g LEFT JOIN ji ON g = ji.id AND ji.k > 3');
SELECT join_explain('SELECT g, ji.id FROM generate_series(1, 3000) g JOIN ji ON g = ji.id', 'Input|One at a Time');
SELECT join_error('SELECT g FROM (SELECT g, 100 / (3000 - g) AS z FROM generate_series(1, 3000) g) q JOIN ji ON q.g = ji.id LIMIT 3');

-- an outer side of row nodes read a batch ahead where reading early changes
-- nothing but time (pg_vector_executor.md §3.22): an Append of two scans,
-- which a target list's entry taken for one that may raise left a row at a
-- time (T1); a CTE's scan, through the CTE's own plan (T3); a VecAgg that
-- projects, which reads its input whole before its first group and finishes
-- it by functions that raise nothing (T4) -- and one whose float's average
-- may raise, still a row at a time
SELECT join_check('SELECT u.k, ji.id FROM (SELECT k FROM jo UNION ALL SELECT nk FROM jo) u JOIN ji ON u.k = ji.k');
SELECT join_explain('SELECT u.k, ji.id FROM (SELECT k FROM jo UNION ALL SELECT nk FROM jo) u JOIN ji ON u.k = ji.k', 'Outer Input|One at a Time');
SELECT join_check('WITH c AS MATERIALIZED (SELECT id, k FROM jo) SELECT c.id, ji.id FROM c JOIN ji ON c.k = ji.k');
SELECT join_explain('WITH c AS MATERIALIZED (SELECT id, k FROM jo) SELECT c.id, ji.id FROM c JOIN ji ON c.k = ji.k', 'Outer Input|One at a Time');
SELECT join_check('SELECT a.c, a.sn, ji.k FROM (SELECT count(*) > 0 AS c, sum(n) AS sn, id FROM jo GROUP BY id) a JOIN ji ON a.id = ji.id WHERE ji.k = 7');
SELECT join_explain('SELECT a.c, a.sn, ji.k FROM (SELECT count(*) > 0 AS c, sum(n) AS sn, id FROM jo GROUP BY id) a JOIN ji ON a.id = ji.id WHERE ji.k = 7', 'Outer Input|One at a Time');
SELECT join_check('SELECT a.af, ji.k FROM (SELECT avg(f) > 0 AS af, id FROM jo GROUP BY id) a JOIN ji ON a.id = ji.id WHERE ji.k = 7');
SELECT join_explain('SELECT a.af, ji.k FROM (SELECT avg(f) > 0 AS af, id FROM jo GROUP BY id) a JOIN ji ON a.id = ji.id WHERE ji.k = 7', 'Outer Input|One at a Time');

-- A nonzero literal divisor lets a join read groups ahead. A variable
-- divisor or a dividend that can overflow still needs row order.
DO $$
DECLARE expr text; q text; input text; expected text;
BEGIN
  FOR expr, expected IN VALUES
    ('s % 7::smallint', 'rows'), ('id % 1000', 'rows'), ('b % (-1)::bigint', 'rows'),
    ('id % nullif(k,0)', 'rows, one at a time'), ('(id + k) % 1000', 'rows, one at a time')
  LOOP
    q := format('SELECT count(*) FROM (SELECT %s AS z FROM jo GROUP BY id,s,k,b) a
                 JOIN ji ON a.z=ji.id WHERE ji.k=7', expr);
    SELECT btrim(l) INTO STRICT input FROM join_explain(q, 'Outer Input') l;
    IF input IS DISTINCT FROM 'Outer Input: ' || expected OR join_check(q) <> 'same, VecHashJoin' THEN
      RAISE EXCEPTION 'unexpected remainder join for %: %', expr, input;
    END IF;
  END LOOP;
  IF join_error('SELECT id % 0 FROM jo') <> 'both ERROR 22012: division by zero' THEN
    RAISE EXCEPTION 'wrong remainder error';
  END IF;
END $$;

-- volatile functions, row by row in PostgreSQL's order: once a pair the
-- hash clauses pass, and once a row that comes out
CREATE SEQUENCE jseq;
SELECT count(*), max(currval('jseq')) FROM jo JOIN ji ON jo.k = ji.k AND nextval('jseq') > 0
WHERE jo.id < 600;
SELECT count(*), max(n) - min(n) + 1 FROM (SELECT nextval('jseq') AS n FROM jo JOIN ji ON jo.id = ji.id) q;
SET vexec.mode = off;
ALTER SEQUENCE jseq RESTART;
SELECT count(*), max(currval('jseq')) FROM jo JOIN ji ON jo.k = ji.k AND nextval('jseq') > 0
WHERE jo.id < 600;
SELECT count(*), max(n) - min(n) + 1 FROM (SELECT nextval('jseq') AS n FROM jo JOIN ji ON jo.id = ji.id) q;
SET vexec.mode = force;

-- rescanned: in a correlated subquery, a side's parameter changing each
-- time -- the table is made again where it is the inner side's
SELECT join_check($$SELECT o.k, (SELECT count(*) FROM jo a JOIN ji b ON a.id = b.id
       WHERE b.k = o.k), (SELECT count(*) FROM jo a JOIN ji b ON a.id = b.id WHERE a.k = o.k)
       FROM (SELECT DISTINCT k FROM jo WHERE k < 20) o$$);
SELECT join_check($$SELECT o.k, (SELECT max(a.t) FROM jo a LEFT JOIN ji b ON a.id = b.id
       WHERE a.s = o.k) FROM (SELECT DISTINCT k FROM jo WHERE k < 20) o$$);
-- a parameter in a key: the inner side's keys change with it, and the table
-- is made again, as a Hash node's chgParam has it
SELECT join_check($$SELECT o.v, ss.* FROM (SELECT DISTINCT k AS v FROM jo WHERE k < 6) o,
       LATERAL (SELECT a.id, b.id AS bid FROM jo a JOIN ji b ON a.id = b.k + o.v
                WHERE a.id < 200) ss$$);
SELECT join_check($$SELECT o.v, ss.* FROM (SELECT DISTINCT k AS v FROM jo WHERE k < 6) o,
       LATERAL (SELECT a.id, b.id AS bid FROM jo a JOIN ji b ON a.id + o.v = b.k
                WHERE b.id < 200) ss$$);
SELECT join_check($$SELECT o.v, ss.* FROM (SELECT DISTINCT k AS v FROM jo WHERE k < 6) o,
       LATERAL (SELECT a.id, b.id AS bid FROM jo a LEFT JOIN ji b ON a.id = b.k + o.v AND b.id > o.v
                WHERE a.id < 150) ss$$);

-- spill: past hash_mem the grace join, by partitions, and its parts split
-- again where they do not fit
SET work_mem = '64kB';
SET hash_mem_multiplier = 1;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) SELECT jo.id FROM jo WHERE NOT EXISTS
           (SELECT FROM ji WHERE ji.k = jo.k)' INTO p;
  IF (p->0->'Plan'->>'Distinct Build Keys')::int IS DISTINCT FROM 120 THEN
    RAISE EXCEPTION 'expected one build entry per distinct key';
  END IF;
  IF join_check('SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT FROM ji WHERE ji.id = jo.id)')
     <> 'same, VecHashJoin' THEN RAISE EXCEPTION 'spilled key set differs'; END IF;
END $$;
DO $$
DECLARE
  q text;
BEGIN
  FOREACH q IN ARRAY ARRAY[
    'SELECT jo.id FROM jo WHERE EXISTS (SELECT FROM ji WHERE ji.k = jo.k AND jo.nk <> ji.nk)',
    'SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT FROM ji WHERE ji.id = jo.id AND ji.s <> jo.s)'
  ] LOOP
    IF NOT EXISTS (SELECT FROM join_explain(q, 'Build Key Extrema')) OR
       join_check(q) <> 'same, VecHashJoin' THEN
      RAISE EXCEPTION 'incorrect extrema join for %', q;
    END IF;
  END LOOP;
END $$;
SELECT join_check('SELECT jo.id, ji.id, ji.pad FROM jo JOIN ji ON jo.b = ji.b');
SELECT join_check('SELECT jo.id, ji.id, ji.pad FROM jo LEFT JOIN ji ON jo.nk = ji.nk');
SELECT join_check('SELECT jo.id, ji.id, ji.pad FROM jo RIGHT JOIN ji ON jo.nk = ji.nk');
SELECT join_check('SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.b = jo.b AND ji.pad > ''x'')');
SELECT join_check('SELECT jo.id FROM jo WHERE NOT EXISTS (SELECT 1 FROM ji WHERE ji.nk = jo.nk AND ji.id > jo.id)');
SELECT join_explain('SELECT jo.id, ji.pad FROM jo JOIN ji ON jo.b = ji.b', 'Spill|Vec Hash|Inner Rows');
-- two keys only: split to the last level of bits, which loads what is left
SELECT join_check('SELECT jo.k, count(*), sum(ji.id) FROM jo JOIN ji ON jo.bo = (ji.id % 3 = 0) GROUP BY jo.k');
SELECT join_explain('SELECT count(*) FROM jo JOIN ji ON jo.bo = (ji.id % 3 = 0)', 'Spill Depth');
RESET work_mem;
RESET hash_mem_multiplier;

-- the batch formats
SET vexec.batch_format = arrow;
SELECT join_check('SELECT jo.id, jo.t, jo.d, jo.n, ji.id, ji.t, ji.d, ji.n FROM jo JOIN ji ON jo.k = ji.k AND jo.t = ji.t');
SELECT join_check('SELECT jo.id, ji.t, ji.d FROM jo LEFT JOIN ji ON jo.d = ji.d AND jo.nk = ji.nk');
SELECT join_check('SELECT jo.id FROM jo WHERE EXISTS (SELECT 1 FROM ji WHERE ji.t = jo.t AND ji.n > jo.n)');
RESET vexec.batch_format;
SET vexec.batch_numeric_layout = varlena;
SELECT join_check('SELECT jo.id, jo.n, ji.n FROM jo JOIN ji ON jo.n = ji.n AND jo.k = ji.k');
RESET vexec.batch_numeric_layout;

-- X6: an inner, semi or right join lends the vector scan on its outer side
-- its inner keys once its table is built -- an integer key's range, and its
-- values as a bitmap of the range, or past 2^23 values of range as a Bloom
-- filter -- and the scan drops the rows no inner row can match; a left or
-- anti join lends none.  Before the scan's quals where none may raise, else
-- after them.  Where it keeps more than 70% of a batch's rows, it is off for
-- the next 30 batches
CREATE TABLE jx AS SELECT g AS id, (g % 1000)::int2 AS s, g::int8 * 7919 AS w, g % 3000 AS k
  FROM generate_series(1, 30000) g;
CREATE TABLE jy AS SELECT g AS id, (g * 37 % 1000)::int4 AS s, g::int8 * 7919 * 13 AS w
  FROM generate_series(1, 400) g;
ANALYZE jx, jy;
SELECT join_check('SELECT jx.id, jy.id FROM jx JOIN jy ON jx.s = jy.s');
SELECT join_explain('SELECT jx.id, jy.id FROM jx JOIN jy ON jx.s = jy.s', 'Keys Lent|Join Keys');
SELECT join_check('SELECT jx.id, jy.id FROM jx JOIN jy ON jx.w = jy.w');
SELECT join_explain('SELECT jx.id, jy.id FROM jx JOIN jy ON jx.w = jy.w', 'Keys Lent|Join Keys');
SELECT join_check('SELECT jx.id FROM jx WHERE EXISTS (SELECT 1 FROM jy WHERE jy.s = jx.s)');
SELECT join_check('SELECT jx.id, jy.id FROM jx RIGHT JOIN jy ON jx.s = jy.s');
SELECT join_explain('SELECT jx.id, jy.id FROM jx LEFT JOIN jy ON jx.s = jy.s', 'Keys Lent|Join Keys');
SELECT join_check('SELECT jx.id, jy.id FROM jx JOIN jy ON jx.s = jy.s WHERE 1000 / (jx.k + 1) > 0');
SELECT join_check('SELECT count(*) FROM jx JOIN (SELECT DISTINCT s FROM jx) d ON jx.s = d.s');
SELECT join_explain('SELECT count(*) FROM jx JOIN (SELECT DISTINCT s FROM jx) d ON jx.s = d.s',
                    'Keys Lent|Join Keys');
SET vexec.enable_join_filter = off;
SELECT join_explain('SELECT jx.id, jy.id FROM jx JOIN jy ON jx.s = jy.s', 'Keys Lent|Join Keys');
RESET vexec.enable_join_filter;
-- The build's range also filters nullable tuples before payload deformation.
CREATE TEMP TABLE nullable_probe(padding text, k int, payload int);
INSERT INTO nullable_probe SELECT NULL, g, g FROM generate_series(1,16000) g;
ALTER TABLE nullable_probe ADD COLUMN date_key int DEFAULT 7;
INSERT INTO nullable_probe VALUES (NULL,1,9,NULL),(NULL,1,13,8);
CREATE TEMP TABLE requested_date(k int);
INSERT INTO requested_date VALUES (8);
ANALYZE nullable_probe, requested_date;
DO $$
DECLARE
  q text := 'SELECT p.payload FROM nullable_probe p, requested_date d WHERE p.date_key=d.k';
  n int;
BEGIN
  EXECUTE q INTO STRICT n;
  IF n <> 13 OR NOT EXISTS (SELECT FROM join_explain(q,'Rows Removed by Join Keys')) THEN
    RAISE EXCEPTION 'nullable or missing heap join key handled incorrectly';
  END IF;
END $$;
DROP TABLE nullable_probe, requested_date;
\pset format unaligned
-- C filters the build input of (A JOIN B); the reduced B keys reach A.
SET join_collapse_limit = 1;
CREATE TEMP TABLE jz AS SELECT id FROM jy WHERE id IN (3, 13);
ANALYZE jz;
SELECT join_check('SELECT x.id, y.id FROM (jx x JOIN jy y ON x.s=y.s) JOIN jz z ON y.id=z.id');
SELECT count(*) AS transfers FROM join_explain(
  'SELECT x.id, y.id FROM (jx x JOIN jy y ON x.s=y.s) JOIN jz z ON y.id=z.id', 'Keys Lent to Nested');
-- A preserved probe side needs every row. A qual that can raise must run
-- even on a build row C would have discarded.
SELECT count(*) AS outer_transfers FROM join_explain(
  'SELECT x.id, z.id FROM (jx x JOIN jy y ON x.s=y.s) LEFT JOIN jz z ON y.id=z.id', 'Keys Lent to Nested');
SELECT join_error('SELECT x.id FROM (jx x JOIN jy y ON x.s=y.s) JOIN jz z ON y.id=z.id
                   WHERE 400 / (y.id - 7) > 0');
RESET join_collapse_limit;
\pset format aligned
DROP TABLE jx, jy;

-- EXPLAIN ANALYZE: the inner rows, the join filter's
SELECT join_explain('SELECT jo.id FROM jo JOIN ji ON jo.k = ji.k AND jo.id < ji.id', 'Vec Hash|Inner Rows|Join Filter|Input');

-- refused: a full join, a hash join disabled; explain mode costs and records
EXPLAIN (VEXEC, COSTS OFF) SELECT jo.id, ji.id FROM jo FULL JOIN ji ON jo.id = ji.id;
SET enable_hashjoin = off;
SELECT join_check('SELECT jo.id, ji.id FROM jo JOIN ji ON jo.id = ji.id');
RESET enable_hashjoin;
SET vexec.mode = explain;
EXPLAIN (COSTS OFF) SELECT jo.id, ji.id FROM jo JOIN ji ON jo.id = ji.id;

-- Pair multiplicity is invisible to both IN consumers, including a joined one.
SET vexec.mode = auto;
CREATE TEMP TABLE multi_wh(k int, x int);
INSERT INTO multi_wh VALUES (1,NULL),(1,3),(1,3),(2,1),(2,2),(2,2),(NULL,1),(NULL,2);
DO $$
DECLARE
  body text := 'WITH w AS (SELECT a.k, a.x x1, b.x x2 FROM multi_wh a, multi_wh b
                WHERE a.k=b.k AND a.x<>b.x) ';
  q text := body || 'SELECT array_agg(k ORDER BY k) FROM multi_wh m WHERE k IN (SELECT k FROM w)
        AND k IN (SELECT t.k FROM multi_wh t,w WHERE w.k=t.k)';
  p json;
  keys int[];
  n int;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON, VERBOSE) ' || q INTO p;
  EXECUTE q INTO keys;
  IF keys IS DISTINCT FROM ARRAY[2,2,2] OR p::text NOT LIKE '%min(%' THEN
    RAISE EXCEPTION 'membership self join was not grouped correctly';
  END IF;
  EXECUTE body || 'SELECT count(*) FROM w WHERE x1 <> x2' INTO n;
  IF n <> 4 THEN RAISE EXCEPTION 'observable pairs lost'; END IF;
  EXECUTE body || 'SELECT count(*) FROM multi_wh WHERE k IN (SELECT x1 FROM w)' INTO n;
  IF n <> 6 THEN RAISE EXCEPTION 'observable payload lost'; END IF;
END $$;
BEGIN;
CREATE ROLE membership_reader;
GRANT SELECT ON multi_wh TO membership_reader;
REVOKE EXECUTE ON FUNCTION pg_catalog.min(integer) FROM PUBLIC;
SET LOCAL ROLE membership_reader;
DO $$
DECLARE n int;
BEGIN
  WITH w AS (SELECT a.k FROM multi_wh a,multi_wh b WHERE a.k=b.k AND a.x<>b.x)
  SELECT count(*) INTO n FROM multi_wh WHERE k IN (SELECT k FROM w);
  IF n <> 3 THEN RAISE EXCEPTION 'unexpected membership result'; END IF;
END $$;
ROLLBACK;
-- Correlated membership keeps each non-null witness row, including duplicates.
INSERT INTO multi_wh VALUES (2,NULL);
DO $$
DECLARE
  q text := 'SELECT array_agg(a.x ORDER BY a.x) FROM multi_wh a WHERE EXISTS
             (SELECT 1 FROM multi_wh b WHERE b.k=a.k AND a.x<>b.x)';
  vals int[];
  p json;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) ' || q INTO p;
  EXECUTE q INTO vals;
  IF vals IS DISTINCT FROM ARRAY[1,2,2] OR p::text NOT LIKE '%min(%' THEN
    RAISE EXCEPTION 'correlated membership changed null or duplicate semantics';
  END IF;
END $$;
DROP TABLE multi_wh;
-- Repeated dimension keys multiply the outer SUM, while every eligible
-- fact row contributes once to its partition average, including NULL inputs.
CREATE TEMP TABLE avg_dim(k int, flag text);
CREATE TEMP TABLE avg_fact(k int, qty numeric, price numeric);
INSERT INTO avg_dim VALUES (1,'yes'),(1,'yes'),(2,'no'),(NULL,'yes');
INSERT INTO avg_fact VALUES (1,1,7),(1,9,101),(1,NULL,11),(NULL,1,90);
INSERT INTO avg_fact SELECT 2,1,1 FROM generate_series(1,40);
ANALYZE avg_dim;
ANALYZE avg_fact;
DO $$
DECLARE
  q text := 'SELECT sum(price) FROM avg_fact f, avg_dim d WHERE d.k=f.k AND flag=''yes''
             AND f.qty < (SELECT 0.5*avg(g.qty) FROM avg_fact g WHERE g.k=d.k)';
  v numeric;
  p json;
BEGIN
  EXECUTE q INTO v;
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
  IF v IS DISTINCT FROM 14 OR p::text NOT LIKE '%WindowAgg%' THEN
    RAISE EXCEPTION 'incorrect selective partition average';
  END IF;
END $$;
DROP TABLE avg_fact, avg_dim;
CREATE TEMP TABLE witness_lines(k int, s int, arrival date, promised date);
CREATE TEMP TABLE witness_names(s int, name text);
INSERT INTO witness_names VALUES (1,'a'),(1,'a'),(2,'b');
INSERT INTO witness_lines VALUES
  (1,1,'2020-02-01','2020-01-01'),(1,1,'2020-02-01','2020-01-01'),
  (1,2,'2020-01-01','2020-01-01'),(1,NULL,'2020-02-01','2020-01-01'),
  (2,1,'2020-02-01','2020-01-01'),(2,2,'2020-02-01','2020-01-01'),
  (3,1,'2020-02-01','2020-01-01'),(NULL,1,'2020-02-01','2020-01-01');
DO $$
DECLARE
  q text := 'SELECT count(*) FROM witness_lines a, witness_names d
     WHERE d.s=a.s AND a.arrival>a.promised
       AND EXISTS (SELECT 1 FROM witness_lines b WHERE b.k=a.k AND b.s<>a.s)
       AND NOT EXISTS (SELECT 1 FROM witness_lines c WHERE c.k=a.k AND c.s<>a.s
                       AND c.arrival>c.promised) GROUP BY d.name';
  n bigint;
  p json;
BEGIN
  EXECUTE q INTO STRICT n;
  EXECUTE 'EXPLAIN (FORMAT JSON, VERBOSE) ' || q INTO p;
  IF n <> 4 OR p::text NOT LIKE '%sum(%' THEN
    RAISE EXCEPTION 'incorrect weighted witness count';
  END IF;
END $$;
DROP TABLE witness_lines, witness_names;
-- A narrow fact/return intersection in a reused wide join keeps every
-- duplicate. The grouped input and remaining dimensions keep their scope.
CREATE TEMP TABLE fj_fact(k int, ticket int);
CREATE TEMP TABLE fj_return(k int, ticket int);
CREATE TEMP TABLE fj_dim(k int, flag varchar);
INSERT INTO fj_fact SELECT g,1 FROM generate_series(1,500) g;
INSERT INTO fj_return VALUES (1,1),(1,1),(2,1);
INSERT INTO fj_dim VALUES (1,'one'),(2,'two');
INSERT INTO fj_dim SELECT g,g::text FROM generate_series(3,60) g;
ANALYZE fj_fact, fj_return, fj_dim;
DO $$
DECLARE
  q text := 'WITH keys AS (SELECT k FROM fj_dim GROUP BY k HAVING count(*)>0),
    facts AS (SELECT f.k,count(*) AS n FROM fj_fact f,fj_return r,keys, fj_dim item';
  predicate text := ' WHERE f.k=r.k AND f.ticket=r.ticket AND f.k=keys.k
                      AND f.k=item.k AND item.flag IN (''one'',''two'')';
  n bigint;
  p json;
BEGIN
  FOR i IN 1..8 LOOP
    q := q || format(', fj_dim d%s',i);
    predicate := predicate || format(' AND f.ticket=d%s.k',i);
  END LOOP;
  q := q || predicate || ' GROUP BY f.k)
    SELECT sum(a.n*b.n) FROM facts a,facts b WHERE a.k=b.k';
  EXECUTE q INTO n;
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
  IF n IS DISTINCT FROM 5 OR p::text NOT LIKE '%__vexec_fact_join%' THEN
    RAISE EXCEPTION 'incorrect fact join materialization';
  END IF;
END $$;
DROP TABLE fj_fact, fj_return, fj_dim;
CREATE TEMP TABLE filter_pairs(a int, b int);
INSERT INTO filter_pairs VALUES (1,1),(2,2),(2,2),(3,NULL),(0,0);
ANALYZE filter_pairs;
DO $$
DECLARE
  q text := 'SELECT g.k,g.nk,g.n FROM
    (SELECT k,nk,count(*) n FROM jo GROUP BY k,nk) g
    JOIN filter_pairs f ON f.a=g.k AND f.b=g.nk';
BEGIN
  IF NOT EXISTS (SELECT FROM join_explain(q, 'Rows Removed Before Grouping')) OR
     join_check(q) <> 'same, VecHashJoin' THEN
    RAISE EXCEPTION 'two-key grouping filter differs';
  END IF;
END $$;
DROP TABLE filter_pairs;
SET vexec.mode = explain;
DROP FUNCTION join_check(text);
DROP FUNCTION join_error(text);
DROP FUNCTION join_explain(text, text);
DROP TABLE jo, ji, je;
DROP SEQUENCE jseq;
-- Strict interval endpoints, duplicates, NULLs and several build blocks.
BEGIN;
SET LOCAL work_mem = '64kB';
SET LOCAL vexec.mode = off;
CREATE TEMP TABLE ij AS
  SELECT i, timestamp '2000-01-01' + nullif(i % 150,0) * interval '1s' lo,
         timestamp '2000-01-01' + (i % 151 + 5) * interval '1s' hi
  FROM generate_series(1,1000) i;
ANALYZE ij;
CREATE TEMP TABLE ij_reference AS
  SELECT a.i x, b.i y FROM ij a JOIN ij b ON a.lo < b.hi AND b.lo < a.hi;
SET LOCAL vexec.mode = force;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT a.i,b.i FROM ij a JOIN ij b ON a.lo < b.hi AND b.lo < a.hi' INTO p;
  IF p::text NOT LIKE '%IntervalJoin%' THEN RAISE EXCEPTION 'expected IntervalJoin'; END IF;
  IF EXISTS (WITH got AS (SELECT a.i x,b.i y FROM ij a JOIN ij b ON a.lo < b.hi AND b.lo < a.hi)
             (TABLE got EXCEPT ALL TABLE ij_reference) UNION ALL (TABLE ij_reference EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'interval join differs'; END IF;
END $$;
ROLLBACK;
-- Equal hashes cannot be split by more hash bits. Probe each bounded inner block once.
BEGIN;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL work_mem = '64kB';
SET LOCAL hash_mem_multiplier = 1;
SET LOCAL enable_mergejoin = off;
SET LOCAL enable_nestloop = off;
SET LOCAL jit = off;
CREATE TEMP TABLE skew_build AS SELECT i,CASE WHEN i < 19990 THEN 1 WHEN i = 20000 THEN 2 ELSE i END k
  FROM generate_series(1,20000) i;
CREATE TEMP TABLE skew_probe AS SELECT i,CASE WHEN i < 39990 THEN 2 WHEN i = 39990 THEN 1 ELSE i END k
  FROM generate_series(1,40000) i;
ANALYZE skew_build;
ANALYZE skew_probe;
SET LOCAL vexec.mode = force;
DO $$
DECLARE p json; n bigint; total bigint;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) SELECT sum(b.i) FROM skew_build b JOIN skew_probe p USING(k)' INTO p;
  IF p::text NOT LIKE '%Skew Build Blocks%' THEN RAISE EXCEPTION 'expected blocked probing'; END IF;
  SELECT count(*),sum(b.i) INTO n,total FROM skew_build b JOIN skew_probe p USING(k);
  IF n <> 59978 OR total <> 999570055 THEN RAISE EXCEPTION 'skew join differs'; END IF;
END $$;
ROLLBACK;
-- Transfer a dimension filter through a different key on the intermediate table.
BEGIN;
CREATE TEMP TABLE transfer_a AS SELECT i AS id, i%71 AS b FROM generate_series(1,5000) i;
CREATE TEMP TABLE transfer_b AS SELECT i%71 AS id,i%7 AS c FROM generate_series(1,200) i;
CREATE TEMP TABLE transfer_c AS SELECT i%7 AS id,i%3 AS flag FROM generate_series(1,45) i;
INSERT INTO transfer_b VALUES (NULL,1),(0,NULL);
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE transfer_ref AS SELECT a.id,b.c FROM transfer_a a JOIN transfer_b b ON a.b=b.id
  JOIN transfer_c c ON b.c=c.id WHERE c.flag=2;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT a.id,b.c FROM transfer_a a JOIN transfer_b b ON a.b=b.id
    JOIN transfer_c c ON b.c=c.id WHERE c.flag=2' INTO p;
  IF regexp_count(p::text, '"Relation Name": "transfer_c"') < 2 THEN
    RAISE EXCEPTION 'no predicate transfer across the path'; END IF;
  IF EXISTS (WITH got AS (SELECT a.id,b.c FROM transfer_a a JOIN transfer_b b ON a.b=b.id
    JOIN transfer_c c ON b.c=c.id WHERE c.flag=2)
    (TABLE got EXCEPT ALL TABLE transfer_ref) UNION ALL (TABLE transfer_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'transfer changed join multiplicity'; END IF;
END $$;
ROLLBACK;
-- Multiply group frequencies for duplicate-heavy exact count joins.
BEGIN;
CREATE TEMP TABLE freq_l AS SELECT i%11 AS k,i AS v FROM generate_series(1,1000) i;
CREATE TEMP TABLE freq_r AS SELECT i%13 AS k,i AS v FROM generate_series(1,1300) i;
INSERT INTO freq_l VALUES (NULL,0),(NULL,0);
INSERT INTO freq_r VALUES (NULL,0);
ANALYZE freq_l;
ANALYZE freq_r;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE freq_expected AS SELECT count(*) AS n FROM freq_l l JOIN freq_r r USING(k)
  WHERE l.v>=15 AND r.v<860;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p json; n bigint;
BEGIN
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) SELECT count(*) FROM freq_l JOIN freq_r USING(k)' INTO p;
  IF regexp_count(p::text,'Group Key') < 2 THEN RAISE EXCEPTION 'missing frequency groups'; END IF;
  SELECT count(*) INTO n FROM freq_l l JOIN freq_r r USING(k) WHERE l.v>=15 AND r.v<860;
  IF n IS DISTINCT FROM (SELECT e.n FROM freq_expected e) THEN RAISE EXCEPTION 'frequency count differs'; END IF;
  SELECT count(*) INTO n FROM freq_l l JOIN freq_r r USING(k) WHERE l.v<0;
  IF n IS DISTINCT FROM 0 THEN RAISE EXCEPTION 'empty frequency count differs'; END IF;
END $$;
ROLLBACK;

-- Narrow routing IDs and payloads should fit a private 8 MB hash table.
BEGIN;
SET LOCAL work_mem = '4MB';
SET LOCAL hash_mem_multiplier = 2;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL vexec.mode = force;
CREATE TEMP TABLE route_build AS SELECT i AS id, i::real AS units FROM generate_series(1,145000) i;
CREATE TEMP TABLE route_probe AS SELECT i AS id FROM generate_series(1,160000) i;
ANALYZE route_build;
ANALYZE route_probe;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) SELECT p.id,b.units FROM route_probe p JOIN route_build b USING (id)' INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Custom Plan Provider" ? (@ == "VecHashJoin")')
     OR jsonb_path_exists(p, '$.**."Spilled Partitions" ? (@ > 0)') THEN
    RAISE EXCEPTION 'expected an in-memory routing hash join';
  END IF;
END $$;
ROLLBACK;
-- Direct addressing is selected using the complete build-side keys. Preserve
-- join filters, duplicate chains across batches, NULLs and int64 range overflow.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_mergejoin=off;
SET LOCAL enable_nestloop=off;
CREATE TEMP TABLE direct_dim(k bigint, v int);
INSERT INTO direct_dim SELECT i, i::int FROM generate_series(-512,512) i WHERE i % 11 <> 0;
INSERT INTO direct_dim VALUES (NULL, 0);
CREATE TEMP TABLE direct_fact AS SELECT i, NULLIF(i % 1200 - 600,0)::int AS k FROM generate_series(1,40000) i;
ANALYZE direct_dim;
ANALYZE direct_fact;
CREATE TEMP VIEW direct_pairs AS SELECT f.i,d.v FROM direct_fact f JOIN direct_dim d
  ON f.k=d.k AND (d.v+f.i)%7<>0;
DO $$
DECLARE p json;
BEGIN
  FOR trial IN 1..3 LOOP
    SET LOCAL vexec.mode=off;
    CREATE TEMP TABLE direct_ref AS TABLE direct_pairs;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) TABLE direct_pairs' INTO p;
    IF (p::text LIKE '%Direct Integer Slots%') <> (trial<=2)
    THEN RAISE EXCEPTION 'unexpected direct lookup strategy in trial %',trial; END IF;
    IF EXISTS ((TABLE direct_pairs EXCEPT ALL TABLE direct_ref)
      UNION ALL (TABLE direct_ref EXCEPT ALL TABLE direct_pairs))
    THEN RAISE EXCEPTION 'integer join rows differ in trial %',trial; END IF;
    DROP TABLE direct_ref;
    IF trial=1 THEN
      INSERT INTO direct_dim SELECT -1,i FROM generate_series(10000,14500) i;
    ELSIF trial=2 THEN
      DELETE FROM direct_dim WHERE v>=10000;
      INSERT INTO direct_dim VALUES ('-9223372036854775808',1),('9223372036854775807',2);
    END IF;
  END LOOP;
END $$;
ROLLBACK;
-- 4,096 build rows need 8,192 fingerprints. The same bytes hold 16,384
-- direct heads. Moving the last key by one must switch back to fingerprints.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_mergejoin=off;
SET LOCAL enable_nestloop=off;
SET LOCAL work_mem='16MB';
CREATE TEMP TABLE budget_build AS
  SELECT (i%2048-1024)::bigint k,i FROM generate_series(0,4094) i;
INSERT INTO budget_build VALUES (15359,4095);
CREATE TEMP TABLE budget_probe AS
  SELECT i,CASE WHEN i%13=0 THEN NULL WHEN i%17=0 THEN 15359 ELSE i%4096-1024 END k
  FROM generate_series(1,32000) i;
ANALYZE budget_build,budget_probe;
CREATE TEMP VIEW budget_pairs AS SELECT p.i probe,b.i payload
  FROM budget_probe p JOIN budget_build b USING(k);
DO $$
DECLARE plan jsonb;
BEGIN
  FOR trial IN 1..2 LOOP
    SET LOCAL vexec.mode=off;
    CREATE TEMP TABLE budget_ref AS TABLE budget_pairs;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) TABLE budget_pairs' INTO plan;
    IF (trial=1 AND NOT jsonb_path_exists(plan,'$.**."Direct Integer Slots" ? (@ == 16384)'))
       OR (trial=2 AND NOT jsonb_path_exists(plan,'$.**."Hash Fingerprint Slots" ? (@ == 8192)'))
    THEN RAISE EXCEPTION 'wrong hash directory in trial %',trial; END IF;
    IF EXISTS ((TABLE budget_pairs EXCEPT ALL TABLE budget_ref)
      UNION ALL (TABLE budget_ref EXCEPT ALL TABLE budget_pairs))
    THEN RAISE EXCEPTION 'hash directory changed matches in trial %',trial; END IF;
    DROP TABLE budget_ref;
    UPDATE budget_build SET k=k+1 WHERE i=4095;
  END LOOP;
END $$;
ROLLBACK;
-- Membership bits span zero, ignore duplicates and preserve a NULL anti probe.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_hashagg=off;
SET LOCAL enable_mergejoin=off;
SET LOCAL enable_nestloop=off;
SET LOCAL vexec.mode=force;
CREATE TEMP TABLE member_probe(k bigint) USING vexec_test_am;
CREATE TEMP TABLE member_build(k bigint) USING vexec_test_am;
INSERT INTO member_probe VALUES (NULL),(-66),(-65),(0),(0),(8126),(8127),(9223372036854775807),('-9223372036854775808');
INSERT INTO member_build SELECT i%8192-65 FROM generate_series(0,32767) i;
INSERT INTO member_build VALUES (NULL);
ANALYZE member_probe, member_build;
DO $$
DECLARE p jsonb; op text; q text;
BEGIN
  FOR op IN SELECT unnest(ARRAY['EXISTS','NOT EXISTS']) LOOP
    q := 'SELECT k FROM member_probe p WHERE '||op||' (SELECT FROM member_build b WHERE b.k=p.k)';
    EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) '||q INTO p;
    IF NOT jsonb_path_exists(p, '$.**."Membership Bitmap Bytes" ? (@ > 0)') THEN
      RAISE EXCEPTION 'expected bitmap for %',op; END IF;
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE member_ref AS '||q;
    SET LOCAL vexec.mode=force;
    EXECUTE 'CREATE TEMP TABLE member_got AS '||q;
    IF EXISTS ((TABLE member_ref EXCEPT ALL TABLE member_got) UNION ALL (TABLE member_got EXCEPT ALL TABLE member_ref))
      THEN RAISE EXCEPTION 'membership differs for %', op; END IF;
    DROP TABLE member_ref, member_got;
  END LOOP;
END $$;
-- A late outlier must preserve the resident bits in both the hash and spill paths.
INSERT INTO member_build VALUES (9223372036854775807),('-9223372036854775808');
DO $$
DECLARE p jsonb; budget text;
  q text := 'SELECT k FROM member_probe p WHERE NOT EXISTS (SELECT FROM member_build b WHERE b.k=p.k)';
BEGIN
  FOREACH budget IN ARRAY ARRAY['8MB','64kB'] LOOP
    PERFORM set_config('work_mem',budget,true);
    SET LOCAL hash_mem_multiplier=1;
    EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) '||q INTO p;
    IF p::text LIKE '%Membership Bitmap Bytes%' OR
       (budget = '64kB') <> jsonb_path_exists(p,'$.**."Spilled Partitions" ? (@ > 0)') THEN
      RAISE EXCEPTION 'unexpected sparse representation at %',budget; END IF;
    IF EXISTS (WITH got AS (SELECT k FROM member_probe p WHERE NOT EXISTS (SELECT FROM member_build b WHERE b.k=p.k)),
        wanted(k) AS (VALUES (NULL::bigint),(-66),(8127))
      (TABLE got EXCEPT ALL TABLE wanted) UNION ALL (TABLE wanted EXCEPT ALL TABLE got))
      THEN RAISE EXCEPTION 'lost members at %',budget; END IF;
  END LOOP;
END $$;
ROLLBACK;
-- A duplicate range longer than an output batch resumes at the next row ID.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL vexec.batch_rows=1024;
SET LOCAL enable_mergejoin=off;
SET LOCAL enable_nestloop=off;
SET LOCAL work_mem='16MB';
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE range_build(k bigint, v int);
INSERT INTO range_build SELECT CASE WHEN i%17=0 THEN NULL WHEN i%3=0 THEN -1 ELSE 1 END,i
  FROM generate_series(1,6500)i;
CREATE TEMP TABLE range_probe(k int, f int);
INSERT INTO range_probe SELECT CASE WHEN i=1 THEN NULL WHEN i=2 THEN -1 WHEN i=3 THEN 1 ELSE 0 END,i
  FROM generate_series(1,30000)i;
ANALYZE range_build,range_probe;
CREATE TEMP VIEW range_matches AS SELECT p.f,b.v FROM range_probe p JOIN range_build b
  ON p.k=b.k AND (p.f+b.v)%5<>0;
CREATE TEMP TABLE range_ref AS TABLE range_matches;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) TABLE range_matches' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Contiguous Build Row IDs"') THEN
    RAISE EXCEPTION 'duplicate build did not use row-ID ranges'; END IF;
  IF EXISTS ((TABLE range_ref EXCEPT ALL TABLE range_matches) UNION ALL
             (TABLE range_matches EXCEPT ALL TABLE range_ref)) THEN
    RAISE EXCEPTION 'duplicate range lost or repeated a payload'; END IF;
END $$;
ROLLBACK;
-- 16091 and 94704 have the same low 32 bits after murmurhash64.
-- Real collisions, duplicate payloads and sparse probe rows all need full equality.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL work_mem='64MB';
SET LOCAL enable_mergejoin=off;
SET LOCAL enable_nestloop=off;
CREATE TEMP TABLE fp_build AS SELECT i, (i*101)::bigint k, i%9 b, md5(i::text) t
  FROM generate_series(1,5000)i;
INSERT INTO fp_build VALUES (5001,16091,3,'both'),(5002,94704,3,'both'),(5003,16091,3,'both');
CREATE TEMP TABLE fp_probe AS SELECT k,b,t FROM fp_build UNION ALL
  SELECT CASE WHEN i%2=0 THEN 16091 END,3,'both' FROM generate_series(1,9000)i;
ANALYZE fp_build,fp_probe;
DO $$
DECLARE keys text; q text; p jsonb; r record; expected record;
BEGIN
  FOREACH keys IN ARRAY ARRAY['k','k,b','t'] LOOP
    q := 'SELECT count(*) n,sum(i) s FROM fp_probe LEFT JOIN fp_build USING ('||keys||')';
    SET LOCAL vexec.mode=off;
    EXECUTE q INTO expected;
    SET LOCAL vexec.mode=force;
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) '||q INTO p;
    IF NOT jsonb_path_exists(p,'$.**."Fingerprint Probe Batches" ? (@ > 0)') THEN
      RAISE EXCEPTION 'missing fingerprint probes for %',keys; END IF;
    EXECUTE q INTO r;
    IF r IS DISTINCT FROM expected THEN RAISE EXCEPTION 'collision or unmatched row lost'; END IF;
  END LOOP;
END $$;
ROLLBACK;
-- Only a strict right join key can witness the absence of a matching row.
BEGIN;
CREATE TEMP TABLE missing_left(k int,t int);
CREATE TEMP TABLE missing_right(k int,t int,val int);
CREATE TEMP TABLE missing_dim(k int);
INSERT INTO missing_left VALUES (1,1),(1,1),(2,2),(3,NULL),(4,4);
INSERT INTO missing_right VALUES (1,1,NULL),(1,1,NULL),(2,2,9),(3,NULL,1);
INSERT INTO missing_dim VALUES (1),(1),(2),(3),(4);
DO $$
DECLARE col text; q text; p jsonb;
BEGIN
  FOREACH col IN ARRAY ARRAY['k','val'] LOOP
    q := format('SELECT l.k FROM missing_left l LEFT JOIN missing_right r
      ON l.k=r.k AND l.t=r.t JOIN missing_dim d ON d.k=l.k WHERE r.%I IS NULL',col);
    SET LOCAL vexec.mode=off;
    EXECUTE 'CREATE TEMP TABLE absent_ref AS '||q;
    SET LOCAL vexec.mode=auto;
    EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
    IF col='k' AND p::text NOT LIKE '%Anti%' THEN RAISE EXCEPTION 'missing anti join'; END IF;
    EXECUTE 'CREATE TEMP TABLE absent_got AS '||q;
    IF EXISTS ((TABLE absent_ref EXCEPT ALL TABLE absent_got) UNION ALL
               (TABLE absent_got EXCEPT ALL TABLE absent_ref)) THEN RAISE EXCEPTION 'anti join differs'; END IF;
    DROP TABLE absent_ref,absent_got;
  END LOOP;
END $$;
ROLLBACK;
-- The two integer domains overlap completely; only a few pairs match.
-- Include old tuples with an ADD COLUMN default, duplicates and NULL keys.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_nestloop=off;
SET LOCAL enable_mergejoin=off;
CREATE TEMP TABLE pair_p AS SELECT i, (i%89)::smallint a, NULL::text pad FROM generate_series(1,32000)i;
ALTER TABLE pair_p ADD COLUMN b bigint DEFAULT 7;
INSERT INTO pair_p VALUES (32001,7,'after alter',NULL),(32002,NULL,NULL,7);
CREATE TEMP TABLE pair_b AS SELECT i%89 a,(i%89)::int b,i v FROM generate_series(1,3200)i;
ANALYZE pair_p,pair_b;
DO $$
DECLARE q text := 'SELECT count(*),sum(i::bigint+v) FROM pair_p JOIN pair_b USING(a,b)';
  p jsonb; ref record; got record; budget text;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO ref;
  SET LOCAL vexec.mode=force;
  FOREACH budget IN ARRAY ARRAY['16MB','64kB'] LOOP
    PERFORM set_config('work_mem',budget,true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    IF NOT jsonb_path_exists(p,'$.**."Rows Removed by Composite Key" ? (@ > 0)')
      THEN RAISE EXCEPTION 'composite heap filter inactive at %',budget; END IF;
    EXECUTE q INTO got;
    IF got IS DISTINCT FROM ref THEN RAISE EXCEPTION 'composite join differs at %',budget; END IF;
  END LOOP;
END $$;
ROLLBACK;
-- Surviving rows gather the original payload, including repeated join rows
-- and nullable text/numeric values. Each consumer finishes before reuse.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_mergejoin=off;
SET LOCAL enable_nestloop=off;
SET LOCAL join_collapse_limit=1;
SET LOCAL vexec.enable_join_filter=off;
SET LOCAL vexec.batch_rows=1024;
CREATE TEMP TABLE def_fact AS SELECT i, i%200 a, i%97 b,
  CASE WHEN i%7<>0 THEN repeat(md5(i::text),4) END t,
  (nullif(i%401,0)::numeric/100)::numeric(12,2) v FROM generate_series(1,18000)i;
CREATE TEMP TABLE def_many AS SELECT i%200 a, i AS tag FROM generate_series(1,800)i;
CREATE TEMP TABLE def_few AS SELECT i b FROM generate_series(1,5)i;
ANALYZE def_fact,def_many,def_few;
CREATE TEMP VIEW def_rows AS SELECT f.i,f.t,f.v,m.tag FROM (def_fact f
  JOIN def_many m ON f.a=m.a) JOIN def_few d ON f.b=d.b;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE def_ref AS TABLE def_rows;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb; fmt text;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) TABLE def_rows' INTO p;
    IF NOT jsonb_path_exists(p,'$.**."Probe Payload Values Deferred" ? (@ > 0)')
      THEN RAISE EXCEPTION 'no deferred payload in %',fmt; END IF;
    IF EXISTS ((TABLE def_ref EXCEPT ALL TABLE def_rows) UNION ALL
               (TABLE def_rows EXCEPT ALL TABLE def_ref)) THEN
      RAISE EXCEPTION 'deferred payload mismatch in %',fmt; END IF;
  END LOOP;
  INSERT INTO def_few SELECT i FROM generate_series(200,12200)i;
  ANALYZE def_few;
  SET LOCAL work_mem='64kB';
  IF EXISTS ((TABLE def_ref EXCEPT ALL TABLE def_rows) UNION ALL
             (TABLE def_rows EXCEPT ALL TABLE def_ref)) THEN
    RAISE EXCEPTION 'payload mismatch with a spilling join'; END IF;
END $$;
ROLLBACK;
-- Fixed spill records preserve NULL payloads and floating-point bits on
-- both sides, including outer joins and repeated partition reads.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL enable_mergejoin=off;
SET LOCAL enable_nestloop=off;
CREATE TEMP TABLE spill_fixed_o AS SELECT i,NULLIF(i%11,0)::smallint AS a,
  CASE WHEN i%17=0 THEN NULL WHEN i%7=0 THEN '-0'::float8
       WHEN i%5=0 THEN 'NaN'::float8 ELSE i::float8/3 END AS f
  FROM generate_series(1,15000)i;
CREATE TEMP TABLE spill_fixed_i AS SELECT i,NULLIF(i%13,0)::bigint AS b
  FROM generate_series(1,12000)i;
ANALYZE spill_fixed_o;
ANALYZE spill_fixed_i;
DO $$
DECLARE fmt text; kind text; q text; p jsonb;
BEGIN
  SET LOCAL work_mem='64kB';
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH kind IN ARRAY ARRAY['INNER','LEFT','RIGHT'] LOOP
      q:='SELECT o.i,encode(float8send(o.f),''hex'') AS f,j.b
        FROM spill_fixed_o o '||kind||' JOIN spill_fixed_i j ON o.i=j.i';
      SET LOCAL vexec.mode=off;
      EXECUTE 'CREATE TEMP TABLE spill_fixed_ref AS '||q;
      SET LOCAL vexec.mode=force;
      EXECUTE 'CREATE TEMP TABLE spill_fixed_got AS '||q;
      IF EXISTS ((TABLE spill_fixed_ref EXCEPT ALL TABLE spill_fixed_got) UNION ALL
                 (TABLE spill_fixed_got EXCEPT ALL TABLE spill_fixed_ref)) THEN
        RAISE EXCEPTION 'fixed spill differs in % for % join',fmt,kind; END IF;
      DROP TABLE spill_fixed_ref,spill_fixed_got;
      EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) '||q INTO p;
      IF NOT jsonb_path_exists(p,'$.**."Spilled Rows" ? (@ > 0)') THEN
        RAISE EXCEPTION 'fixed spill was not exercised: %',p; END IF;
    END LOOP;
  END LOOP;
END $$;
ROLLBACK;
-- An on-demand integer probe can skip rejected slots before forming
-- batches. Compare complete results with duplicate keys, NULLs and
-- qualifying and rejected pairs in the same build chain.
BEGIN;
SET LOCAL enable_nestloop=off;
SET LOCAL enable_mergejoin=off;
DO $$
DECLARE q text := $query$
  WITH p AS MATERIALIZED (
    SELECT i, (NULLIF(i,50)-100)::int2 AS k,
           (NULLIF(i%7,0)-3)::bigint AS z
    FROM generate_series(1,600) i
  ), b AS MATERIALIZED (
    SELECT i, (NULLIF(CASE WHEN i>100 THEN i-100 ELSE i END,60)-100)::bigint AS k,
           (NULLIF(i%7,0)-3)::int4 AS z
    FROM generate_series(1,120) i
  )
  SELECT p.i AS probe, b.i AS build, p.z, b.z AS build_zone
  FROM p JOIN b ON p.k=b.k AND p.z<>b.z
$query$;
  fmt text;
  plan jsonb;
BEGIN
  SET LOCAL vexec.mode=off;
  EXECUTE 'CREATE TEMP TABLE probe_ref AS '||q;
  SET LOCAL vexec.mode=force;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE 'CREATE TEMP TABLE probe_got AS '||q;
    IF EXISTS ((TABLE probe_ref EXCEPT ALL TABLE probe_got) UNION ALL
               (TABLE probe_got EXCEPT ALL TABLE probe_ref)) THEN
      RAISE EXCEPTION 'on-demand integer probe output differs in %', fmt;
    END IF;
    DROP TABLE probe_got;
    EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) '||q INTO plan;
    IF NOT jsonb_path_exists(plan,'$.**."Probe Rows Rejected Before Batching" ? (@ > 0)') THEN
      RAISE EXCEPTION 'on-demand integer probe was not exercised in %', fmt;
    END IF;
  END LOOP;
END $$;
ROLLBACK;
