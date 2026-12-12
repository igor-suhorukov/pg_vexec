-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS postgis;
SET jit = off;
SET vexec.min_rows = 1;
SET max_parallel_workers_per_gather = 0;
SET work_mem='16MB';
-- A uniform build, duplicate corner, empty keys and a probe covering every
-- cell. Compare all pairs across multiple batches with a native GiST join.
CREATE TEMP TABLE grid_keys(id int,g geometry(Point,4326));
INSERT INTO grid_keys SELECT i,ST_SetSRID(ST_Point(i%64-32,i/64-32),4326)
  FROM generate_series(0,4095) i;
INSERT INTO grid_keys VALUES (0,'SRID=4326;POINT(-32 -32)'),(-1,NULL),(-2,'SRID=4326;POINT EMPTY');
CREATE TEMP TABLE grid_probes(id int,g geometry(Polygon,4326));
INSERT INTO grid_probes SELECT i,ST_MakeEnvelope(-32,-32,31,31,4326) FROM generate_series(1,2) i;
INSERT INTO grid_probes SELECT i,ST_MakeEnvelope(i%64-32,i/64-32,i%64-31.5,i/64-31.5,4326)
  FROM generate_series(0,8191) i;
ANALYZE grid_keys;
ANALYZE grid_probes;
CREATE TEMP VIEW grid_hits AS SELECT a.id AS aid,b.id AS bid
  FROM grid_keys a JOIN grid_probes b ON ST_DWithin(a.g,b.g,0.5);
SET vexec.mode=off;
CREATE INDEX native_grid ON grid_keys USING gist(g);
CREATE TEMP TABLE grid_reference AS TABLE grid_hits;
DROP INDEX native_grid;
SET vexec.mode=auto;
CREATE FUNCTION pg_temp.used_grid(blocks int) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE grid_hits LIMIT 100000' INTO p;
  p := jsonb_path_query_first(p,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
  RETURN (p->>'Build Blocks')::int=blocks AND coalesce((p->>'Grid Blocks')::int,0)=1
    AND (p->>'Candidate Batches')::int>128;
END $$;
SELECT pg_temp.used_grid(1) AS grid_used;
SELECT NOT EXISTS ((TABLE grid_hits EXCEPT ALL TABLE grid_reference)
  UNION ALL (TABLE grid_reference EXCEPT ALL TABLE grid_hits)) AS grid_agrees;
-- LIMIT keeps rescans eligible. The final short block switches back to a tree.
SET work_mem='768kB';
SELECT pg_temp.used_grid(2) AS grid_then_tree;
SELECT NOT EXISTS (((TABLE grid_hits LIMIT 100000) EXCEPT ALL TABLE grid_reference)
  UNION ALL (TABLE grid_reference EXCEPT ALL (TABLE grid_hits LIMIT 100000))) AS two_blocks_agree;
SET work_mem='16MB';
-- One distant key places the others in a single bucket.
INSERT INTO grid_keys VALUES (-3,'SRID=4326;POINT(100000 100000)');
SELECT pg_temp.used_grid(1) AS skew_uses_grid;
SELECT NOT EXISTS ((TABLE grid_hits EXCEPT ALL TABLE grid_reference)
  UNION ALL (TABLE grid_reference EXCEPT ALL TABLE grid_hits)) AS skew_agrees;
-- A zero-width extent at the grid threshold exercises a single column.
TRUNCATE grid_keys;
INSERT INTO grid_keys SELECT i,ST_SetSRID(ST_Point(0,(i-1024)/32.0),4326)
  FROM generate_series(0,2047) i;
ANALYZE grid_keys;
SET vexec.mode=off;
CREATE INDEX native_grid ON grid_keys USING gist(g);
TRUNCATE grid_reference;
INSERT INTO grid_reference TABLE grid_hits;
DROP INDEX native_grid;
SET vexec.mode=auto;
SELECT pg_temp.used_grid(1) AS column_grid;
SELECT NOT EXISTS ((TABLE grid_hits EXCEPT ALL TABLE grid_reference)
  UNION ALL (TABLE grid_reference EXCEPT ALL TABLE grid_hits)) AS column_agrees;
