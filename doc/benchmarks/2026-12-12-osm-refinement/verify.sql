-- SPDX-License-Identifier: Apache-2.0
-- Run on a disposable database with postgis, vexec and vexec_postgis.
\set ON_ERROR_STOP on
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
SET vexec.min_rows=1;
SET work_mem='64MB';
CREATE TEMP TABLE shells(id int,g geometry(Polygon,4326));
CREATE TEMP TABLE paths(id int,g geometry(LineString,4326));
CREATE TEMP VIEW offsets AS
SELECT i, (i%32)*20::float8 + CASE i/32 WHEN 1 THEN 1e9 WHEN 2 THEN -1e9 ELSE 0 END AS dx,
       ((i%5)-2)*100::float8 AS dy
FROM generate_series(0,95) i;
INSERT INTO shells
SELECT i,ST_Translate(ST_SetSRID(
  CASE i%4
    WHEN 0 THEN ST_Buffer(ST_Point(0,0),4,48)
    WHEN 1 THEN 'POLYGON((-4 0,0 4,4 0,0 -4,-4 0))'::geometry
    WHEN 2 THEN 'POLYGON((-4 -4,-4 4,4 4,1 0,4 -4,-4 -4))'::geometry
    ELSE ST_MakeEnvelope(-4,-4,4,4)
  END,4326),dx,dy) FROM offsets;
-- Repeat each line at all offsets, including mixed signs and large translations.
WITH points AS (
  SELECT j,k,ST_Point((hashint4(j*100+k)%6001)/1000.0,
                      (hashint4(-j*100-k)%6001)/1000.0) pt
  FROM generate_series(1,512) j, LATERAL generate_series(0,1+j%19) k
), lines AS (
  SELECT j, ST_MakeLine(pt ORDER BY k) g FROM points GROUP BY j
)
INSERT INTO paths
SELECT i*1000+j, ST_Translate(ST_SetSRID(
  CASE WHEN j%3=0 THEN ST_AddPoint(g,ST_StartPoint(g)) ELSE g END,4326),dx,dy)
FROM lines CROSS JOIN offsets;
ANALYZE shells;
ANALYZE paths;
CREATE TEMP VIEW hits AS SELECT l.id AS lid,p.id AS pid
  FROM paths l JOIN shells p ON ST_Intersects(l.g,p.g);
CREATE TEMP TABLE reference AS TABLE hits;
SET vexec.mode=auto;
DO $$
DECLARE
  layout text;
  plan jsonb;
  node jsonb;
BEGIN
  FOREACH layout IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',layout,true);
    EXECUTE 'EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) TABLE hits' INTO plan;
    node := jsonb_path_query_first(plan,'$.** ? (@."Custom Plan Provider" == "SpatialBoxJoin")');
    IF coalesce((node->>'Prepared Predicate Tests')::int,0) = 0 THEN
      RAISE EXCEPTION 'No prepared predicate in %',layout;
    END IF;
    EXECUTE 'CREATE TEMP TABLE actual AS TABLE hits';
    IF EXISTS ((TABLE reference EXCEPT ALL TABLE actual)
                UNION ALL (TABLE actual EXCEPT ALL TABLE reference)) THEN
      RAISE EXCEPTION 'Changed line intersections in %',layout;
    END IF;
    RAISE NOTICE '% matched native, % prepared tests, % exact checks',
      layout,node->>'Prepared Predicate Tests',node->>'Exact Predicate Tests';
    DROP TABLE actual;
  END LOOP;
END $$;
