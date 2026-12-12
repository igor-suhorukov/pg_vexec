-- SPDX-License-Identifier: Apache-2.0
-- Long probes cross empty strips between shuffled mesh rows or columns.
CREATE TEMP TABLE gaps (id int, h geometry(LineString,4326), v geometry(LineString,4326));
INSERT INTO gaps
SELECT i, ST_SetSRID(ST_MakeLine(ST_Point(-1,p),ST_Point(129,p)),4326),
          ST_SetSRID(ST_MakeLine(ST_Point(p,-1),ST_Point(p,129)),4326)
FROM (SELECT i,(hashint4(i)&127)+0.875 p FROM generate_series(1,32768) i) q;
ANALYZE gaps;
CREATE TEMP VIEW tree_horizontal AS SELECT a.id cell,b.id sample FROM shuffled a JOIN gaps b ON ST_Intersects(a.g,b.h);
CREATE TEMP VIEW tree_vertical AS SELECT a.id cell,b.id sample FROM shuffled a JOIN gaps b ON ST_Intersects(a.g,b.v);

-- Zero width on the X axis, a distant outlier, and a single oversized key.
CREATE TEMP TABLE strip(id int,g geometry(Point,4326));
INSERT INTO strip SELECT i,ST_SetSRID(ST_Point(0,i-2048),4326) FROM generate_series(0,4095) i;
CREATE TEMP TABLE shifted(LIKE strip);
INSERT INTO shifted TABLE strip;
INSERT INTO shifted VALUES (-1,'SRID=4326;POINT(0 10000000)');
CREATE TEMP TABLE spans(id int,g geometry(LineString,4326));
INSERT INTO spans SELECT i,ST_SetSRID(ST_MakeLine(ST_Point(0,i),ST_Point(0,i+0.2)),4326)
  FROM generate_series(-2048,2047) i;
INSERT INTO spans VALUES (-1,'SRID=4326;LINESTRING(0 -2048,0 2048)');
CREATE TEMP TABLE near_strip(id int,g geometry(Point,4326));
INSERT INTO near_strip SELECT i,ST_SetSRID(ST_Point(i%3*0.125,(hashint4(i)&4095)-2048),4326)
  FROM generate_series(1,32768) i;
ANALYZE strip;
ANALYZE shifted;
ANALYZE spans;
ANALYZE near_strip;
CREATE TEMP VIEW tree_strip AS SELECT a.id cell,b.id sample FROM strip a JOIN near_strip b ON ST_DWithin(a.g,b.g,0.125);
CREATE TEMP VIEW tree_shifted AS SELECT a.id cell,b.id sample FROM shifted a JOIN near_strip b ON ST_DWithin(a.g,b.g,0.125);
CREATE TEMP VIEW tree_spans AS SELECT a.id cell,b.id sample FROM spans a JOIN near_strip b ON ST_DWithin(a.g,b.g,0.125);
-- Reverse the size ratio so the planner builds on the mesh.
CREATE TEMP TABLE short_gaps (LIKE gaps);
INSERT INTO short_gaps SELECT * FROM gaps WHERE id <= 4096;
ANALYZE short_gaps;
CREATE TEMP VIEW tree_hprobe AS SELECT a.id cell,b.id sample FROM shuffled a JOIN short_gaps b ON ST_Intersects(a.g,b.h);
CREATE TEMP VIEW tree_vprobe AS SELECT a.id cell,b.id sample FROM shuffled a JOIN short_gaps b ON ST_Intersects(a.g,b.v);
