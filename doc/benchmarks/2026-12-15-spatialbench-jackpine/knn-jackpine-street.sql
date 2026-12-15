-- SPDX-License-Identifier: Apache-2.0
-- Jackpine street reverse geocoding on the NAD83 TIGER fixture.
-- Use the same search point and window for both filters and the distance order.
\set ON_ERROR_STOP on
\set longitude -97.74331964136722
\set latitude 30.41450086861228
\set srid 4269
\set window 'POLYGON((-97.72610571362193 30.426874127719113,-97.74610571362194 30.426874127719113,-97.74610571362194 30.40687412771911,-97.72610571362193 30.40687412771911,-97.72610571362193 30.426874127719113))'

-- Use a GiST index on edges_merge(geom).
SELECT e.fullname, e.lfromadd, e.ltoadd, e.rfromadd, e.rtoadd, e.zipl, e.zipr,
       ST_Distance(e.geom, ST_SetSRID(ST_MakePoint(:longitude, :latitude), :srid)) AS d
FROM edges_merge AS e
WHERE ST_Intersects(e.geom, ST_GeomFromText(:'window', :srid))
  AND ST_Distance(e.geom, ST_SetSRID(ST_MakePoint(:longitude, :latitude), :srid)) < 0.1
  AND e.roadflg = 'Y'
ORDER BY e.geom <-> ST_SetSRID(ST_MakePoint(:longitude, :latitude), :srid), e.gid
LIMIT 1;
