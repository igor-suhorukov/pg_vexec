-- SPDX-License-Identifier: Apache-2.0
-- An unindexed square tessellation enclosing the entire way input.
-- Power-of-two and decimal steps exercise exact and rounded box boundaries.
CREATE TEMP TABLE square_tiles(id int,g geometry(Polygon,4326));
CREATE TEMP TABLE decimal_tiles(LIKE square_tiles);
WITH bounds AS (SELECT ST_Extent(linestring) AS b FROM preimport_ways_32767),
     extent AS (SELECT floor(ST_XMin(b)) x0, floor(ST_YMin(b)) y0,
                greatest(ST_XMax(b)-floor(ST_XMin(b)), ST_YMax(b)-floor(ST_YMin(b))) / {side} AS step
                FROM bounds)
SELECT x0, y0, power(2.0, ceil(log(2.0,step::numeric))) exact_step,
       ceil(step*100.0)/100.0 decimal_step INTO TEMP TABLE tile_size FROM extent;
INSERT INTO square_tiles SELECT i,ST_MakeEnvelope(x0+(i%{side})*exact_step,y0+(i/{side})*exact_step,
   x0+(i%{side}+1)*exact_step,y0+(i/{side}+1)*exact_step,4326)
FROM generate_series(0,{side}*{side}-1) i CROSS JOIN tile_size;
INSERT INTO decimal_tiles SELECT i,ST_MakeEnvelope(x0+(i%{side})*decimal_step,y0+(i/{side})*decimal_step,
   x0+(i%{side}+1)*decimal_step,y0+(i/{side}+1)*decimal_step,4326)
FROM generate_series(0,{side}*{side}-1) i CROSS JOIN tile_size;
ANALYZE square_tiles;
ANALYZE decimal_tiles;
CREATE TEMP VIEW tree_square AS SELECT a.id cell,b.id way FROM square_tiles a JOIN preimport_ways_32767 b ON ST_Intersects(a.g,b.linestring);
CREATE TEMP VIEW tree_decimal AS SELECT a.id cell,b.id way FROM decimal_tiles a JOIN preimport_ways_32767 b ON ST_Intersects(a.g,b.linestring);
CREATE TEMP VIEW tree_square_centres AS SELECT a.id cell,b.id way FROM square_tiles a JOIN preimport_ways_32767 b ON ST_Intersects(a.g,b.centre);
CREATE TEMP VIEW tree_decimal_centres AS SELECT a.id cell,b.id way FROM decimal_tiles a JOIN preimport_ways_32767 b ON ST_Intersects(a.g,b.centre);
CREATE TEMP VIEW tree_square_radius AS SELECT a.id cell,b.id way FROM square_tiles a JOIN preimport_ways_32767 b ON ST_DWithin(a.g,b.linestring,0.01);
CREATE TEMP VIEW tree_decimal_radius AS SELECT a.id cell,b.id way FROM decimal_tiles a JOIN preimport_ways_32767 b ON ST_DWithin(a.g,b.linestring,0.01);
