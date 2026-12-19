-- SPDX-License-Identifier: Apache-2.0
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb VERSION '1.0';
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
ALTER EXTENSION vexec_duckdb UPDATE;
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
\pset format unaligned
ALTER TABLE dst ADD COLUMN extra int DEFAULT 7;
SET enable_seqscan = off;
SELECT n, extra FROM dst WHERE n IN (0, 1, 2) ORDER BY n;
SET enable_seqscan = on;
SET vexec.mode = force;
SELECT count(*), sum(n), min(extra), max(extra) FROM dst;
SET vexec.mode = off;
VACUUM dst;
-- Transactional row versions, exact numeric/JSONB values, and schema evolution.
CREATE TABLE changes (id int PRIMARY KEY, amount numeric, payload jsonb) USING vexec_duckdb;
INSERT INTO changes VALUES (1, 12345678901234567890.0123456789, '{"x":1}'), (2, 'NaN', NULL);
ALTER TABLE changes ADD COLUMN note text DEFAULT 'old';
ALTER TABLE changes ADD COLUMN nullable int;
INSERT INTO changes (id, amount, payload, note) VALUES (3, 'Infinity', '[1,2]', 'new');
BEGIN;
UPDATE changes SET amount = -1 WHERE id = 1;
DELETE FROM changes WHERE id = 2;
ROLLBACK;
SET enable_seqscan = off;
SELECT id, amount, note FROM changes WHERE id IN (1,2,3) ORDER BY id;
BEGIN;
INSERT INTO changes VALUES (4, 4, '{}', 'abort', NULL);
ROLLBACK;
INSERT INTO changes VALUES (5, 5, '{}', 'commit', NULL);
SELECT id FROM changes WHERE id = 4;
SELECT id FROM changes WHERE id = 5;
INSERT INTO changes (id, amount) VALUES (5, 6) ON CONFLICT (id) DO UPDATE SET amount = excluded.amount;
INSERT INTO changes (id, amount) VALUES (5, 7) ON CONFLICT DO NOTHING;
DELETE FROM changes WHERE id = 2;
VACUUM changes;
SET enable_seqscan = on;
SET vexec.mode = force;
SELECT id, amount, payload, note, nullable FROM changes ORDER BY id;
SELECT count(*) FROM changes;
SET vexec.mode = off;
-- Existing files also supply a missing array value after a column addition.
ALTER TABLE changes ADD COLUMN extra_array int[] DEFAULT ARRAY[1, NULL, 3];
SELECT id, extra_array FROM changes ORDER BY id;
BEGIN;
CREATE TEMP TABLE temporary_changes (n numeric, j jsonb) USING vexec_duckdb ON COMMIT DROP;
INSERT INTO temporary_changes VALUES (1.25, '{"a":2}');
UPDATE temporary_changes SET n = n + 1;
TABLE temporary_changes;
COMMIT;
SELECT to_regclass('temporary_changes') IS NULL AS dropped;
-- ON COMMIT DELETE ROWS must discard both the current command's manifest
-- and earlier row versions, including those with indexes.
CREATE TEMP TABLE temporary_clear (id int, payload text) USING vexec_duckdb ON COMMIT DELETE ROWS;
INSERT INTO temporary_clear VALUES (1, 'one'), (2, 'two');
SELECT count(*) FROM temporary_clear;
CREATE UNIQUE INDEX CONCURRENTLY temporary_clear_idx ON temporary_clear (id);
BEGIN;
INSERT INTO temporary_clear VALUES (1, 'one'), (2, 'two');
UPDATE temporary_clear SET payload = 'ONE' WHERE id = 1;
DELETE FROM temporary_clear WHERE id = 2;
SELECT * FROM temporary_clear;
COMMIT;
SELECT count(*) FROM temporary_clear;
INSERT INTO temporary_clear VALUES (1, 'again');
SELECT count(*) FROM temporary_clear;
DROP TABLE temporary_clear;
SELECT count(*) AS temporary_files FROM vexec_duckdb.files WHERE backend <> -1;
DROP TABLE changes;
-- Preserve insertion command IDs after commit and distinguish a row
-- explicitly locked by this transaction from other rows in the relation.
CREATE TABLE tuple_metadata (id int PRIMARY KEY, v int) USING vexec_duckdb;
BEGIN;
INSERT INTO tuple_metadata VALUES (1, 1), (2, 2);
SELECT cmin::text AS insert_cid FROM tuple_metadata WHERE id = 1 \gset
COMMIT;
SELECT cmin = :'insert_cid'::cid AS preserved, cmin = cmax AS same_command FROM tuple_metadata WHERE id = 1;
BEGIN;
SELECT id FROM tuple_metadata WHERE id = 1 FOR UPDATE;
SAVEPOINT locking;
SELECT id FROM tuple_metadata WHERE id = 2 FOR SHARE;
SELECT id, xmax = pg_current_xact_id()::xid AS locked FROM tuple_metadata WHERE id = 1;
ROLLBACK TO locking;
SELECT id, xmax = 0 AS unlocked FROM tuple_metadata ORDER BY id;
ROLLBACK;
INSERT INTO tuple_metadata VALUES (1, 3) ON CONFLICT (id) DO UPDATE SET v = excluded.v
RETURNING xmin = pg_current_xact_id()::xid AS xmin_correct, xmax = pg_current_xact_id()::xid AS xmax_correct;
DROP TABLE tuple_metadata;
\pset format aligned
TRUNCATE dst;
SELECT count(*) FROM dst;
DROP TABLE dst, ref;
DROP EXTENSION vexec_duckdb CASCADE;
DROP EXTENSION vexec;
