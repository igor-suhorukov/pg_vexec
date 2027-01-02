-- SPDX-License-Identifier: Apache-2.0
-- GeoParquet's files read as PostGIS's types (pg_vector_executor.md §3.39's
-- PQ15-PQ18): a binary column of a file from elsewhere through its declared
-- type's receive function, as COPY BINARY reads a value; a geometry's SRID
-- of the file's CRS, checked against the column's typmod; and && pruning
-- units by their bounds.  The files are pyarrow's (test/data/make_files.py,
-- written into VPQ_TEST_DATA/geo before the test); the test needs PostGIS.
CREATE EXTENSION IF NOT EXISTS postgis;
\getenv data VPQ_TEST_DATA
SELECT :'data' || '/geo' AS geo \gset
\set f_both :geo '/both.parquet'
\set f_cases :geo '/cases.parquet'
\set f_ewkb_3857 :geo '/ewkb_3857.parquet'
\set f_geography :geo '/geography.parquet'
\set f_none :geo '/none.parquet'
\set f_one_point :geo '/one_point.parquet'
\set f_recv :geo '/recv.parquet'
\set f_recv_long :geo '/recv_long.parquet'
\set f_truncated :geo '/truncated.parquet'
\set f_type_3857 :geo '/type_3857.parquet'
\set f_type_srid :geo '/type_srid.parquet'
\set f_v1 :geo '/v1.parquet'
\set f_v1_crs_null :geo '/v1_crs_null.parquet'
\set f_v1_projjson :geo '/v1_projjson.parquet'
\set f_v1_spherical :geo '/v1_spherical.parquet'
\set f_v2 :geo '/v2.parquet'
-- an error's message, detail and the context of where a value was read, the paths left out
CREATE FUNCTION geo_error(stmt text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
	detail text;
	context text;
BEGIN
	EXECUTE stmt;
	RETURN 'no error';
EXCEPTION WHEN OTHERS THEN
	GET STACKED DIAGNOSTICS detail = PG_EXCEPTION_DETAIL, context = PG_EXCEPTION_CONTEXT;
	RETURN regexp_replace(SQLERRM || CASE WHEN detail <> '' THEN ' / ' || detail ELSE '' END ||
		CASE WHEN context LIKE 'column %' THEN ' / ' || split_part(context, E'\n', 1) ELSE '' END,
		'"(/|s3://)[^"]*"', '"<path>"', 'g');
END $$;
-- the type a table declares each file's column of WKB as: geometry of
-- GeoParquet's geometry_types and the CRS's SRID where they are known --
-- GeoParquet's metadata alone (v1), Parquet's GEOMETRY with it (both,
-- v2) or without it (none) -- and bytea for spherical edges
SELECT f, c.type, c.arrow_type
FROM unnest(ARRAY['v1', 'both', 'v2', 'none', 'type_3857', 'type_srid', 'v1_projjson', 'v1_crs_null',
				  'v1_spherical', 'geography', 'cases']) f,
	LATERAL vexec_parquet.columns(:'geo' || '/' || f || '.parquet') c
WHERE c.name = 'g' ORDER BY f;
-- a geometry without a typmod: its values' SRID the file's CRS's -- none
-- named, OGC:CRS84's 4326; a PROJJSON's or Parquet's EPSG:3857 and srid:3857;
-- GeoParquet's null, unknown
CREATE TABLE g_v1 (id int8, g geometry) USING vexec_parquet WITH (location = :'f_v1');
CREATE TABLE g_both (id int8, g geometry) USING vexec_parquet WITH (location = :'f_both');
CREATE TABLE g_v2 (id int8, g geometry) USING vexec_parquet WITH (location = :'f_v2');
CREATE TABLE g_none (id int8, g geometry) USING vexec_parquet WITH (location = :'f_none');
CREATE TABLE g_3857 (id int8, g geometry) USING vexec_parquet WITH (location = :'f_type_3857');
CREATE TABLE g_srid (id int8, g geometry) USING vexec_parquet WITH (location = :'f_type_srid');
CREATE TABLE g_projjson (id int8, g geometry) USING vexec_parquet WITH (location = :'f_v1_projjson');
CREATE TABLE g_crs_null (id int8, g geometry) USING vexec_parquet WITH (location = :'f_v1_crs_null');
SELECT 'v1' AS f, count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_v1
UNION ALL SELECT 'both', count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_both
UNION ALL SELECT 'v2', count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_v2
UNION ALL SELECT 'none', count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_none
UNION ALL SELECT 'type_3857', count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_3857
UNION ALL SELECT 'type_srid', count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_srid
UNION ALL SELECT 'v1_projjson', count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_projjson
UNION ALL SELECT 'v1_crs_null', count(*), count(g), min(ST_SRID(g)), max(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_crs_null;
SELECT id, ST_AsEWKT(g) FROM g_v1 WHERE id IN (0, 7, 51) ORDER BY id;
-- the same values from every form of the file
SELECT count(*) AS differ FROM (
	(SELECT id, ST_AsEWKB(g) FROM g_v1 EXCEPT ALL SELECT id, ST_AsEWKB(g) FROM g_both)
	UNION ALL (SELECT id, ST_AsEWKB(g) FROM g_both EXCEPT ALL SELECT id, ST_AsEWKB(g) FROM g_v2)
	UNION ALL (SELECT id, ST_AsEWKB(g) FROM g_v2 EXCEPT ALL SELECT id, ST_AsEWKB(g) FROM g_none)) x;
-- a typmod's SRID: the file's known CRS must be of it; an unknown one takes it
CREATE TABLE t_v1 (id int8, g geometry(LineString, 4326)) USING vexec_parquet WITH (location = :'f_v1');
SELECT count(g), min(ST_SRID(g)), max(ST_SRID(g)) FROM t_v1;
CREATE TABLE t_crs_null (id int8, g geometry(LineString, 4326)) USING vexec_parquet
	WITH (location = :'f_v1_crs_null');
SELECT id, ST_AsEWKT(g) FROM t_crs_null ORDER BY id;
SELECT geo_error(format('CREATE TABLE t_bad (id int8, g geometry(LineString, 4326)) USING vexec_parquet
	WITH (location = %L)', :'f_type_3857'));
SELECT geo_error(format('CREATE TABLE t_bad (id int8, g geometry(LineString, 4326)) USING vexec_parquet
	WITH (location = %L)', :'f_v1_projjson'));
CREATE TABLE t_3857 (id int8, g geometry(LineString, 3857)) USING vexec_parquet
	WITH (location = :'f_type_3857');
SELECT count(g), min(ST_SRID(g)) FROM t_3857;
-- spherical edges are not geometry's; geography reads them
SELECT geo_error(format('CREATE TABLE s_bad (id int8, g geometry) USING vexec_parquet WITH (location = %L)',
	:'f_v1_spherical'));
SELECT geo_error(format('CREATE TABLE s_bad (id int8, g geometry) USING vexec_parquet WITH (location = %L)',
	:'f_geography'));
CREATE TABLE s_geog (id int8, g geography) USING vexec_parquet WITH (location = :'f_geography');
SELECT id, ST_AsText(g) FROM s_geog ORDER BY id;
-- WKB of every kind: NULL, an empty line, a point, big-endian WKB, and EWKB
-- whose own SRID stays
CREATE TABLE c_any (id int8, g geometry) USING vexec_parquet WITH (location = :'f_cases');
SELECT id, ST_AsEWKT(g) FROM c_any ORDER BY id;
CREATE TABLE c_bytes (id int8, g bytea) USING vexec_parquet WITH (location = :'f_cases');
SELECT id, length(g) FROM c_bytes ORDER BY id;
-- what PostGIS's receive function refuses is its error, as COPY's, with where it was read
CREATE TABLE c_line (id int8, g geometry(LineString, 4326)) USING vexec_parquet WITH (location = :'f_cases');
SELECT geo_error('SELECT id, ST_AsEWKT(g) FROM c_line ORDER BY id');
CREATE TABLE c_one (id int8, g geometry) USING vexec_parquet WITH (location = :'f_one_point');
SELECT geo_error('SELECT count(g) FROM c_one');
CREATE TABLE c_ewkb (id int8, g geometry(LineString, 4326)) USING vexec_parquet WITH (location = :'f_ewkb_3857');
SELECT geo_error('SELECT count(g) FROM c_ewkb');
CREATE TABLE c_short (id int8, g geometry) USING vexec_parquet WITH (location = :'f_truncated');
SELECT geo_error('SELECT count(g) FROM c_short');
-- other types' binary forms, as COPY BINARY reads them; a value its function leaves bytes of is refused
CREATE TABLE r_recv (id int8, p point, n int8) USING vexec_parquet WITH (location = :'f_recv');
SELECT * FROM r_recv ORDER BY id;
CREATE TABLE r_long (n int8) USING vexec_parquet WITH (location = :'f_recv_long');
SELECT geo_error('SELECT * FROM r_long');
-- through vexec's source, in both formats
SET vexec.mode = force;
SELECT id, ST_AsEWKT(g) FROM c_any ORDER BY id;
SELECT geo_error('SELECT id, ST_AsEWKT(g) FROM c_line ORDER BY id');
SELECT count(g), min(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_both;
SELECT * FROM r_recv ORDER BY id;
SET vexec.batch_format = arrow;
SELECT count(g), min(ST_SRID(g)), sum(ST_NPoints(g)) FROM g_v2;
RESET vexec.batch_format;
-- && prunes units: Parquet's GeospatialStatistics a row group's, GeoParquet's
-- bbox (v1) the file's whole; the answers are the same, fewer rows read
CREATE FUNCTION geo_scan(q text) RETURNS SETOF text LANGUAGE plpgsql AS $$
DECLARE
	l text;
BEGIN
	FOR l IN EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF) ' || q LOOP
		IF l ~ 'Seq Scan|Rows Removed' THEN
			RETURN NEXT regexp_replace(l, '^\s*(->\s*)?', '');
		END IF;
	END LOOP;
END
$$;
SET max_parallel_workers_per_gather = 0;
SELECT geo_scan('SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(20.2, 60.2, 20.4, 60.4, 4326)');
SELECT geo_scan('SELECT count(*) FROM g_v1 WHERE g && ST_MakeEnvelope(20.2, 60.2, 20.4, 60.4, 4326)');
SELECT geo_scan('SELECT count(*) FROM g_both WHERE ST_MakeEnvelope(0, 0, 1, 1, 4326) && g');
SELECT geo_scan('SELECT count(*) FROM g_v1 WHERE g && ST_MakeEnvelope(0, 0, 1, 1, 4326)');
SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(20.2, 60.2, 20.4, 60.4, 4326);
SELECT count(*) FROM g_v1 WHERE g && ST_MakeEnvelope(20.2, 60.2, 20.4, 60.4, 4326);
SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(10.49, 50.49, 20.0, 60.0, 4326);
SELECT count(*) FROM g_both WHERE g && NULL::geometry;
SET vexec_parquet.enable_pruning = off;
SELECT geo_scan('SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(20.2, 60.2, 20.4, 60.4, 4326)');
RESET vexec_parquet.enable_pruning;
RESET vexec.mode;
SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(20.2, 60.2, 20.4, 60.4, 4326);
SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(10.49, 50.49, 20.0, 60.0, 4326);
RESET max_parallel_workers_per_gather;
-- another process: the files' facts in shared memory, their geospatial facts
-- with them -- bounds, GeoParquet's key -- and no footer read for them
\c
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
SELECT count(*) >= 0 AS reset FROM vexec_parquet.read_stats(true);
SELECT geo_scan('SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(0, 0, 1, 1, 4326)');
SELECT geo_scan('SELECT count(*) FROM g_v1 WHERE g && ST_MakeEnvelope(0, 0, 1, 1, 4326)');
SELECT geo_scan('SELECT count(*) FROM g_both WHERE g && ST_MakeEnvelope(20.2, 60.2, 20.4, 60.4, 4326)');
SELECT footers_read, facts_opened > 0 AS of_facts FROM vexec_parquet.read_stats();
SELECT count(g), min(ST_SRID(g)), max(ST_SRID(g)) FROM g_projjson;
SELECT count(g), min(ST_SRID(g)), max(ST_SRID(g)) FROM g_v1;
RESET vexec.mode;
RESET max_parallel_workers_per_gather;
DROP FUNCTION geo_scan(text);
DROP FUNCTION geo_error(text);
DROP TABLE g_v1, g_both, g_v2, g_none, g_3857, g_srid, g_projjson, g_crs_null, t_v1, t_crs_null, t_3857, s_geog,
	c_any, c_bytes, c_line, c_one, c_ewkb, c_short, r_recv, r_long;
-- GeoParquet 1.1 covering boxes prune within a single row group.
SELECT :'data' || '/geo/cover.parquet' AS cover_file \gset
CREATE TABLE g_cover(id bigint,g geometry) USING vexec_parquet WITH (location=:'cover_file');
SET vexec.mode=force;
SET max_parallel_workers_per_gather=0;
SELECT * FROM vexec_parquet.scan_stats(true) \gset
DO $$
DECLARE ids bigint[];
BEGIN
  SELECT array_agg(id ORDER BY id) INTO ids FROM g_cover WHERE g && ST_MakeEnvelope(1024,-1,1026,1);
  IF ids IS DISTINCT FROM ARRAY[1024,1025,1026]::bigint[] OR
     (SELECT units_cut FROM vexec_parquet.scan_stats()) = 0 THEN
    RAISE EXCEPTION 'GeoParquet covering scan differs';
  END IF;
END $$;
DROP TABLE g_cover;
-- Check whole groups with row-range pruning disabled. Only group 0 has
-- complete footer evidence. The other disjoint valid group can be certified
-- by an ordinary full pass over its covering values.
\pset format unaligned
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_test;
RESET client_min_messages;
SELECT :'data' || '/geo/cover_groups.parquet' AS group_file \gset
CREATE TABLE g_groups(id bigint,g geometry) USING vexec_parquet WITH (location=:'group_file');
CREATE TEMP VIEW group_hits AS SELECT id FROM g_groups WHERE g && ST_MakeEnvelope(50,0,51,0.25,4326);
SET vexec_parquet.enable_row_ranges=off;
SELECT value AS cold_groups_pruned FROM vexec_test.otel_report('SELECT sum(id) FROM group_hits')
WHERE key = 'vexec_parquet.units_pruned';
SET vexec_parquet.enable_pruning=off;
CREATE TEMP TABLE reference_hits AS TABLE group_hits;
RESET vexec_parquet.enable_pruning;
RESET vexec_parquet.enable_row_ranges;
CREATE TEMP TABLE covered_hits AS TABLE group_hits;
SELECT count(*) AS hits, NOT EXISTS ((TABLE covered_hits EXCEPT ALL TABLE reference_hits)
  UNION ALL (TABLE reference_hits EXCEPT ALL TABLE covered_hits)) AS agrees FROM covered_hits;
SET vexec_parquet.enable_row_ranges=off;
SELECT value AS warm_groups_pruned FROM vexec_test.otel_report('SELECT sum(id) FROM group_hits')
WHERE key = 'vexec_parquet.units_pruned';
RESET vexec_parquet.enable_row_ranges;
SELECT :'data' || '/geo/cover_nostats.parquet' AS nostats_file \gset
CREATE TABLE g_nostats(id bigint,g geometry) USING vexec_parquet WITH (location=:'nostats_file');
SELECT value AS no_stats_groups_pruned FROM vexec_test.otel_report(
  'SELECT sum(id) FROM g_nostats WHERE g && ST_MakeEnvelope(50,0,51,0.25,4326)')
WHERE key = 'vexec_parquet.units_pruned';
DROP TABLE g_nostats;
DROP VIEW group_hits;
DROP TABLE g_groups;
RESET vexec.mode;
RESET max_parallel_workers_per_gather;
-- A direct intersection prunes certified groups and rechecks surviving rows,
-- including lines inside the polygon's hole. Exercise both argument orders.
SET vexec.mode=force;
SET max_parallel_workers_per_gather=0;
CREATE TABLE typed_lines(id bigint,g geometry(LineString,4326)) USING vexec_parquet WITH (location=:'f_both');
CREATE TEMP VIEW direct_hits AS SELECT id FROM typed_lines WHERE ST_Intersects(g,
  'SRID=4326;POLYGON((20 60,21 60,21 61,20 61,20 60),(20.1 60.1,20.1 60.4,20.4 60.4,20.4 60.1,20.1 60.1))'::geometry);
SELECT value AS cold_pruned FROM vexec_test.otel_report('SELECT sum(id) FROM direct_hits')
  WHERE key='vexec_parquet.units_pruned';
SELECT value AS verified_pruned FROM vexec_test.otel_report('SELECT sum(id) FROM direct_hits')
  WHERE key='vexec_parquet.units_pruned';
SELECT value AS reversed_pruned FROM vexec_test.otel_report(
  'SELECT sum(id) FROM typed_lines WHERE ST_Intersects(ST_MakeEnvelope(20,60,21,61,4326),g)')
  WHERE key='vexec_parquet.units_pruned';
SET vexec.mode=off;
CREATE TEMP TABLE native_direct AS TABLE direct_hits;
SET vexec.mode=force;
SELECT count(*) BETWEEN 1 AND 44 AS exact_recheck, NOT EXISTS
  ((TABLE direct_hits EXCEPT ALL TABLE native_direct) UNION ALL
   (TABLE native_direct EXCEPT ALL TABLE direct_hits)) AS agrees FROM direct_hits;
-- A different literal SRID, embedded EWKB SRID or malformed WKB must still raise.
CREATE TABLE wrong_wkb(g geometry(LineString,4326)) USING vexec_parquet WITH (location=:'f_ewkb_3857');
CREATE TABLE short_wkb(g geometry(LineString,4326)) USING vexec_parquet WITH (location=:'f_truncated');
CREATE FUNCTION pg_temp.direct_error(q text, mode text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN
  PERFORM set_config('vexec.mode',mode,true);
  EXECUTE q;
  RETURN NULL;
EXCEPTION WHEN OTHERS THEN RETURN SQLSTATE || ' ' || SQLERRM;
END $$;
SELECT tbl, pg_temp.direct_error(q,'off') = pg_temp.direct_error(q,'force') AS same_error
FROM (VALUES ('typed_lines',3857),('wrong_wkb',4326),('short_wkb',4326)) test(tbl,srid),
  LATERAL (SELECT format('SELECT sum(ST_NPoints(g)) FROM %I WHERE ST_Intersects(g,ST_MakeEnvelope(-2,-2,-1,-1,%s))',tbl,srid) AS q) s
ORDER BY tbl;
CREATE FUNCTION pg_temp.st_intersects(geometry,geometry) RETURNS boolean LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN RETURN true; END $$;
SELECT count(*) AS shadow_hits FROM typed_lines WHERE pg_temp.st_intersects(g,'SRID=4326;POINT(-1 -1)'::geometry);
DROP VIEW direct_hits;
DROP TABLE typed_lines,wrong_wkb,short_wkb;
RESET vexec.mode;
RESET max_parallel_workers_per_gather;
-- Direct intersections may cut a validated group's covering ranges. Row 1025
-- has a missing covering box. An OR arm can independently keep another row.
SET vexec.mode=force;
SET max_parallel_workers_per_gather=0;
CREATE TABLE typed_points(id bigint,g geometry(Point,4326)) USING vexec_parquet WITH (location=:'cover_file');
SELECT * FROM vexec_parquet.scan_stats(true) \gset
SELECT array_agg(id ORDER BY id) AS cold FROM typed_points
WHERE ST_Intersects(g,ST_MakeEnvelope(1024,-1,1026,1,4326));
SELECT units_cut AS cold_cuts FROM vexec_parquet.scan_stats(true);
SELECT array_agg(id ORDER BY id) AS warm FROM typed_points
WHERE ST_Intersects(ST_MakeEnvelope(1024,-1,1026,1,4326),g);
SELECT units_cut > 0 AS warm_cut FROM vexec_parquet.scan_stats();
SELECT array_agg(id ORDER BY id) AS disjunction FROM typed_points
WHERE id=0 OR ST_Intersects(g,ST_MakeEnvelope(1024,-1,1026,1,4326));
-- A correlated parameter is available even for the first group.
SELECT * FROM vexec_parquet.scan_stats(true) \gset
SELECT x, (SELECT array_agg(id ORDER BY id) FROM typed_points
           WHERE ST_Intersects(g,win)) AS range_hits
FROM (VALUES (1,ST_MakeEnvelope(1024,-1,1026,1,4326)),
             (2,ST_MakeEnvelope(2000,-1,2001,1,4326))) w(x,win) ORDER BY x;
SELECT units_cut > 0 AS runtime_cut FROM vexec_parquet.scan_stats();
DROP TABLE typed_points;
-- A native full scan validates the point column for later distance pruning.
SELECT :'data' || '/geo/distance.parquet' AS distance_file \gset
CREATE TABLE distance_points(id bigint,g geometry(Point,4326)) USING vexec_parquet WITH (location=:'distance_file');
SET vexec.mode=off;
SELECT count(g) AS native_points FROM distance_points;
SET vexec.mode=force;
SELECT value AS distance_groups_pruned FROM vexec_test.otel_report(
  'SELECT sum(id) FROM distance_points WHERE ST_DWithin(g,ST_SetSRID(ST_Point(0,0),4326),1)')
WHERE key = 'vexec_parquet.units_pruned';
-- An InitPlan supplies the window after the scan begins. Read its value
-- lazily, and forget the previous window on correlated rescans.
SELECT value AS runtime_groups_pruned FROM vexec_test.otel_report(
  'SELECT sum(id) FROM distance_points WHERE ST_Intersects(g,(SELECT ST_MakeEnvelope(-1,-1,1,1,4326)))')
WHERE key = 'vexec_parquet.units_pruned';
DO $$
DECLARE plan jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON)
           SELECT sum(id) FROM distance_points
           WHERE ST_Intersects(g,(SELECT ST_MakeEnvelope(-1,-1,1,1,4326)))' INTO plan;
  IF NOT jsonb_path_exists(plan, '$.** ? (@."Spatial Units Before Parameter" == 1 &&
                                         @."Spatial Units Skipped" == 1)') THEN
    RAISE EXCEPTION 'unexpected spatial counters %', plan;
  END IF;
END $$;
-- Static comparisons may narrow the scan. Alternatives must keep their rows.
SELECT value AS combined_groups_pruned FROM vexec_test.otel_report(
  'SELECT sum(id) FROM distance_points WHERE 0::bigint <= id AND id < 10::bigint
   AND ST_Intersects((SELECT ST_MakeEnvelope(-1,-1,1,1,4326)),g)')
WHERE key = 'vexec_parquet.units_pruned';
SELECT array_agg(id ORDER BY id) AS combined_hits FROM distance_points
WHERE (id > 0::bigint AND ST_Intersects(g,(SELECT ST_MakeEnvelope(-1,-1,1,1,4326)))) OR id = 5;
SELECT value AS radius_groups_pruned FROM vexec_test.otel_report(
  'SELECT sum(id) FROM distance_points WHERE ST_DWithin((SELECT ST_SetSRID(ST_Point(0,0),4326)),g,1)')
WHERE key = 'vexec_parquet.units_pruned';
SELECT x, (SELECT array_agg(id ORDER BY id) FROM distance_points
           WHERE ST_DWithin(g,win,1)) AS near_hits
FROM (VALUES (1,ST_SetSRID(ST_Point(0,0),4326)), (2,ST_MakeEnvelope(19,19,20,20,4326)),
             (3,NULL::geometry)) w(x,win) ORDER BY x;
SELECT x, (SELECT array_agg(id ORDER BY id) FROM distance_points
           WHERE ST_Intersects(win,g)) AS hits
FROM (VALUES (1,ST_MakeEnvelope(-1,-1,1,1,4326)), (2,ST_MakeEnvelope(19,19,22,22,4326)),
             (3,NULL::geometry), (4,'SRID=4326;POLYGON EMPTY'::geometry)) w(x,win) ORDER BY x;
SELECT count(*) AS shadow_param_hits FROM distance_points
WHERE pg_temp.st_intersects(g,(SELECT ST_MakeEnvelope(90,90,91,91,4326)));
SELECT array_agg(id ORDER BY id) AS point_hits FROM distance_points
WHERE ST_DWithin(g,ST_SetSRID(ST_Point(0,0),4326),1);
SELECT array_agg(id ORDER BY id) AS rectangle_hits FROM distance_points
WHERE ST_DWithin(ST_MakeEnvelope(-0.5,-0.5,0.5,0.5,4326),g,0.5);
SELECT array_agg(id ORDER BY id) AS union_hits FROM distance_points
WHERE ST_DWithin(g,ST_SetSRID(ST_Point(0,0),4326),1) OR id = 5;
ALTER TABLE distance_points ENABLE ROW LEVEL SECURITY;
SELECT value AS security_groups_pruned FROM vexec_test.otel_report(
  'SELECT sum(id) FROM distance_points WHERE ST_DWithin(g,ST_SetSRID(ST_Point(0,0),4326),1)')
WHERE key = 'vexec_parquet.units_pruned';
ALTER TABLE distance_points DISABLE ROW LEVEL SECURITY;
CREATE TABLE bad_distance(g geometry(Point,4326)) USING vexec_parquet WITH (location=:'f_truncated');
SELECT pg_temp.direct_error(q,'off') = pg_temp.direct_error(q,'force') AS same_error
FROM (VALUES
 ('SELECT sum(id) FROM distance_points WHERE ST_Intersects(g,(SELECT ST_MakeEnvelope(-10,-10,-5,-5,3857)))'),
 ('SELECT sum(ST_X(g)) FROM bad_distance WHERE ST_Intersects(g,(SELECT ST_MakeEnvelope(-10,-10,-5,-5,4326)))'),
 ('SELECT sum(id) FROM distance_points WHERE ST_DWithin(g,(SELECT ST_SetSRID(ST_Point(-10,-10),3857)),1)'),
 ('SELECT sum(id) FROM distance_points WHERE ST_DWithin(g,(SELECT ST_SetSRID(ST_Point(-10,-10),4326)),-1)'),
 ('SELECT sum(ST_X(g)) FROM bad_distance WHERE ST_DWithin(g,(SELECT ST_SetSRID(ST_Point(-10,-10),4326)),1)'),
 ('SELECT sum(id) FROM distance_points WHERE ST_DWithin(g,ST_SetSRID(ST_Point(-10,-10),3857),1)'),
 ('SELECT sum(id) FROM distance_points WHERE ST_DWithin(g,ST_SetSRID(ST_Point(-10,-10),4326),-1)'),
 ('SELECT sum(ST_X(g)) FROM bad_distance WHERE ST_DWithin(g,ST_SetSRID(ST_Point(-10,-10),4326),1)')) AS tests(q);
DROP TABLE distance_points,bad_distance;
RESET max_parallel_workers_per_gather;
RESET vexec.mode;
