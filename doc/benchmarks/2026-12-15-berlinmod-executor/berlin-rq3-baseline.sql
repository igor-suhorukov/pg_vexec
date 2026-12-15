SELECT DISTINCT t.vehicle_id, i.instant_id, i.instant,
       valueAtTimestamp(t.trip, i.instant) AS position
FROM berlin_vehicles v JOIN berlin_trips t USING (vehicle_id)
CROSS JOIN berlin_instants i
WHERE valueAtTimestamp(t.trip, i.instant) IS NOT NULL
ORDER BY t.vehicle_id, i.instant_id, i.instant, position;
