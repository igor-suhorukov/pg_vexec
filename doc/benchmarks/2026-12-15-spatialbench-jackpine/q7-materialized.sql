-- SPDX-License-Identifier: Apache-2.0
-- SpatialBench Q7 on a batch-loaded trip table. Refresh after changes to trip
-- before publishing a new snapshot of the benchmark results.
\set ON_ERROR_STOP on

CREATE MATERIALIZED VIEW spatialbench_trip_route AS
SELECT t_tripkey, t_distance AS reported_distance_m,
       ST_Length(ST_MakeLine(t_pickuploc, t_dropoffloc)) / 0.000009 AS line_distance_m
FROM trip;
ANALYZE spatialbench_trip_route;

SELECT t_tripkey, reported_distance_m, line_distance_m,
       reported_distance_m / NULLIF(line_distance_m, 0) AS detour_ratio
FROM spatialbench_trip_route
ORDER BY detour_ratio DESC NULLS LAST, reported_distance_m DESC, t_tripkey
LIMIT 100;
