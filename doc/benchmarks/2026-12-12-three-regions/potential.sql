-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
SET vexec.mode=off;
SET jit=off;
SET max_parallel_workers_per_gather=0;
WITH lines AS (
  SELECT 'berlin' AS city,linestring g FROM berlin
  UNION ALL SELECT 'moscow_sample',linestring FROM moscow_sample
  UNION ALL SELECT 'thailand',linestring FROM thailand
), candidates AS MATERIALIZED (
  SELECT city,g,bounds AS polygon,ST_Intersects(g,bounds) hit,ST_Envelope(g) rect
  FROM lines JOIN h3_3_bounds_complex ON g && bounds
)
SELECT city,count(*) AS candidates,count(*) FILTER (WHERE hit) AS hits,
       count(*) FILTER (WHERE NOT hit) AS misses,
       count(*) FILTER (WHERE NOT hit AND NOT ST_Intersects(rect,polygon)) AS outside_box,
       count(*) FILTER (WHERE hit AND ST_ContainsProperly(polygon,rect)) AS inside_box
FROM candidates GROUP BY city ORDER BY city;
