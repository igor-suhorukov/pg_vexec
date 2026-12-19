-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
CREATE TABLE vacuum_files (id int PRIMARY KEY, payload text) USING vexec_duckdb;
INSERT INTO vacuum_files VALUES (1,'root');
INSERT INTO vacuum_files VALUES (2,'dead');
UPDATE vacuum_files SET payload='live' WHERE id=1;
DELETE FROM vacuum_files WHERE id=2;
VACUUM (TRUNCATE OFF) vacuum_files;
SELECT count(*) FROM vexec_duckdb.files;
VACUUM vacuum_files;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) FROM vexec_duckdb.deleted;
SELECT count(*) AS physical_files
FROM pg_ls_dir('base/' || (SELECT oid FROM pg_database WHERE datname=current_database())) f
WHERE left(f,3)='vd_';
SET enable_seqscan=off;
SELECT id,payload FROM vacuum_files WHERE id=1;
RESET enable_seqscan;
SELECT ctid AS old_tid FROM vacuum_files WHERE id=1 \gset
DELETE FROM vacuum_files WHERE id=1;
VACUUM (INDEX_CLEANUP OFF) vacuum_files;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) FROM vexec_duckdb.deleted;
SELECT count(*) AS physical_files
FROM pg_ls_dir('base/' || (SELECT oid FROM pg_database WHERE datname=current_database())) f
WHERE left(f,3)='vd_';
INSERT INTO vacuum_files VALUES (1,'new');
SELECT ctid > :'old_tid'::tid AS new_tid FROM vacuum_files;
SET enable_seqscan=off;
SELECT id,payload FROM vacuum_files WHERE id=1;
RESET enable_seqscan;
DROP TABLE vacuum_files;
-- Whole files can be reclaimed from unindexed tables as well. A partially
-- dead file must remain, and reclaiming the tail preserves the TID high-water mark.
CREATE TABLE vacuum_unindexed (id int) USING vexec_duckdb;
INSERT INTO vacuum_unindexed VALUES (1),(2);
INSERT INTO vacuum_unindexed VALUES (3);
SELECT ctid AS old_tid FROM vacuum_unindexed WHERE id=3 \gset
DELETE FROM vacuum_unindexed WHERE id<>1;
VACUUM vacuum_unindexed;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) FROM vexec_duckdb.deleted;
INSERT INTO vacuum_unindexed VALUES (4);
SELECT ctid > :'old_tid'::tid AS new_tid FROM vacuum_unindexed WHERE id=4;
SET vexec.mode=force;
SELECT sum(id) FROM vacuum_unindexed;
DROP TABLE vacuum_unindexed;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
