-- SPDX-License-Identifier: Apache-2.0

-- Run as a standalone script on the SF1 fixture with rowstore or lake
-- on search_path and the fixture’s indexed trip table in idx.
WITH pickups AS MATERIALIZED (
    SELECT t.t_tripkey, z.z_zonekey
    FROM zone z
    JOIN idx.trip t ON ST_Within(t.t_pickuploc, z.z_boundary)
), dropoffs AS MATERIALIZED (
    SELECT t.t_tripkey, z.z_zonekey
    FROM zone z
    JOIN idx.trip t ON ST_Within(t.t_dropoffloc, z.z_boundary)
)
SELECT count(*) AS cross_zone_trip_count
FROM pickups p JOIN dropoffs d USING (t_tripkey)
WHERE p.z_zonekey <> d.z_zonekey;
