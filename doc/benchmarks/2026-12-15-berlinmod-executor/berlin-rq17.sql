WITH hits AS MATERIALIZED (
    SELECT p.point_id, count(DISTINCT t.vehicle_id) AS visits
    FROM berlin_points p JOIN berlin_trips t
      ON ST_Intersects(trajectory(t.trip), p.geom)
    GROUP BY p.point_id
)
SELECT point_id, visits
FROM hits
WHERE visits = (SELECT max(visits) FROM hits)
ORDER BY point_id;
