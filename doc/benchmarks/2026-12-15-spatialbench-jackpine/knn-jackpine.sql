-- SPDX-License-Identifier: Apache-2.0
-- Jackpine reverse geocoding with a Point city layer in the query's SRID.
\set ON_ERROR_STOP on
\set longitude -97.7433
\set latitude 30.2672
\set srid 4269

CREATE INDEX cityinfo_knn ON cityinfo USING gist (geom);
ANALYZE cityinfo;

SELECT name, st, ST_Distance(geom, ST_SetSRID(ST_MakePoint(:longitude, :latitude), :srid)) AS dist
FROM cityinfo
ORDER BY geom <-> ST_SetSRID(ST_MakePoint(:longitude, :latitude), :srid), gid
LIMIT 1;
