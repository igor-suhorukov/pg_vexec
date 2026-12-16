-- SPDX-License-Identifier: Apache-2.0

-- Use the SF1 fixture with rowstore or lake on search_path and the indexed
-- trip table in idx. Each membership is referenced once and can be inlined.
WITH pickups AS NOT MATERIALIZED (
    SELECT t.t_tripkey, z.z_zonekey
    FROM zone z
    JOIN idx.trip t ON ST_Within(t.t_pickuploc, z.z_boundary)
), dropoffs AS NOT MATERIALIZED (
    SELECT t.t_tripkey, z.z_zonekey
    FROM zone z
    JOIN idx.trip t ON ST_Within(t.t_dropoffloc, z.z_boundary)
)
SELECT count(*) AS cross_zone_trip_count
FROM pickups p JOIN dropoffs d USING (t_tripkey)
WHERE p.z_zonekey <> d.z_zonekey;
