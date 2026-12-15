-- SPDX-License-Identifier: Apache-2.0
-- SpatialBench Q12 with 4-degree cells on planar EPSG:4326 geometry.
-- Use one finite XY pickup per trip key and valid nonempty building footprints.
-- Requires GiST indexes on trip(t_pickuploc) and building(b_boundary).
\set ON_ERROR_STOP on

WITH cell_counts AS MATERIALIZED (
    -- Shift the floored integer coordinate to divide by four, including negatives.
    SELECT floor(ST_X(t_pickuploc))::int >> 2 AS cell_x,
           floor(ST_Y(t_pickuploc))::int >> 2 AS cell_y,
           count(*) AS pickups
    FROM trip
    WHERE t_pickuploc IS NOT NULL AND NOT ST_IsEmpty(t_pickuploc)
    GROUP BY 1, 2
), cell_scores AS MATERIALIZED (
    SELECT c.*, nearest.score, 4.0::double precision AS radius
    FROM cell_counts AS c
    CROSS JOIN LATERAL (
        SELECT ST_SetSRID(ST_MakePoint(
                   (c.cell_x + 0.5)::double precision * 4,
                   (c.cell_y + 0.5)::double precision * 4), 4326) AS geom
    ) AS center
    CROSS JOIN LATERAL (
        SELECT avg(distance) AS score
        FROM (
            SELECT ST_Distance(center.geom, b.b_boundary) AS distance
            FROM building AS b
            ORDER BY b.b_boundary <-> center.geom
            LIMIT 5
        ) AS five
    ) AS nearest
    WHERE nearest.score IS NOT NULL
), cutoff AS (
    -- Each pickup in a cell scores at least its center score minus the radius.
    SELECT min(lower_bound) AS score
    FROM (
        SELECT score - radius AS lower_bound,
               sum(pickups) OVER (
                   ORDER BY score - radius DESC, cell_x, cell_y
                   ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) - pickups AS preceding_pickups
        FROM cell_scores
    ) AS ranked
    WHERE preceding_pickups < 100
), possible_cells AS MATERIALIZED (
    -- Keep ties with the lower bound for the 100th pickup.
    SELECT c.cell_x, c.cell_y
    FROM cell_scores AS c CROSS JOIN cutoff
    WHERE c.score + c.radius >= cutoff.score
), candidate_trips AS MATERIALIZED (
    SELECT t.t_tripkey, t.t_pickuploc
    FROM possible_cells AS c
    CROSS JOIN LATERAL (
        SELECT t.t_tripkey, t.t_pickuploc
        FROM trip AS t
        WHERE t.t_pickuploc && ST_MakeEnvelope(
            c.cell_x * 4, c.cell_y * 4,
            (c.cell_x + 1) * 4, (c.cell_y + 1) * 4, 4326)
          -- The GiST envelope is closed. Assign boundary points to one cell.
          AND (floor(ST_X(t.t_pickuploc))::int >> 2) = c.cell_x
          AND (floor(ST_Y(t.t_pickuploc))::int >> 2) = c.cell_y
        OFFSET 0
    ) AS t
)
SELECT t.t_tripkey, nearest.avg_distance_to_5_nearest
FROM candidate_trips AS t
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
