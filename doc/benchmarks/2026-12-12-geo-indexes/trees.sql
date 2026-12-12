-- SPDX-License-Identifier: Apache-2.0
-- Deterministic 128 by 128 mesh. All cases include build, probe and refinement.
CREATE TEMP TABLE mesh(id int, g geometry(Polygon,4326));
INSERT INTO mesh
SELECT i, ST_MakeEnvelope(x,y,x+0.75,y+0.75,4326)
FROM (SELECT i,i%128 x,i/128 y FROM generate_series(0,16383) i) t;
CREATE TEMP TABLE shuffled(LIKE mesh);
INSERT INTO shuffled SELECT * FROM mesh ORDER BY hashint4(id);
CREATE TEMP TABLE clustered(LIKE mesh);
INSERT INTO clustered SELECT * FROM shuffled;
INSERT INTO clustered VALUES (-1, ST_MakeEnvelope(9999,9999,10000,10000,4326));
CREATE TEMP TABLE wide(LIKE mesh);
INSERT INTO wide SELECT * FROM shuffled;
INSERT INTO wide VALUES (-1, ST_MakeEnvelope(0,0,128,128,4326));
CREATE TEMP TABLE sites(id int, g geometry(Point,4326));
INSERT INTO sites
SELECT i, ST_SetSRID(ST_Point(x%128+(i%8)/8.0,x/128+0.25),4326)
FROM (SELECT i,hashint4(i)&16383 x FROM generate_series(1,65536) i) q;
CREATE TEMP TABLE trace(id int, g geometry(LineString,4326));
INSERT INTO trace
SELECT i, ST_SetSRID(ST_MakeLine(ST_Point(x%128-0.2,x/128-0.2),
                                  ST_Point(x%128+0.2,x/128+0.2)),4326)
FROM (SELECT i,hashint4(i)&16383 x FROM generate_series(1,65536) i) q;
CREATE TEMP TABLE crowd(id int, g geometry(Point,4326));
INSERT INTO crowd
SELECT i, ST_SetSRID(ST_Point(i%80/100.0,i%70/100.0),4326)
FROM generate_series(1,65536) i;
-- Keep a native reference cheap. Roll these indexes back before timed joins.
CREATE TEMP VIEW tree_uniform AS SELECT a.id cell,b.id sample FROM mesh a JOIN sites b ON ST_Intersects(a.g,b.g);
CREATE TEMP VIEW tree_scattered AS SELECT a.id cell,b.id sample FROM shuffled a JOIN sites b ON ST_Intersects(a.g,b.g);
CREATE TEMP VIEW tree_skew AS SELECT a.id cell,b.id sample FROM clustered a JOIN sites b ON ST_Intersects(a.g,b.g);
CREATE TEMP VIEW tree_wide AS SELECT a.id cell,b.id sample FROM wide a JOIN sites b ON ST_Intersects(a.g,b.g);
CREATE TEMP VIEW tree_radius AS SELECT a.id cell,b.id sample FROM shuffled a JOIN sites b ON ST_DWithin(a.g,b.g,0.20);
CREATE TEMP VIEW tree_diagonal AS SELECT a.id cell,b.id sample FROM shuffled a JOIN trace b ON ST_Intersects(a.g,b.g);
CREATE TEMP VIEW tree_dense AS SELECT a.id cell,b.id sample FROM shuffled a JOIN crowd b ON ST_Intersects(a.g,b.g);
ANALYZE mesh;
ANALYZE shuffled;
ANALYZE clustered;
ANALYZE wide;
ANALYZE sites;
ANALYZE trace;
ANALYZE crowd;
