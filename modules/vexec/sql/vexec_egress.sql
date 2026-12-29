-- SPDX-License-Identifier: Apache-2.0
--
-- vexec's egress (pg_vector_executor.md §3.15; §5 V10; vexec_egress.h): a
-- query's result as Arrow IPC messages, for an extension that serves Arrow
-- to clients, vexec_flight.  vexec_test.egress() runs a query into the
-- egress's receiver as a Flight session's statement goes, and
-- vexec_test.egress_params() reads a stream back through the egress's
-- parameter reader.  The clients' own checks -- every corpus type's Arrow
-- type and values, against adbc_driver_postgresql and psql -- are
-- vexec_flight's (its test/test_flight.py).

\i sql/vexec_corpus_setup.sql

-- batches of 1,024 rows, as before F24 (§3.38) made their rows a setting:
-- the corpus's 2,600 rows in three batches, the batches' edges between them
SET vexec.batch_rows = 1024;

-- the rows of the corpus whose values Arrow holds in every column
CREATE TEMP VIEW egress_corpus AS
  SELECT * FROM corpus WHERE id % 50 NOT IN (15, 16, 19, 20, 21, 23, 24, 26, 27, 28, 36);

SET vexec.mode = force;

-- Opt in to the PostgreSQL binary array extension, retaining dimensions
-- and element NULLs. Change the type and size in a valid binary frame.
CREATE FUNCTION pg_temp.egress_format(query text, fmt text, OUT rows int8, OUT batches int8,
    OUT vector_batches int8, OUT fields text[], OUT stream bytea)
  AS '$libdir/vexec_test', 'vexec_test_egress' LANGUAGE C STRICT;
DO $$
DECLARE
  e record;
  i integer;
  q text := $q$SELECT x FROM (VALUES ('[-1:0][4:5]={{1,NULL},{3,4}}'::int[]),
                                    ('{}'),(NULL)) a(x)$q$;
BEGIN
  SELECT * INTO e FROM pg_temp.egress_format(q,'z');
  IF e.fields <> ARRAY['x z postgresql.array'] OR
     (SELECT array_agg(p.row ORDER BY p.rownum) FROM vexec_test.egress_params(
          e.stream,ARRAY['int[]'::regtype]) p)
          IS DISTINCT FROM ARRAY['[-1:0][4:5]={{1,NULL},{3,4}}','{}','NULL'] OR
     (SELECT fields FROM vexec_test.egress(q)) <> ARRAY['x u'] THEN
    RAISE EXCEPTION 'wrong array mapping';
  END IF;
  i := position(array_send('[-1:0][4:5]={{1,NULL},{3,4}}'::int[]) IN e.stream) - 1;
  IF i < 0 THEN RAISE EXCEPTION 'missing binary array'; END IF;
  FOR j IN 8..12 BY 4 LOOP
    BEGIN
      PERFORM * FROM vexec_test.egress_params(set_byte(e.stream,i+j,127),ARRAY['int[]'::regtype]);
      RAISE EXCEPTION 'bad array accepted';
    EXCEPTION WHEN invalid_binary_representation THEN NULL;
    END;
  END LOOP;
END $$;

-- Arrow decimal routing must agree with PostgreSQL for every scale.
CREATE FUNCTION pg_temp.decimal_hash(numeric, integer) RETURNS integer
  AS '$libdir/vexec_test', 'vexec_test_decimal_hash' LANGUAGE C STRICT;
DO $$
BEGIN
  IF EXISTS (
      SELECT FROM generate_series(0,38) s
      CROSS JOIN (VALUES (0), (1), (-1000000), (-9223372036854775808),
                         (9223372036854775809), (99999999999999999999999999999999999999)) x(n)
      CROSS JOIN LATERAL (SELECT (n::text || 'e-' || s::text)::numeric AS v) vals
      WHERE pg_temp.decimal_hash(v,s) <> pg_catalog.hash_numeric(v)) THEN
    RAISE EXCEPTION 'decimal128 hash mismatch';
  END IF;
END $$;

-- OFFSET crosses a child boundary. Filtered rows do not count towards
-- the offset and a zero limit must not fetch a batch.
DO $$
DECLARE
  e record;
BEGIN
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT id FROM corpus UNION ALL SELECT id+1000000 FROM corpus OFFSET 2590 LIMIT 35');
  IF e.rows <> 35 OR e.batches <> e.vector_batches OR e.vector_batches < 2 THEN
    RAISE EXCEPTION 'unexpected append output';
  END IF;
  IF EXISTS (SELECT FROM vexec_test.egress_params(e.stream,'{int4}') WITH ORDINALITY
             WHERE (ordinality <= 10) IS DISTINCT FROM ("row"::int < 1000000)) THEN
    RAISE EXCEPTION 'unexpected append order or offset';
  END IF;
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT id FROM corpus WHERE id % 2 = 0 OFFSET 1290 LIMIT 100');
  IF e.rows <> 10 OR e.vector_batches = 0 THEN
    RAISE EXCEPTION 'unexpected filtered output';
  END IF;
  SELECT * INTO e FROM vexec_test.egress(
    '(SELECT id FROM corpus WHERE id % 2 = 0 OFFSET 1292 LIMIT 6)
     UNION ALL (SELECT id+1000000 FROM corpus OFFSET 10 LIMIT 20)
     OFFSET 4 LIMIT 7');
  IF e.rows <> 7 OR e.vector_batches < 2 OR EXISTS (
    SELECT FROM vexec_test.egress_params(e.stream,'{int4}') WITH ORDINALITY
    WHERE "row"::int <> CASE WHEN ordinality <= 2 THEN 2592+2*ordinality
                             ELSE 1000008+ordinality END) THEN
    RAISE EXCEPTION 'unexpected nested limit output';
  END IF;
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT b,a,b FROM (SELECT id a,id+100 b FROM corpus OFFSET 6 LIMIT 12) q LIMIT 3');
  IF e.rows <> 3 OR e.vector_batches <> e.batches OR e.vector_batches = 0 OR EXISTS (
    SELECT FROM vexec_test.egress_params(e.stream,'{int4,int4,int4}') WITH ORDINALITY
    WHERE "row" <> format('%s | %s | %s',106+ordinality,6+ordinality,106+ordinality)) THEN
    RAISE EXCEPTION 'unexpected projected vector output';
  END IF;
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT a FROM (SELECT id a FROM corpus LIMIT 5) q WHERE a = 2');
  IF e.rows <> 1 THEN
    RAISE EXCEPTION 'subquery filter was bypassed';
  END IF;
  SELECT * INTO e FROM vexec_test.egress('SELECT id FROM corpus LIMIT 0');
  IF e.rows <> 0 OR e.batches <> 0 THEN
    RAISE EXCEPTION 'limit zero fetched rows';
  END IF;
END $$;

-- The last requested row is the final lane in one batch. Its hidden
-- text key must stay valid through the next two batches.
CREATE TEMP TABLE egress_peers AS
SELECT i AS id, CASE WHEN i<=2201 THEN 'first' WHEN i<=3575 THEN 'second' END AS k,
       i%2 AS tag FROM generate_series(1,3681) i;
ANALYZE egress_peers;
DO $$
DECLARE
  e record;
BEGIN
  SET LOCAL max_parallel_workers_per_gather = 0;
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT id FROM egress_peers ORDER BY k FETCH FIRST 1024 ROWS WITH TIES');
  IF e.rows <> 2201 OR e.batches < 3 OR e.batches <> e.vector_batches OR
     (SELECT count(DISTINCT "row"::int) FROM vexec_test.egress_params(e.stream,'{int4}')
         WHERE "row"::int BETWEEN 1 AND 2201) <> 2201 THEN
    RAISE EXCEPTION 'lost vector peers across batches';
  END IF;
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT id FROM egress_peers ORDER BY k NULLS FIRST,tag OFFSET 2 FETCH NEXT 12 ROWS WITH TIES');
  IF e.rows <> 51 OR e.batches <> e.vector_batches OR EXISTS (
    SELECT FROM vexec_test.egress_params(e.stream,'{int4}')
    WHERE "row"::int <= 3575 OR "row"::int%2 <> 0) THEN
    RAISE EXCEPTION 'wrong NULL peers or offset';
  END IF;
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT id FROM egress_peers ORDER BY k OFFSET 2178 FETCH NEXT 30 ROWS WITH TIES');
  IF e.rows <> 1397 OR e.batches <> e.vector_batches OR EXISTS (
    SELECT FROM vexec_test.egress_params(e.stream,'{int4}') WITH ORDINALITY
    WHERE (ordinality <= 23) IS DISTINCT FROM ("row"::int <= 2201) OR "row"::int > 3575) THEN
    RAISE EXCEPTION 'unexpected next group after offset';
  END IF;
  SELECT * INTO e FROM vexec_test.egress(
    'SELECT id FROM egress_peers ORDER BY k FETCH FIRST 0 ROWS WITH TIES');
  IF e.rows <> 0 OR e.batches <> 0 THEN
    RAISE EXCEPTION 'zero peers fetched rows';
  END IF;
END $$;
-- The hidden tag is a prefix of the packed window order. The
-- boundary itself falls in one batch and its peers end in another.
ALTER TABLE egress_peers ALTER COLUMN id SET NOT NULL, ALTER COLUMN tag SET NOT NULL;
DO $$
DECLARE
  e record;
  p jsonb;
  q text := 'SELECT id, row_number() OVER (ORDER BY tag,id)
             FROM egress_peers ORDER BY tag OFFSET 17 FETCH NEXT 997 ROWS WITH TIES';
BEGIN
  SET LOCAL vexec.min_rows = 0;
  SET LOCAL max_parallel_workers_per_gather = 0;
  EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) '||q INTO p;
  IF p #>> '{0,Plan,Plans,0,Custom Plan Provider}' IS DISTINCT FROM 'StreamingWindow' THEN
    RAISE EXCEPTION 'missing streaming window below limit %',p;
  END IF;
  SELECT * INTO e FROM vexec_test.egress(q);
  IF e.rows <> 1823 OR e.batches < 2 OR e.vector_batches <> e.batches OR EXISTS (
    SELECT FROM vexec_test.egress_params(e.stream,'{int4,int8}') WITH ORDINALITY
    WHERE "row" IS DISTINCT FROM format('%s | %s',2*(ordinality+17),ordinality+17)) THEN
    RAISE EXCEPTION 'wrong window peers across batches';
  END IF;
END $$;
DROP TABLE egress_peers;

-- A streaming window can deliver its own columns to the Arrow receiver.
-- Compare every lane (including boundaries of sparse and partial batches)
-- with the same statement materialized by PostgreSQL.
CREATE TEMP TABLE egress_win AS
SELECT g AS i, (g / 1379) AS k, nullif(g % 31, 0) AS n,
       CASE WHEN g%7<>0 THEN repeat((g%13)::text,20) END AS val,
       CASE WHEN g%11<>0 THEN repeat((g%17)::text,20) END AS other
FROM generate_series(1,5603) g;
ANALYZE egress_win;
DO $$
DECLARE
  q text;
  layout text;
  e record;
  oracle record;
  p jsonb;
BEGIN
  FOREACH layout IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',layout,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT i, row_number() OVER w, sum(n) OVER w, lag(val,1,''start'') OVER w
       FROM egress_win WHERE i%9<>0
       WINDOW w AS (ROWS BETWEEN 9 PRECEDING AND CURRENT ROW)
       OFFSET 1019 LIMIT 3701',
      'SELECT i, count(*) FILTER (WHERE val<>other) OVER w,
              count(*) FILTER (WHERE other=val) OVER w, lag(val) OVER w
       FROM egress_win WINDOW w AS (ROWS UNBOUNDED PRECEDING)',
      'SELECT i, rank() OVER w, dense_rank() OVER w, lag(val) OVER w
       FROM egress_win WINDOW w AS ()'
    ] LOOP
      SELECT * INTO e FROM vexec_test.egress(q);
      IF e.vector_batches < 2 OR e.vector_batches <> e.batches THEN
        RAISE EXCEPTION 'expected streaming batches for % in %', q, layout;
      END IF;
      PERFORM set_config('vexec.mode','off',true);
      EXECUTE 'CREATE TEMP TABLE egress_ref(i,a,b,c) AS ' || q;
      PERFORM set_config('vexec.mode','force',true);
      SELECT * INTO oracle FROM vexec_test.egress('TABLE egress_ref');
      DROP TABLE egress_ref;
      IF e.rows <> oracle.rows OR EXISTS (
        SELECT FROM vexec_test.egress_params(e.stream,'{int4,int8,int8,text}') WITH ORDINALITY a
        FULL JOIN vexec_test.egress_params(oracle.stream,'{int4,int8,int8,text}') WITH ORDINALITY b
        USING(ordinality) WHERE a."row" IS DISTINCT FROM b."row") THEN
        RAISE EXCEPTION 'window values differ in %', q;
      END IF;
    END LOOP;
    -- Partitions have no relative SQL order. Check their combined
    -- multiset and require the declared physical route on each run.
    PERFORM set_config('work_mem',CASE layout WHEN 'arrow' THEN '64kB' ELSE '64MB' END,true);
    q := 'SELECT i, row_number() OVER w, sum(n) OVER w, lag(val,1,''start'') OVER w
          FROM egress_win WHERE i%9<>0
          WINDOW w AS (PARTITION BY k ORDER BY i ROWS BETWEEN 9 PRECEDING AND CURRENT ROW)';
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    IF NOT jsonb_path_exists(p,'$.**."Window Output Batches" ? (@ > 0)') OR
       (layout='postgres' AND NOT jsonb_path_exists(p,
           '$.**."Rows from Columnar Partitions" ? (@ == 4981)')) OR
       (layout='arrow' AND NOT jsonb_path_exists(p,'$.**."Spill Files" ? (@ > 0)')) THEN
      RAISE EXCEPTION 'unexpected partition storage %',p;
    END IF;
    SELECT * INTO e FROM vexec_test.egress(q);
    PERFORM set_config('vexec.mode','off',true);
    EXECUTE 'CREATE TEMP TABLE egress_ref(i,a,b,c) AS ' || q;
    PERFORM set_config('vexec.mode','force',true);
    SELECT * INTO oracle FROM vexec_test.egress('TABLE egress_ref');
    DROP TABLE egress_ref;
    IF e.rows<>4981 OR e.vector_batches<>e.batches OR e.vector_batches<2 OR EXISTS (
      SELECT "row" FROM vexec_test.egress_params(e.stream,'{int4,int8,int8,text}')
      EXCEPT ALL SELECT "row" FROM vexec_test.egress_params(oracle.stream,'{int4,int8,int8,text}')
    ) THEN RAISE EXCEPTION 'partitioned window mismatch for %',layout; END IF;
    SELECT * INTO e FROM vexec_test.egress(
      'SELECT i, row_number() OVER () FROM egress_win WHERE 1000/(i-26)<>0 LIMIT 10');
    IF e.rows <> 10 THEN RAISE EXCEPTION 'window LIMIT lost rows'; END IF;
  END LOOP;
END $$;
DROP TABLE egress_win;

-- every column's Arrow type: "name format", an extension's name after it
SELECT unnest(fields) AS field FROM vexec_test.egress('SELECT * FROM egress_corpus');

-- a vector node at the top, whose batches go out from its own buffers; a
-- row node at the top, a CTE Scan, whose rows the receiver gathers
CREATE TEMP TABLE egress_streams AS
  SELECT 'vector' AS path, * FROM vexec_test.egress('SELECT * FROM egress_corpus')
  UNION ALL
  SELECT 'row', * FROM vexec_test.egress(
    'WITH c AS MATERIALIZED (SELECT * FROM egress_corpus) SELECT * FROM c');
SELECT path, rows, batches, vector_batches > 0 AS from_vectors
FROM egress_streams ORDER BY path;

-- each stream is Arrow's IPC: a schema, its batches, the end; vexec's
-- reader reads it, and its writer writes it back as it was
SELECT s.path, m.n, m.kind FROM egress_streams s, LATERAL vexec_test.ipc_messages(s.stream) m
ORDER BY 1, 2;
SELECT path, vexec_test.ipc_reencode(stream) = stream AS rewritten,
       vexec_test.ipc_reencode(stream, false) = stream AS rewritten_unaligned
FROM egress_streams ORDER BY path;

-- each column, through each path and read back by the parameter reader as
-- its own type: its values, as its output function writes them
CREATE FUNCTION pg_temp.read_back(path text, col name)
RETURNS TABLE (extra int8, missing int8)
LANGUAGE plpgsql AS $$
DECLARE
	q text := format('SELECT %I FROM egress_corpus', col);
	t regtype;
BEGIN
	IF path = 'row' THEN
		q := format('WITH c AS MATERIALIZED (%s) SELECT * FROM c', q);
	END IF;
	SELECT a.atttypid::regtype INTO t
	FROM pg_attribute a WHERE a.attrelid = 'corpus'::regclass AND a.attname = col;
	CREATE TEMP TABLE IF NOT EXISTS egress_got (v text);
	CREATE TEMP TABLE IF NOT EXISTS egress_want (v text);
	TRUNCATE egress_got, egress_want;
	INSERT INTO egress_got
	  SELECT p.row FROM vexec_test.egress(q) e, LATERAL vexec_test.egress_params(e.stream, ARRAY[t]) p;
	EXECUTE format('INSERT INTO egress_want SELECT CASE WHEN %1$I IS NULL THEN ''NULL'' '
				   'ELSE format(''%%s'', %1$I) END FROM egress_corpus', col);
	RETURN QUERY
	  SELECT (SELECT count(*) FROM (TABLE egress_got EXCEPT ALL TABLE egress_want) x),
			 (SELECT count(*) FROM (TABLE egress_want EXCEPT ALL TABLE egress_got) x);
END $$;
SET client_min_messages = warning;
SELECT p.path, a.attname, r.extra, r.missing
FROM (VALUES ('vector'), ('row')) p(path), pg_attribute a,
     LATERAL pg_temp.read_back(p.path, a.attname) r
WHERE a.attrelid = 'corpus'::regclass AND a.attnum > 0 AND (r.extra > 0 OR r.missing > 0);
RESET client_min_messages;

-- a value its column's Arrow type cannot hold fails the statement, naming
-- the column, the type and the value's kind
SELECT rows FROM vexec_test.egress('SELECT d FROM corpus WHERE id % 50 = 15 AND d IS NOT NULL');
SELECT rows FROM vexec_test.egress('SELECT t FROM corpus WHERE id % 50 = 19 AND t IS NOT NULL');
SELECT rows FROM vexec_test.egress('SELECT ts FROM corpus WHERE id % 50 = 20 AND ts IS NOT NULL');
SELECT rows FROM vexec_test.egress('SELECT ts FROM corpus WHERE id % 50 = 24 AND ts IS NOT NULL');
SELECT rows FROM vexec_test.egress('SELECT iv FROM corpus WHERE id % 50 = 26 AND iv IS NOT NULL');
SELECT rows FROM vexec_test.egress('SELECT iv FROM corpus WHERE id % 50 = 28 AND iv IS NOT NULL');
SELECT rows FROM vexec_test.egress('SELECT n38_5 FROM corpus WHERE id % 50 = 36 AND n38_5 IS NOT NULL');
-- the last microsecond Arrow's timestamp holds goes out
SELECT rows FROM vexec_test.egress('SELECT ts FROM corpus WHERE id % 50 = 25');

-- an empty result: its schema, and the end
SELECT rows, batches, cardinality(fields) AS fields,
       (SELECT array_agg(kind ORDER BY n) FROM vexec_test.ipc_messages(stream)) AS messages
FROM vexec_test.egress('SELECT * FROM egress_corpus WHERE false');

-- parameters: a stream of the egress's, read as other types -- by
-- assignment, utf8 by the type's input function -- and refused where
-- neither applies
SELECT * FROM vexec_test.egress_params(
  (SELECT stream FROM vexec_test.egress('SELECT i2, i4, f4, n10_2, ''2026-10-06''::text FROM egress_corpus WHERE id BETWEEN 2 AND 4 ORDER BY id')),
  '{int8,numeric,float8,float8,date}');
SELECT * FROM vexec_test.egress_params(
  (SELECT stream FROM vexec_test.egress('SELECT tx FROM egress_corpus WHERE id = 2')), '{date}');
SELECT * FROM vexec_test.egress_params(
  (SELECT stream FROM vexec_test.egress('SELECT d FROM egress_corpus WHERE id = 2')), '{int4}');
SELECT * FROM vexec_test.egress_params(
  (SELECT stream FROM vexec_test.egress('SELECT d FROM egress_corpus WHERE id = 2')), '{int4,int4}');

-- the egress serves only while the vector executor is active
SET vexec.mode = off;
SELECT rows FROM vexec_test.egress('SELECT 1');
RESET vexec.mode;

DROP TABLE egress_streams;
DROP VIEW egress_corpus;
DROP TABLE corpus;
DROP FUNCTION corpus_null(int4, int4);
