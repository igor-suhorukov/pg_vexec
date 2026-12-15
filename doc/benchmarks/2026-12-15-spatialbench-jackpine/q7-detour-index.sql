-- SPDX-License-Identifier: Apache-2.0
-- Optional ranking index for the route snapshot from q7-materialized.sql.
\set ON_ERROR_STOP on

CREATE INDEX spatialbench_trip_route_detour_idx ON spatialbench_trip_route
    ((reported_distance_m / NULLIF(line_distance_m, 0)) DESC NULLS LAST,
     reported_distance_m DESC, t_tripkey);

SELECT t_tripkey, reported_distance_m, line_distance_m,
       reported_distance_m / NULLIF(line_distance_m, 0) AS detour_ratio
FROM spatialbench_trip_route
ORDER BY detour_ratio DESC NULLS LAST, reported_distance_m DESC, t_tripkey
LIMIT 100;
