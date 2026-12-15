SELECT p.point_id, nearby.id, nearby.vehicle_id, nearby.distance
FROM berlin_points p CROSS JOIN LATERAL (
    SELECT t.id, t.vehicle_id, ST_Distance(trajectory(t.trip), p.geom) AS distance
    FROM berlin_trips t
    ORDER BY distance, t.id
    LIMIT 3
) AS nearby
ORDER BY p.point_id, nearby.distance, nearby.id;
