-- SPDX-License-Identifier: Apache-2.0
-- Count potential decisions independently using PostGIS's own predicates.
\set ON_ERROR_STOP on
SET vexec.mode=off;
SET jit=off;
CREATE TEMP TABLE candidates AS
SELECT w.id way,h.id cell,w.linestring g,h.bounds p,ST_NPoints(w.linestring) n,
       ST_IsClosed(w.linestring) closed,ST_Intersects(w.linestring,h.bounds) hit,
       (ST_Contains(h.bounds,ST_StartPoint(w.linestring)) OR
        ST_Contains(h.bounds,ST_EndPoint(w.linestring))) endpoint
FROM preimport_ways_32767 w JOIN h3_3_bounds_complex h ON w.linestring && h.bounds;
SELECT hit,endpoint,closed,count(*),sum(n),
       count(*) FILTER (WHERE n>2 AND ST_Contains(p,ST_PointN(g,n/2+1))) middle
FROM candidates GROUP BY 1,2,3 ORDER BY 1,2,3;

SELECT count(*) AS interior_vertex FROM candidates
WHERE NOT endpoint AND hit AND EXISTS
  (SELECT FROM ST_DumpPoints(g) d WHERE ST_Contains(p,d.geom));

-- Count misses that consecutive segments can prove. This estimates the
-- upper bound before the executor decides whether to prepare a polygon.
WITH bounds AS MATERIALIZED (
  SELECT h.id cell,ST_XMin(h.bounds) xlo,ST_XMax(h.bounds) xhi,
         ST_YMin(h.bounds) ylo,ST_YMax(h.bounds) yhi,
         min(x+y) slo,max(x+y) shi,min(x-y) dlo,max(x-y) dhi
  FROM h3_3_bounds_complex h
  JOIN (SELECT DISTINCT cell FROM candidates WHERE NOT hit) c ON c.cell=h.id
  CROSS JOIN LATERAL ST_DumpPoints(h.bounds) d
  CROSS JOIN LATERAL (SELECT ST_X(d.geom) x,ST_Y(d.geom) y) pt
  GROUP BY h.id,h.bounds
), masks AS (
  SELECT way,cell,d.path[1] i,
    (x<xlo)::int + (x>xhi)::int*2 + (y<ylo)::int*4 + (y>yhi)::int*8
    + (x+y<slo)::int*16 + (x+y>shi)::int*32
    + (x-y<dlo)::int*64 + (x-y>dhi)::int*128 AS m
  FROM candidates JOIN bounds USING(cell)
  CROSS JOIN LATERAL ST_DumpPoints(g) d
  CROSS JOIN LATERAL (SELECT ST_X(d.geom) x,ST_Y(d.geom) y) pt
  WHERE NOT hit
), segments AS (
  SELECT way,cell,m & lag(m) OVER (PARTITION BY way,cell ORDER BY i) common FROM masks
), separated AS (
  SELECT way,cell,bool_and((common&15)<>0) axis,bool_and(common<>0) diagonal
  FROM segments GROUP BY way,cell
)
SELECT count(*) misses,count(*) FILTER (WHERE axis) xy,
       count(*) FILTER (WHERE diagonal) with_diagonals FROM separated;
