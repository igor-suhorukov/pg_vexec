-- Run in a fresh database with MobilityDB and pg_vexec installed.
-- Pass -v berlin_csv=/absolute/server/path/berlinmod_trips.csv to psql.
SET TIME ZONE 'UTC';
SET vexec.mode = off;

CREATE SCHEMA mobility_bench;
SET search_path = mobility_bench, public;

CREATE TEMP TABLE berlin_input (
    trip_id integer,
    vehicle_id integer,
    start_date date,
    sequence_no integer,
    trip text NOT NULL
);
COPY berlin_input FROM :'berlin_csv' (FORMAT csv, HEADER);

CREATE TABLE berlin_trips AS
SELECT row_number() OVER (ORDER BY trip_id, vehicle_id, start_date, sequence_no) AS id,
       vehicle_id, tgeompointFromHexEWKB(trip) AS trip
FROM berlin_input;
ALTER TABLE berlin_trips ADD PRIMARY KEY (id);
ALTER TABLE berlin_trips ALTER COLUMN trip SET NOT NULL;

CREATE TABLE berlin_vehicles AS SELECT DISTINCT vehicle_id FROM berlin_trips;
ALTER TABLE berlin_vehicles ADD PRIMARY KEY (vehicle_id);

CREATE TABLE berlin_instants AS
SELECT id AS instant_id,
       startTimestamp(trip) + (endTimestamp(trip) - startTimestamp(trip)) / 2 AS instant
FROM berlin_trips
WHERE id % 2 = 0;

ANALYZE berlin_trips;
ANALYZE berlin_vehicles;
ANALYZE berlin_instants;

-- The unindexed Q17 arm uses the same trips and freshly analyzed statistics.
CREATE TABLE berlin_unindexed AS TABLE berlin_trips;
ANALYZE berlin_unindexed;

CREATE TABLE berlin_points AS
SELECT id AS point_id,
       valueAtTimestamp(
           trip, startTimestamp(trip) + (endTimestamp(trip) - startTimestamp(trip)) / 2
       )::geometry(Point,3857) AS geom
FROM berlin_trips;
ALTER TABLE berlin_points ADD PRIMARY KEY (point_id);
ANALYZE berlin_points;

CREATE INDEX berlin_trip_gist ON berlin_trips USING gist (trip);

CREATE INDEX berlin_trajectory_gist ON berlin_trips USING gist (trajectory(trip));
