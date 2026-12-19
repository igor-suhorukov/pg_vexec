-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
CREATE TABLE compact (id int PRIMARY KEY, payload text) USING vexec_duckdb;
INSERT INTO compact VALUES (3,'c'), (1,'a'), (5,'e');
INSERT INTO compact VALUES (4,'d'), (2,'b');
UPDATE compact SET payload = 'B' WHERE id = 2;
DELETE FROM compact WHERE id = 4;
ALTER TABLE compact ADD COLUMN fast int DEFAULT 42;
CREATE INDEX compact_order ON compact ((-id));
SELECT count(*) FROM vexec_duckdb.files;
SET enable_indexscan = off;
CLUSTER compact USING compact_order;
RESET enable_indexscan;
SELECT id,payload,fast FROM compact ORDER BY ctid;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) FROM vexec_duckdb.deleted;
SET enable_seqscan = off;
SELECT id,payload FROM compact WHERE id = 2;
RESET enable_seqscan;
INSERT INTO compact VALUES (6,'f',43);
BEGIN;
SET enable_sort = off;
CLUSTER compact USING compact_pkey;
SELECT id,payload,fast FROM compact ORDER BY ctid;
ROLLBACK;
SELECT id FROM compact ORDER BY ctid;
CLUSTER compact USING compact_pkey;
SELECT id FROM compact ORDER BY ctid;
DELETE FROM compact WHERE id = 1;
VACUUM FULL compact;
SELECT id,payload,fast FROM compact ORDER BY id;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) FROM vexec_duckdb.deleted;
SELECT count(*) AS obsolete_physical_files
FROM pg_ls_dir('base/' || (SELECT oid FROM pg_database WHERE datname = current_database())) f
WHERE left(f, 3) = 'vd_' AND split_part(f, '_', 2) <> pg_relation_filenode('compact')::text;
DROP TABLE compact;
CREATE TABLE compact_empty () USING vexec_duckdb;
VACUUM FULL compact_empty;
INSERT INTO compact_empty SELECT FROM generate_series(1,3);
VACUUM FULL compact_empty;
SELECT count(*) FROM compact_empty;
DROP TABLE compact_empty;
SELECT count(*) FROM vexec_duckdb.files;
-- A utility can commit between its tables. A session that previously
-- created a temporary table must keep observing the transient heap drops.
CREATE TEMP TABLE compact_temp (i int) USING vexec_duckdb;
CREATE TABLE compact_a (i int) USING vexec_duckdb;
CREATE TABLE compact_b (i int) USING vexec_duckdb;
INSERT INTO compact_a VALUES (1);
INSERT INTO compact_b VALUES (2);
VACUUM FULL compact_a, compact_b;
SELECT count(*) FROM vexec_duckdb.files;
DROP TABLE compact_temp, compact_a, compact_b;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) AS remaining_physical_files
FROM pg_ls_dir('base/' || (SELECT oid FROM pg_database WHERE datname = current_database())) f
WHERE left(f, 3) = 'vd_';
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
