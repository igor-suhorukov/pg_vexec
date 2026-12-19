-- SPDX-License-Identifier: Apache-2.0
-- The extension need not be in public, and a same-named type is insufficient.
\pset format unaligned
CREATE SCHEMA gis;
CREATE EXTENSION postgis SCHEMA gis;
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
CREATE DOMAIN public.geometry AS bytea;
CREATE TABLE impostor(g public.geometry) USING vexec_duckdb;
INSERT INTO impostor VALUES (decode('00ff', 'hex'));
SELECT encode(g, 'hex') FROM impostor;
DROP TABLE impostor;
DROP DOMAIN public.geometry;
SET search_path = public, gis;
SET vexec.mode = off;
SET max_parallel_workers_per_gather = 0;
CREATE DOMAIN point_domain AS geometry(Point,4326);
CREATE TABLE domain_geo (g point_domain) USING vexec_duckdb;
INSERT INTO domain_geo VALUES ('SRID=4326;POINT(1 2)');
SELECT ST_AsEWKT(g) FROM domain_geo;
SET vexec.mode = force;
SELECT ST_AsEWKT(g) FROM domain_geo;
SET vexec.mode = off;
DROP TABLE domain_geo;
DROP DOMAIN point_domain;
CREATE TABLE shapes (id int, a geometry, b geography, c geometry(Point,4326), note text)
    USING vexec_duckdb;
INSERT INTO shapes VALUES
  (1, 'SRID=3857;POINT ZM(1 2 3 4)', 'SRID=4326;POINT(20 30)', 'POINT(1 2)', 'one'),
  (2, 'LINESTRING M(1 2 3,4 5 6)', NULL, 'POINT EMPTY', 'two'),
  (3, 'SRID=4326;CIRCULARSTRING(0 0,1 1,2 0)', 'POINT EMPTY', NULL, NULL),
  (4, NULL, NULL, NULL, 'four'),
  (5, 'SRID=32631;GEOMETRYCOLLECTION(POINT(1 2),LINESTRING(1 2,3 4))', 'POINT(0 0)', 'POINT(5 6)', '');
COPY shapes (id,a,c) FROM STDIN;
6	SRID=4326;POLYGON((0 0,1 0,1 1,0 0))	POINT(6 7)
7	POINT EMPTY	\N
\.
SELECT id, ST_AsEWKT(a), ST_AsEWKT(b), ST_AsEWKT(c), note FROM shapes ORDER BY id;
SELECT id, ST_AsEWKT(c), ST_AsEWKT(a) FROM shapes WHERE ctid IN ('(0,1)','(0,3)','(0,6)') ORDER BY id;
INSERT INTO shapes (c) VALUES ('SRID=3857;POINT(1 2)');
INSERT INTO shapes (c) VALUES ('LINESTRING(0 0,1 1)');
BEGIN;
INSERT INTO shapes (a) VALUES ('SRID=4326;POINT(0 0)');
ROLLBACK;
ANALYZE shapes;
SET vexec.mode = force;
SET vexec.batch_format = arrow;
SELECT id, ST_AsEWKT(c), ST_AsEWKT(b), ST_AsEWKT(a) FROM shapes ORDER BY id;
SELECT id, ST_SRID(a), ST_X(c) FROM shapes WHERE c IS NOT NULL AND NOT ST_IsEmpty(c) ORDER BY id;

-- Keep the receive function's behavior across changes of SRID and layout.
CREATE TABLE mixed_points (id int, g geometry) USING vexec_duckdb;
INSERT INTO mixed_points VALUES
  (1,'SRID=4326;POINT(1 2)'), (2,'SRID=4326;POINT(-3 4)'),
  (3,'SRID=3857;POINT(5 6)'), (4,'SRID=3857;POINT EMPTY'),
  (5,'SRID=3857;POINT(7 -8)'), (6,'POINT(9 10)'),
  (7,'SRID=3857;POINT Z(11 12 13)'), (8,'SRID=4326;POINT(14 15)');
SELECT id, ST_AsEWKT(g) FROM mixed_points ORDER BY id;
DROP TABLE mixed_points;
-- Exercise multiple vectors, varying validity masks, parallel reads and TOAST.
SET vexec.mode = off;
CREATE TABLE source_geo USING heap AS
SELECT i, CASE WHEN i%7<>0 THEN ST_SetSRID(ST_Point(i%120,i%60),4326) END AS g,
       CASE WHEN i%11<>0 THEN ST_SetSRID(ST_Point(i%120,i%60),4326)::geography END AS gg,
       CASE WHEN i%101=0 THEN ST_Buffer(ST_Point(0,0),1,512)
            WHEN i%3=0 THEN ST_GeomFromText('CIRCULARSTRING(0 0,1 1,2 0)',3857)
            ELSE ST_SetSRID(ST_Point(i%11,1),3857) END AS shape
FROM generate_series(1,125003) i;
CREATE TABLE target_geo (LIKE source_geo) USING vexec_duckdb;
SET vexec.mode = force;
INSERT INTO target_geo SELECT * FROM source_geo;
ANALYZE target_geo;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET max_parallel_workers_per_gather = 2;
ALTER TABLE target_geo SET (parallel_workers = 2);
SELECT count(*), count(g), count(gg), sum(ST_X(g)), sum(ST_SRID(shape)) FROM target_geo;
SELECT count(*) AS mismatches FROM target_geo d JOIN source_geo h USING (i)
WHERE ST_AsEWKB(d.g) IS DISTINCT FROM ST_AsEWKB(h.g)
   OR ST_AsBinary(d.gg) IS DISTINCT FROM ST_AsBinary(h.gg)
   OR ST_AsEWKB(d.shape) IS DISTINCT FROM ST_AsEWKB(h.shape);
SET vexec.mode = off;
SELECT count(*) AS mismatches FROM target_geo d JOIN source_geo h USING (i)
WHERE ST_AsEWKB(d.g) IS DISTINCT FROM ST_AsEWKB(h.g)
   OR ST_AsBinary(d.gg) IS DISTINCT FROM ST_AsBinary(h.gg)
   OR ST_AsEWKB(d.shape) IS DISTINCT FROM ST_AsEWKB(h.shape);
-- Only the final partial group intersects these literal bounds.
CREATE TABLE ordered_points (i int, g geometry(Point,4326)) USING vexec_duckdb;
INSERT INTO ordered_points SELECT i, ST_SetSRID(ST_Point(i,0),4326)
    FROM generate_series(1,125003) i;
INSERT INTO ordered_points VALUES (125004,'POINT EMPTY'), (125005,NULL);
ANALYZE ordered_points;
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
SELECT count(*), sum(i) FROM ordered_points
    WHERE ST_DWithin(g, 'SRID=4326;POINT(125002 0)', 1);
SELECT count(*), sum(i) FROM ordered_points
    WHERE ST_DWithin(ST_MakeEnvelope(125001,-1,125002,1,4326), g, 1);
SELECT i FROM ordered_points WHERE ST_Intersects(ST_MakeEnvelope(125002,-1,125003,1,4326), g) ORDER BY i;
SELECT i FROM ordered_points WHERE g && ST_MakeEnvelope(125003,-1,125004,1,4326);
SELECT count(*) FROM ordered_points WHERE ST_DWithin(g, 'SRID=4326;POINT(-10 0)', 0);
SELECT count(*) FROM ordered_points WHERE ST_DWithin(g, 'SRID=3857;POINT(-10 0)', 1);
-- A fallback curve shares a group with a far-away native point.
CREATE TABLE curves (id int, a geometry) USING vexec_duckdb;
INSERT INTO curves (id,a) VALUES
    (9,'SRID=4326;POINT(90 90)'), (10,'SRID=4326;CIRCULARSTRING(0 0,1 1,2 0)');
SELECT id FROM curves WHERE a && ST_MakeEnvelope(-1,-1,3,3,4326) ORDER BY id;
DROP TABLE curves, ordered_points;
SET vexec.mode = off;
ALTER TABLE shapes DROP COLUMN a;
ALTER TABLE shapes RENAME COLUMN c TO renamed;
INSERT INTO shapes (id,renamed) VALUES (8,'POINT(8 9)');
SELECT id, ST_AsEWKT(renamed) FROM shapes ORDER BY id;
-- PostGIS accepts an unchecked polygon and a one-point line via hex EWKB.
CREATE TABLE invalid_shapes (id int, g geometry) USING vexec_duckdb;
INSERT INTO invalid_shapes VALUES
 (1, '010200000001000000000000000000F03F0000000000000040'),
 (2, '0103000000010000000400000000000000000000000000000000000000000000000000F03F0000000000000000000000000000F03F000000000000F03F0000000000000000000000000000F03F');
SELECT id, ST_AsText(g), ST_AsText(ST_MakeValid(g)) FROM invalid_shapes ORDER BY id;
CREATE INDEX invalid_id ON invalid_shapes(id);
UPDATE invalid_shapes SET g = ST_MakeValid(g) WHERE id = 2;
DELETE FROM invalid_shapes WHERE id = 1;
SET vexec.mode = force;
SELECT id, ST_IsValid(g) FROM invalid_shapes;
SET vexec.mode = off;
DROP TABLE invalid_shapes;
-- Stock PostGIS can omit empty geometry matches from BRIN candidate ranges.
-- Include an empty-first range, an entirely empty range, and appended rows.
CREATE TABLE brin_geo (id int, g geometry) USING vexec_duckdb;
INSERT INTO brin_geo SELECT i, CASE
    WHEN i = 1 OR i BETWEEN 292 AND 582 OR i % 377 = 0 THEN 'POINT EMPTY'::geometry
    WHEN i % 199 = 0 THEN NULL
    ELSE ST_MakePoint(i,i) END
FROM generate_series(1,1200) i;
CREATE INDEX brin_geo_g ON brin_geo USING brin(g) WITH (pages_per_range=1);
INSERT INTO brin_geo SELECT i, CASE WHEN i % 77 = 0 THEN 'POINT EMPTY'::geometry
    ELSE ST_MakePoint(i,i) END FROM generate_series(1201,1800) i;
-- The count depends on the table AM's block layout. Check progress and completion.
SELECT brin_summarize_new_values('brin_geo_g') > 0 AS summarized;
SELECT brin_summarize_new_values('brin_geo_g') = 0 AS complete;
CREATE TABLE brin_ref USING heap AS TABLE brin_geo;
CREATE INDEX brin_geo_id ON brin_geo(id);
CREATE FUNCTION has_bitmap_index(q text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        IF line LIKE '%Bitmap Index Scan%' THEN RETURN true; END IF;
    END LOOP;
    RETURN false;
END $$;
SET enable_seqscan = off;
SET enable_indexscan = off;
SET enable_bitmapscan = on;
SELECT has_bitmap_index('SELECT id FROM brin_geo WHERE g @ ST_MakeEnvelope(700,700,710,710)');
SELECT 'within', (SELECT array_agg(id ORDER BY id) FROM brin_geo WHERE g @ ST_MakeEnvelope(700,700,710,710))
    IS NOT DISTINCT FROM (SELECT array_agg(id ORDER BY id) FROM brin_ref WHERE g @ ST_MakeEnvelope(700,700,710,710));
SELECT 'contains', (SELECT array_agg(id ORDER BY id) FROM brin_geo WHERE g ~ ST_MakeEnvelope(700,700,710,710))
    IS NOT DISTINCT FROM (SELECT array_agg(id ORDER BY id) FROM brin_ref WHERE g ~ ST_MakeEnvelope(700,700,710,710));
SELECT 'overlap', (SELECT array_agg(id ORDER BY id) FROM brin_geo WHERE g && ST_MakeEnvelope(2,2,5,5))
    IS NOT DISTINCT FROM (SELECT array_agg(id ORDER BY id) FROM brin_ref WHERE g && ST_MakeEnvelope(2,2,5,5));
SELECT 'empty query', (SELECT count(*) FROM brin_geo WHERE g @ 'POINT EMPTY'::geometry)
    = (SELECT count(*) FROM brin_ref WHERE g @ 'POINT EMPTY'::geometry);
SET vexec.mode = force;
SELECT 'bitmap or', (SELECT array_agg(id ORDER BY id) FROM brin_geo WHERE g @ ST_MakeEnvelope(700,700,710,710) OR id=1799)
    IS NOT DISTINCT FROM (SELECT array_agg(id ORDER BY id) FROM brin_ref WHERE g @ ST_MakeEnvelope(700,700,710,710) OR id=1799);
SELECT 'bitmap and', (SELECT array_agg(id ORDER BY id) FROM brin_geo WHERE g @ ST_MakeEnvelope(700,700,710,710) AND id>600)
    IS NOT DISTINCT FROM (SELECT array_agg(id ORDER BY id) FROM brin_ref WHERE g @ ST_MakeEnvelope(700,700,710,710) AND id>600);
SET vexec.mode = off;
DROP INDEX brin_geo_g;
CREATE INDEX brin_geo_expr ON brin_geo USING brin(ST_Force2D(g)) WITH (pages_per_range=1);
SELECT 'expression', (SELECT array_agg(id ORDER BY id) FROM brin_geo WHERE ST_Force2D(g) @ ST_MakeEnvelope(700,700,710,710))
    IS NOT DISTINCT FROM (SELECT array_agg(id ORDER BY id) FROM brin_ref WHERE ST_Force2D(g) @ ST_MakeEnvelope(700,700,710,710));
RESET enable_seqscan;
RESET enable_indexscan;
RESET enable_bitmapscan;
DROP FUNCTION has_bitmap_index(text);
DROP TABLE brin_geo, brin_ref;
DROP TABLE source_geo, target_geo, shapes;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
DROP EXTENSION postgis;
DROP SCHEMA gis;
