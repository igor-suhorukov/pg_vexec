-- SPDX-License-Identifier: Apache-2.0

WITH pickups AS MATERIALIZED (
    SELECT pickup.t_tripkey, z.z_zonekey
    FROM zone AS z
    CROSS JOIN LATERAL (
        SELECT t.t_tripkey
        FROM trip AS t
        WHERE ST_Within(t.t_pickuploc, z.z_boundary)
        OFFSET 0
    ) AS pickup
), dropoffs AS MATERIALIZED (
    SELECT dropoff.t_tripkey, z.z_zonekey
    FROM zone AS z
    CROSS JOIN LATERAL (
        SELECT t.t_tripkey
        FROM trip AS t
        WHERE ST_Within(t.t_dropoffloc, z.z_boundary)
        OFFSET 0
    ) AS dropoff
)
SELECT count(*) AS cross_zone_trip_count
FROM pickups AS p
JOIN dropoffs AS d USING (t_tripkey)
WHERE p.z_zonekey <> d.z_zonekey;
