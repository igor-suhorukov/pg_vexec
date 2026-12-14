-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
BEGIN;
SET LOCAL client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS postgis;
SET LOCAL vexec.mode = off;
SET LOCAL jit = off;
SET LOCAL max_parallel_workers_per_gather = 0;
CREATE TEMP TABLE sites (id int, g geometry(Point,3857));
CREATE TEMP TABLE anchors (LIKE sites);
INSERT INTO sites SELECT i, ST_Point(i%128,i/128,3857) FROM generate_series(0,12287) i;
INSERT INTO anchors SELECT i, ST_Point(i,(i*37)%96,3857) FROM generate_series(0,127) i;
-- Preserve duplicates, the 3-4-5 boundary and filtered NULL and empty inputs.
INSERT INTO sites VALUES (1,ST_Point(3,4,3857)),(1,ST_Point(3,4,3857)),
  (-1,NULL),(-2,'SRID=3857;POINT EMPTY'),(-3,ST_Point(3,4.000000000000001,3857)),
  (-4,ST_Point(-1e-20,0,3857));
INSERT INTO anchors VALUES (-1,NULL),(-2,'SRID=3857;POINT EMPTY'),(-3,ST_Point(1,0,3857));
CREATE FUNCTION pg_temp.radius_tree(stmt text) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE plan jsonb;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || stmt INTO plan;
  RETURN plan::text LIKE '%SpatialBoxJoin%';
END $$;
CREATE TEMP VIEW nearby AS
  SELECT a.id AS site,b.id AS anchor FROM sites a JOIN anchors b ON ST_Distance(a.g,b.g)<=5;
CREATE TEMP TABLE expected AS TABLE nearby;
SET LOCAL vexec.mode = auto;
SELECT pg_temp.radius_tree('TABLE nearby') AS before_analyze;
ANALYZE sites;
ANALYZE anchors;
SELECT pg_temp.radius_tree('TABLE nearby') AS inclusive,
  pg_temp.radius_tree('SELECT * FROM sites a JOIN anchors b ON 5>=ST_Distance(b.g,a.g)') AS commuted;
CREATE TEMP TABLE actual AS TABLE nearby;
SET LOCAL vexec.batch_format = arrow;
CREATE TEMP TABLE reversed AS
  SELECT a.id,b.id AS anchor FROM sites a JOIN anchors b ON 5>=ST_Distance(b.g,a.g);
SET LOCAL vexec.mode = off;
SELECT NOT EXISTS ((TABLE expected EXCEPT ALL TABLE actual) UNION ALL
                   (TABLE actual EXCEPT ALL TABLE expected)) AS same_pairs,
       NOT EXISTS ((TABLE expected EXCEPT ALL TABLE reversed) UNION ALL
                   (TABLE reversed EXCEPT ALL TABLE expected)) AS same_reversed;
SET LOCAL vexec.mode = auto;
SET LOCAL vexec.batch_format = postgres;
SELECT expr, pg_temp.radius_tree('SELECT * FROM sites a JOIN anchors b ON ' || expr) AS tree
FROM (VALUES ('ST_Distance(a.g,b.g)<5'),('ST_Distance(a.g,b.g)<=-1'),
  ('ST_Distance(a.g,b.g)<=0'),('ST_Distance(a.g,b.g)<=200'),
  ('ST_Distance(a.g,b.g)<=b.id'),('ST_Distance(a.g,b.g)<=''NaN'''),
  ('ST_Distance(a.g,b.g)<=''Infinity''')) t(expr) ORDER BY expr;
CREATE TEMP TABLE other_srid(g geometry(Point,4326));
CREATE TEMP TABLE loose(g geometry);
CREATE TEMP TABLE z(g geometry(PointZ,3857));
SET LOCAL vexec.mode = force;
SELECT pg_temp.radius_tree('SELECT FROM sites a JOIN other_srid b ON ST_Distance(a.g,b.g)<=5') AS mixed,
       pg_temp.radius_tree('SELECT FROM sites a JOIN loose b ON ST_Distance(a.g,b.g)<=5') AS untyped,
       pg_temp.radius_tree('SELECT FROM sites a JOIN z b ON ST_Distance(a.g,b.g)<=5') AS pointz;
SET LOCAL plan_cache_mode = force_generic_plan;
PREPARE param(float8) AS SELECT FROM sites a JOIN anchors b ON ST_Distance(a.g,b.g)<=$1;
SELECT pg_temp.radius_tree('EXECUTE param(5)') AS runtime_radius;
DEALLOCATE param;
-- A selective point join can justify a tree below the ordinary scan cutoff.
SET LOCAL vexec.mode = off;
TRUNCATE sites;
INSERT INTO sites SELECT i,ST_Point(i%128,i/128,3857) FROM generate_series(0,4095) i;
ANALYZE sites;
CREATE TEMP VIEW within_five AS
  SELECT a.id AS site,b.id AS anchor FROM sites a JOIN anchors b ON ST_DWithin(a.g,b.g,5);
CREATE TEMP TABLE small_expected AS TABLE within_five;
SET LOCAL vexec.mode = auto;
SELECT pg_temp.radius_tree('TABLE nearby') AS distance,
       pg_temp.radius_tree('TABLE within_five') AS dwithin,
       pg_temp.radius_tree('SELECT FROM sites a JOIN anchors b ON ST_DWithin(a.g,b.g,200)') AS broad,
       pg_temp.radius_tree('SELECT * FROM within_five LIMIT 1') AS limited;
CREATE TEMP TABLE small_actual AS TABLE within_five;
SET LOCAL vexec.mode = off;
SELECT NOT EXISTS ((TABLE small_expected EXCEPT ALL TABLE small_actual) UNION ALL
                   (TABLE small_actual EXCEPT ALL TABLE small_expected)) AS same_small;
SET LOCAL vexec.mode = auto;
SET LOCAL vexec.min_rows = 20000;
SELECT pg_temp.radius_tree('TABLE within_five') AS raised_cutoff;
SET LOCAL vexec.min_rows = 10000;
DELETE FROM sites WHERE id=0;
ANALYZE sites;
SELECT pg_temp.radius_tree('TABLE within_five') AS short_batch;
INSERT INTO sites VALUES (0,ST_Point(0,0,3857));
ANALYZE sites;
DELETE FROM anchors WHERE id<>0;
ANALYZE anchors;
CREATE INDEX ON sites USING gist(g);
SELECT pg_temp.radius_tree('TABLE within_five') AS single_lookup;
ROLLBACK;
