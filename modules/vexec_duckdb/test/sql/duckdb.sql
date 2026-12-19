-- SPDX-License-Identifier: Apache-2.0
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET timezone = 'UTC';
SET datestyle = 'ISO, YMD';
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = off;
CREATE TABLE types (
    a smallint, b integer, c bigint, d real, e double precision, f boolean,
    g date, h timestamp, i timestamptz, j text, k varchar(5), l char(4), m bytea
) USING vexec_duckdb;
INSERT INTO types VALUES
    (-32000, 10, 4294967296, 1.5, -2.25, true, '1960-01-01', '1970-01-01 00:00:00.000001',
     '2000-01-01 02:00+02', 'hello', 'abc', 'ok', decode('00ff', 'hex')),
    (NULL, 20, NULL, NULL, NULL, false, 'infinity', '-infinity', 'infinity', '', NULL, '', NULL),
    (NULL, 30, NULL, NULL, NULL, NULL, '-infinity', 'infinity', NULL, NULL, '', NULL, ''::bytea);
SELECT ctid, * FROM types ORDER BY b;
SELECT b, g, h, m FROM types WHERE ctid = '(0,1)';
COPY types (b, j) FROM STDIN;
40	second file
50	\N
\.
SELECT ctid, b, length(j) FROM types ORDER BY b;
BEGIN;
INSERT INTO types (b) VALUES (60);
SAVEPOINT later;
INSERT INTO types (b) VALUES (70);
SELECT count(*) FROM types;
ROLLBACK TO later;
SELECT count(*) FROM types;
COMMIT;
BEGIN;
TRUNCATE types;
SELECT count(*) FROM types;
ROLLBACK;
SELECT count(*) FROM types;
BEGIN;
DECLARE cur SCROLL CURSOR FOR SELECT b FROM types;
FETCH FORWARD 2 FROM cur;
FETCH BACKWARD 1 FROM cur;
ROLLBACK;
-- Abort with one full DuckDB vector already appended.
CREATE TABLE guarded (k int CHECK (k < 3000)) USING vexec_duckdb;
BEGIN;
SAVEPOINT partial;
INSERT INTO guarded SELECT i FROM generate_series(1,4000) i;
ROLLBACK TO partial;
INSERT INTO guarded VALUES (7);
COMMIT;
TABLE guarded;
DROP TABLE guarded;
CREATE TABLE ref USING heap AS
SELECT n, CASE WHEN n % 5 <> 0 THEN repeat('xyz', n%15) END AS s,
       DATE '1990-01-01' + (n%30000) AS d, n%7=0 AS flag
FROM generate_series(1, 260013) n;
CREATE TABLE dst (LIKE ref) USING vexec_duckdb;
SET vexec.mode = force;
SET vexec.batch_format = arrow;
EXPLAIN (COSTS OFF) INSERT INTO dst SELECT * FROM ref;
INSERT INTO dst SELECT * FROM ref;
EXPLAIN (COSTS OFF) SELECT sum(n) FROM dst;
SELECT count(*), sum(n), count(s), sum(length(s)), min(d), max(d) FROM dst;
SET vexec.batch_rows = 1024;
SELECT n, d, s FROM dst WHERE flag AND n > 200000 ORDER BY n LIMIT 3;
SELECT b, g, h, i, length(j), k, l, m FROM types ORDER BY b;
SET vexec.mode = off;
SELECT count(*) FROM ((TABLE ref EXCEPT ALL TABLE dst) UNION ALL
                      (TABLE dst EXCEPT ALL TABLE ref)) AS diff;
ANALYZE dst;
-- The sample must retain the insertion order of the increasing column.
COPY (SELECT correlation FROM pg_stats
      WHERE schemaname = current_schema AND tablename = 'dst' AND attname = 'n') TO STDOUT;
VACUUM dst;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
ALTER TABLE dst SET (parallel_workers = 2);
SELECT count(*), sum(n) FROM dst;
SET vexec.mode = force;
SELECT count(*), sum(n) FROM dst;
-- A second file starts in the middle of a logical vector. Neither a worker
-- nor a short batch may consume rows from another participant's range.
INSERT INTO dst(n) SELECT -i FROM generate_series(1,4099) i;
COPY (SELECT count(*), sum(n) FROM dst) TO STDOUT;
SET vexec.mode = off;
COPY (SELECT count(*), sum(n) FROM dst) TO STDOUT;
SET max_parallel_maintenance_workers = 0;
CREATE INDEX ON dst(n);
UPDATE dst SET n = 0 WHERE n = 1;
DELETE FROM dst WHERE n = 1;
CREATE TABLE bad (a numeric) USING vexec_duckdb;
ALTER TABLE dst ADD COLUMN extra int;
TRUNCATE dst;
SELECT count(*) FROM dst;
DROP TABLE dst, ref;
DROP EXTENSION vexec_duckdb CASCADE;
DROP EXTENSION vexec;
