-- SPDX-License-Identifier: Apache-2.0
-- Jackpine ReadSpatialAreaDisjointArea for valid, same-SRID geometries.
-- If there is no GiST index on arealm_merge.geom, create one and ANALYZE.
-- CREATE INDEX arealm_geom_gist ON arealm_merge USING gist (geom);

SELECT (population.n::numeric * population.n - intersecting.n)::bigint AS count
FROM (SELECT count(geom) AS n FROM arealm_merge) AS population
CROSS JOIN (
    SELECT count(*) AS n
    FROM arealm_merge a1
    JOIN arealm_merge a2 ON ST_Intersects(a1.geom, a2.geom)
) AS intersecting;
