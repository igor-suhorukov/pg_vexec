-- SPDX-License-Identifier: Apache-2.0
-- SpatialBench Q4 on trips and zones loaded as PostGIS geometry.
\set ON_ERROR_STOP on

CREATE INDEX trip_tip_top_idx ON trip (t_tip DESC, t_tripkey);
CREATE INDEX zone_boundary_gist ON zone USING gist (z_boundary);
ANALYZE trip;
ANALYZE zone;

SELECT z.z_zonekey, z.z_name, count(*) AS trip_count
FROM zone AS z
JOIN (
    SELECT t_pickuploc
    FROM trip
    ORDER BY t_tip DESC, t_tripkey
    LIMIT 1000
) AS top_trips ON ST_Within(top_trips.t_pickuploc, z.z_boundary)
GROUP BY z.z_zonekey, z.z_name
ORDER BY trip_count DESC, z.z_zonekey;
