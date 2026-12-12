-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
SET vexec.mode=off;
SET work_mem='256MB';
CREATE TEMP TABLE src(g geometry(LineString,4326),id bigint,tags jsonb);
CREATE TEMP TABLE refs(id bigint,points bigint[]);
CREATE TEMP VIEW raw AS
SELECT id,(tags ? 'highway') AS highway,
       (SELECT hstore(array_agg(k),array_agg(v)) FROM jsonb_each_text(tags) t(k,v)) AS tags,
       g AS linestring,points
FROM src JOIN refs USING(id);
COPY src FROM '/inputs/berlin.pg';
COPY refs FROM '/inputs/berlin.refs';
CREATE TABLE berlin AS TABLE raw;
TRUNCATE src,refs;
COPY src FROM '/inputs/moscow.pg';
COPY refs FROM '/inputs/moscow.refs';
CREATE TABLE moscow AS TABLE raw;
CREATE TABLE thailand AS SELECT id,highway,tags,linestring,points FROM preimport_ways_32767;
VACUUM ANALYZE berlin;
VACUUM ANALYZE moscow;
VACUUM ANALYZE thailand;
-- Same predicate as region_graph_indexes.sql.
CREATE INDEX berlin_route ON berlin USING gist(linestring)
 WHERE highway OR tags->'route' IS NOT NULL OR tags->'man_made'='pier' OR tags->'railway'='platform';
CREATE INDEX moscow_route ON moscow USING gist(linestring)
 WHERE highway OR tags->'route' IS NOT NULL OR tags->'man_made'='pier' OR tags->'railway'='platform';
CREATE INDEX thailand_route ON thailand USING gist(linestring)
 WHERE highway OR tags->'route' IS NOT NULL OR tags->'man_made'='pier' OR tags->'railway'='platform';
CREATE TABLE moscow_sample AS SELECT * FROM moscow WHERE id % 32=0;
VACUUM ANALYZE moscow_sample;
CREATE TABLE shapes AS
SELECT city,ST_Buffer(ST_SetSRID(ST_Point(x,y),4326),r,32) AS region,
       ST_MakeEnvelope(x-r,y-r,x+r,y+r,4326) AS rect
FROM (VALUES ('berlin',13.40,52.52,0.145),('moscow',37.62,55.75,0.16),
             ('thailand',100.50,13.75,4.5)) t(city,x,y,r);
