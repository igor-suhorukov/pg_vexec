-- SPDX-License-Identifier: Apache-2.0
-- SpatialBench Q12 on loaded planar PostGIS geometry columns.
-- trip has one nonempty Point per t_tripkey and building has nonempty boundaries.
\set ON_ERROR_STOP on

CREATE INDEX building_boundary_gist ON building USING gist (b_boundary);
ANALYZE building;

SELECT t.t_tripkey, nearest.avg_distance_to_5_nearest
FROM trip AS t
CROSS JOIN LATERAL (
    SELECT avg(distance) AS avg_distance_to_5_nearest
    FROM (
        SELECT ST_Distance(t.t_pickuploc, b.b_boundary) AS distance
        FROM building AS b
        ORDER BY b.b_boundary <-> t.t_pickuploc
        LIMIT 5
    ) AS five
) AS nearest
WHERE nearest.avg_distance_to_5_nearest IS NOT NULL
ORDER BY nearest.avg_distance_to_5_nearest DESC, t.t_tripkey
LIMIT 100;
