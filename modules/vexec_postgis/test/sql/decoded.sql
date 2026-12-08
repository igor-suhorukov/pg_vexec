-- SPDX-License-Identifier: Apache-2.0
-- Shared decoding across targets and different CASE masks, with ordered
-- scalar redo for unsupported boxes and non-point accessors.
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS postgis;
RESET client_min_messages;

CREATE FUNCTION decoded_answer(q text, mode text, fmt text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE result text;
BEGIN
  PERFORM set_config('vexec.mode', mode, true);
  PERFORM set_config('vexec.batch_format', fmt, true);
  BEGIN
    EXECUTE format('SELECT md5(coalesce(string_agg(x::text, '','' ORDER BY x::text COLLATE "C"), '''')) FROM (%s) x', q) INTO result;
  EXCEPTION WHEN OTHERS THEN
    result := SQLSTATE || ': ' || SQLERRM;
  END;
  RETURN result;
END $$;

CREATE TABLE decoded_geoms AS SELECT id, g FROM geoms;
INSERT INTO decoded_geoms VALUES
 (1001, NULL), (1002, 'POINT M (0.1 0.2 9)'),
 (1003, 'POINT ZM (0.1 0.2 30 9)'), (1004, 'POINT Z (0.1 0.2 90)'),
 (1005, 'LINESTRING M (0 0 3, 1 1 7)'),
 (1006, 'LINESTRING ZM (0 0 2 3, 1 1 4 7)'),
 (1007, 'POINT Z EMPTY'), (1008, 'POINT M EMPTY'),
 (1009, 'POINT ZM (0 0 NaN 1)'), (1010, ST_MakePointM(0,0,'Infinity'::float8)),
 (1011, 'POINT ZM (1e39 -1e39 1e39 1e39)'),
 (1012, 'LINESTRING M (0 0 3,1 1 7,2 0 2)'),
 (1013, 'LINESTRING ZM (0 0 2 3,1 1 4 7,2 0 3 2)');
ANALYZE decoded_geoms;

-- Pairwise operations exercise both empty/NULL sides, mixed dimensions,
-- cached and computed boxes, toast, nonfinite and unsupported geometries.
WITH queries(q) AS (VALUES
 ('SELECT a.id,b.id,a.g && b.g,a.g ~= b.g,a.g ~ b.g,a.g @ b.g,a.g << b.g,a.g &< b.g,a.g <<| b.g,a.g &<| b.g,a.g &> b.g,a.g >> b.g,a.g |&> b.g,a.g |>> b.g FROM decoded_geoms a,decoded_geoms b'),
 ('SELECT a.id,b.id,a.g &&& b.g,a.g ~~ b.g,a.g @@ b.g,a.g ~~= b.g FROM decoded_geoms a,decoded_geoms b'),
 ('SELECT id, ST_X(g),ST_Y(g),ST_SRID(g),g && g,g &&& g FROM decoded_geoms WHERE GeometryType(g) = ''POINT'''),
 ('SELECT id, CASE WHEN id % 2 = 0 THEN g && g END, CASE WHEN id % 3 = 0 THEN g &&& g END, ST_SRID(g), g << g FROM decoded_geoms'),
 ('SELECT id, ST_X(g),ST_Y(g) FROM decoded_geoms ORDER BY id'),
 ('SELECT id, ST_X(g),ST_Y(g) FROM decoded_geoms WHERE id < 2 LIMIT 1')),
 configs(fmt, rows) AS (VALUES ('postgres','1024'),('postgres','4096'),('arrow','2048'))
SELECT fmt, rows, bool_and(decoded_answer(q,'off',fmt) = decoded_answer(q,'force',fmt)) AS same
FROM queries CROSS JOIN configs CROSS JOIN LATERAL (SELECT set_config('vexec.batch_rows', rows, true)) s
GROUP BY fmt, rows ORDER BY fmt, rows;

-- Non-overlapping CASE arms request disjoint parts of the same cache.
CREATE TABLE decoded_points AS
SELECT i, ST_SetSRID(ST_MakePoint(i * 0.1, i * 1e-50), 4326) g
FROM generate_series(1, 1025) i;
WITH query(q) AS (VALUES ('SELECT i, CASE WHEN i % 2 = 0 THEN ST_X(g) END,CASE WHEN i % 2 = 1 THEN ST_Y(g) END,ST_X(g),ST_Y(g),ST_SRID(g),g && ''POINT(50 0)''::geometry FROM decoded_points'))
SELECT decoded_answer(q,'off','postgres') = decoded_answer(q,'force','arrow') AS shared_masks FROM query;
CREATE FUNCTION decoded_reuse() RETURNS bool LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
  PERFORM set_config('vexec.mode','force',true);
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON) SELECT ST_X(g),ST_Y(g),ST_SRID(g) FROM decoded_points' INTO p;
  RETURN (p->0->'Plan'->>'Values Decoded')::int = 1025 AND
         (p->0->'Plan'->>'Decoded Values Reused')::int = 2050;
END $$;
SELECT decoded_reuse() AS decoded_once;
-- SIMD tails, column/column and broadcast operands, and incremental masks.
CREATE TABLE box_batches AS
SELECT i, CASE WHEN i%19=0 THEN NULL WHEN i%23=0 THEN 'POINT Z EMPTY'::geometry
 WHEN i%29=0 THEN 'POINT(NaN 0)'::geometry
 WHEN i%3=0 THEN ST_MakePointM(i%31,i%17,i%7)
 ELSE ST_MakePoint(i%31,i%17,i%5,i%7) END g,
 ST_MakeEnvelope(i%13,i%11,i%13+2,i%11+3) h
FROM generate_series(1,8197) i;
DO $$
DECLARE op text; q text; fmt text; expected text;
BEGIN
  FOREACH op IN ARRAY ARRAY['&&','~=','~','@','<<','&<','<<|','&<|','&>','>>','|&>','|>>','&&&','~~','@@','~~='] LOOP
    FOREACH q IN ARRAY ARRAY[
      format('SELECT i,g %s h FROM box_batches',op),
      format('SELECT i,g %s ''LINESTRING ZM(0 0 0 0,10 10 2 3)''::geometry FROM box_batches',op),
      format('SELECT i,''LINESTRING ZM(0 0 0 0,10 10 2 3)''::geometry %s g FROM box_batches',op)]
    LOOP
      expected := decoded_answer(q,'off','postgres');
      FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
        IF expected IS DISTINCT FROM decoded_answer(q,'force',fmt) THEN
          RAISE EXCEPTION 'packed box mismatch for % in %',q,fmt;
        END IF;
      END LOOP;
    END LOOP;
  END LOOP;
  q := 'SELECT i,CASE WHEN i%3=0 THEN g && h END,CASE WHEN i%3=1 THEN g &&& h END,g << h,g &&& h FROM box_batches';
  IF decoded_answer(q,'off','postgres') IS DISTINCT FROM decoded_answer(q,'force','arrow') THEN
    RAISE EXCEPTION 'packed mask reuse mismatch';
  END IF;
END $$;
DROP TABLE box_batches;
DROP FUNCTION decoded_reuse();
DROP TABLE decoded_points, decoded_geoms;
DROP FUNCTION decoded_answer(text,text,text);
RESET vexec.batch_rows;
