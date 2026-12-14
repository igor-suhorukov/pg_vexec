-- SPDX-License-Identifier: Apache-2.0
-- Compare wildcard projections and selections with the native evaluator.
BEGIN;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE tokens(t text);
INSERT INTO tokens VALUES ('a'),('é'),('_'),('%'),(chr(92)),(' ');
SELECT getdatabaseencoding()='UTF8' AS isutf8 \gset
\if :isutf8
INSERT INTO tokens SELECT t FROM (VALUES ('中'),('😀'),(U&'e\0301')) w(t)
  WHERE getdatabaseencoding()='UTF8';
\endif
CREATE TEMP TABLE strings AS
  SELECT row_number() OVER () AS id,s FROM (
    SELECT a.t||b.t||c.t AS s FROM tokens a,tokens b,tokens c
    UNION ALL SELECT t FROM tokens
    UNION ALL VALUES (NULL::text),(''),('ab'),('a_x'),('a%x')
  ) r;
CREATE TEMP TABLE pats AS
  SELECT DISTINCT a.t||b.t||c.t AS pat
  FROM (SELECT t FROM tokens WHERE t<>chr(92) UNION ALL SELECT '') a,
       (VALUES ('_'),('__'),('_a_'),('_%_')) b(t),
       (SELECT t FROM tokens WHERE t<>chr(92) UNION ALL SELECT '') c;
ANALYZE strings;
DO $$
DECLARE pat text; q text; ref text[]; actual text[];
BEGIN
  FOR pat IN SELECT * FROM pats LOOP
    q := format('SELECT array_agg(x::text ORDER BY id) FROM
         (SELECT id, s LIKE %L, s NOT LIKE %L, s::char(5) LIKE %L FROM strings) x',
         pat,pat,pat);
    SET LOCAL vexec.mode=off;
    EXECUTE q INTO ref;
    SET LOCAL vexec.mode=force;
    EXECUTE q INTO actual;
    IF ref IS DISTINCT FROM actual THEN
      RAISE EXCEPTION 'wildcard mismatch for %',pat;
    END IF;
    q := format('SELECT array_agg(id::text ORDER BY id) FROM strings WHERE s LIKE %L',pat);
    SET LOCAL vexec.mode=off;
    EXECUTE q INTO ref;
    SET LOCAL vexec.mode=force;
    EXECUTE q INTO actual;
    IF ref IS DISTINCT FROM actual THEN
      RAISE EXCEPTION 'wildcard selection mismatch for %',pat;
    END IF;
  END LOOP;
END $$;
SET LOCAL vexec.mode=off;
SELECT getdatabaseencoding(),(SELECT count(*) FROM strings),count(*) FROM pats;
ROLLBACK;
