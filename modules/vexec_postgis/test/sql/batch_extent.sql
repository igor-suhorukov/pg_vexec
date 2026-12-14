-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
BEGIN;
SET LOCAL client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS postgis;
SET LOCAL vexec.mode = auto;
CREATE TEMP TABLE "Fresh Batch" (id int, "Path" geometry(LineString,3857));
CREATE TEMP TABLE areas (id int, shape geometry(Polygon,3857));
INSERT INTO areas VALUES
  (1, ST_MakeEnvelope(0,0,1,1,3857)),
  (2, ST_MakeEnvelope(0,1.5,0.5,2,3857)),
  (3, ST_MakeEnvelope(40,40,41,41,3857));
CREATE INDEX ON areas USING gist(shape);
\set extent_relation '"Fresh Batch"'
\set extent_column Path
\i batch_extent.sql
-- NULL and empty inputs produce no matches.
INSERT INTO "Fresh Batch" VALUES (1,NULL), (2,'SRID=3857;LINESTRING EMPTY');
SELECT :batch_extent IS NULL AS no_extent;
-- Keep the touching endpoint and reject a box-only overlap.
INSERT INTO "Fresh Batch" VALUES
  (3,'SRID=3857;LINESTRING(0 0,2 2)'),
  (4,'SRID=3857;LINESTRING(-1 -1,0 0)');
PREPARE pairs AS
SELECT f.id, a.id AS area FROM "Fresh Batch" f JOIN areas a
  ON a.shape && :batch_extent AND ST_Intersects(f."Path",a.shape)
ORDER BY 1,2;
SELECT ST_SRID(:batch_extent), count(*) FROM areas WHERE shape && :batch_extent;
EXECUTE pairs;
-- Recompute the extent on each execution, even with the same prepared plan.
INSERT INTO "Fresh Batch" VALUES (5,'SRID=3857;LINESTRING(39 39,41 41)');
EXECUTE pairs;
DEALLOCATE pairs;
ROLLBACK;

-- A single polygon can overlap multiple extents. Emit each real pair once.
BEGIN;
SET LOCAL client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS postgis;
SET LOCAL vexec.mode = auto;
CREATE TEMP TABLE "Geo Batch" (id int, "Way" geometry(LineString,4326));
CREATE TEMP TABLE regions (id int, bounds geometry(Polygon,4326));
INSERT INTO regions VALUES
  (1,ST_MakeEnvelope(-1,-1,1,1,4326)),
  (2,ST_MakeEnvelope(150,40,151,41,4326)),
  (3,ST_MakeEnvelope(70,17,80,27,4326));
CREATE INDEX ON regions USING gist(bounds);
\set extent_relation '"Geo Batch"'
\set extent_column Way
\i batch_extent.sql
SELECT cardinality(:batch_extents) AS empty_batch;
INSERT INTO "Geo Batch" VALUES (1,NULL),(2,'SRID=4326;LINESTRING EMPTY');
SELECT cardinality(:batch_extents) AS no_boxes;
INSERT INTO "Geo Batch" VALUES
  (3,'SRID=4326;LINESTRING(-2 -2,-1 -1)'),
  (4,'SRID=4326;LINESTRING(0 0,1 1)'),
  (5,'SRID=4326;LINESTRING(150 40,152 42)');
SELECT count(*) FROM regions WHERE bounds && ANY (:batch_extents);
PREPARE nearby AS
SELECT w.id, r.id AS region FROM "Geo Batch" w JOIN regions r
  ON r.bounds && ANY (:batch_extents) AND ST_Intersects(w."Way",r.bounds)
ORDER BY 1,2;
EXECUTE nearby;
-- A crossing way needs the extent of its full geometry.
INSERT INTO "Geo Batch" VALUES (6,'SRID=4326;LINESTRING(0 0,150 40)');
EXECUTE nearby;
DEALLOCATE nearby;
-- Resolving a projected column clears the optional WGS84 expression.
CREATE TEMP TABLE projected (p geometry(Point,3857));
\set extent_relation projected
\set extent_column p
\i batch_extent.sql
\echo :{?batch_extents}
ROLLBACK;
