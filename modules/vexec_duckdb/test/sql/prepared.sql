-- SPDX-License-Identifier: Apache-2.0
SELECT current_setting('max_prepared_transactions')::integer < 2 AS skip_test \gset
\if :skip_test
\quit
\endif
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
CREATE TABLE prep_index (id int PRIMARY KEY, val text) USING vexec_duckdb;
INSERT INTO prep_index VALUES (1,'one'), (2,'two');
BEGIN;
UPDATE prep_index SET val='TWO' WHERE id=2;
DELETE FROM prep_index WHERE id=1;
PREPARE TRANSACTION 'vd_index_abort';
SELECT count(*) >= 2 AS internal_locks FROM pg_locks
WHERE pid IS NULL AND locktype='object' AND objid='prep_index'::regclass
  AND classid=(SELECT oid FROM pg_am WHERE amname='vexec_duckdb');
SELECT * FROM prep_index ORDER BY id;
ROLLBACK PREPARED 'vd_index_abort';
SELECT * FROM prep_index ORDER BY id;
BEGIN;
INSERT INTO prep_index VALUES (3,'three');
SAVEPOINT s;
INSERT INTO prep_index VALUES (4,'aborted');
ROLLBACK TO s;
PREPARE TRANSACTION 'vd_index_commit';
SELECT * FROM prep_index ORDER BY id;
\c -
COMMIT PREPARED 'vd_index_commit';
SET enable_seqscan = off;
SELECT * FROM prep_index WHERE id >= 1 ORDER BY id;
RESET enable_seqscan;
-- A prepared update of an unindexed table must not block an independent
-- append, and the two transactions must never reuse a TID.
CREATE TABLE prep_append (id int) USING vexec_duckdb;
INSERT INTO prep_append VALUES (1);
BEGIN;
UPDATE prep_append SET id=2;
PREPARE TRANSACTION 'vd_append_first';
BEGIN;
INSERT INTO prep_append VALUES (3);
PREPARE TRANSACTION 'vd_append_second';
COMMIT PREPARED 'vd_append_second';
SELECT id FROM prep_append ORDER BY id;
COMMIT PREPARED 'vd_append_first';
SELECT count(*), count(DISTINCT ctid), array_agg(id ORDER BY id) FROM prep_append;
BEGIN;
INSERT INTO prep_append VALUES (4);
PREPARE TRANSACTION 'vd_duplicate';
BEGIN;
INSERT INTO prep_append VALUES (5);
PREPARE TRANSACTION 'vd_duplicate';
ROLLBACK PREPARED 'vd_duplicate';
SELECT id FROM prep_append ORDER BY id;
-- Compatible row locks can be prepared independently. An exclusive
-- lock is rejected with NOWAIT until both prepared owners are gone.
BEGIN;
SELECT id FROM prep_index WHERE id=1 FOR SHARE;
PREPARE TRANSACTION 'vd_share_1';
BEGIN;
SELECT id FROM prep_index WHERE id=1 FOR SHARE;
PREPARE TRANSACTION 'vd_share_2';
SELECT id FROM prep_index WHERE id=1 FOR UPDATE NOWAIT;
ROLLBACK PREPARED 'vd_share_1';
SELECT id FROM prep_index WHERE id=1 FOR UPDATE NOWAIT;
ROLLBACK PREPARED 'vd_share_2';
SELECT id FROM prep_index WHERE id=1 FOR UPDATE NOWAIT;
BEGIN;
TRUNCATE prep_index;
INSERT INTO prep_index VALUES (10,'ten');
PREPARE TRANSACTION 'vd_truncate_abort';
ROLLBACK PREPARED 'vd_truncate_abort';
SELECT * FROM prep_index ORDER BY id;
BEGIN;
TRUNCATE prep_index;
INSERT INTO prep_index VALUES (11,'eleven');
PREPARE TRANSACTION 'vd_truncate_commit';
COMMIT PREPARED 'vd_truncate_commit';
SELECT * FROM prep_index;
-- Rewrites can leave obsolete relation OIDs in the writer list, including
-- those created by a rolled-back subtransaction.
CREATE TABLE prep_rewrite (a int) USING vexec_duckdb;
INSERT INTO prep_rewrite VALUES (1);
BEGIN;
SAVEPOINT a;
INSERT INTO prep_rewrite VALUES (1), (2);
ALTER TABLE prep_rewrite ALTER COLUMN a TYPE bigint;
SAVEPOINT b;
INSERT INTO prep_rewrite VALUES (3);
ALTER TABLE prep_rewrite ALTER COLUMN a TYPE int;
SAVEPOINT c;
INSERT INTO prep_rewrite VALUES (4), (5);
ROLLBACK TO SAVEPOINT b;
PREPARE TRANSACTION 'vd_rewrite_commit';
COMMIT PREPARED 'vd_rewrite_commit';
SELECT pg_typeof(a), array_agg(a ORDER BY a) FROM prep_rewrite GROUP BY pg_typeof(a);
DROP TABLE prep_rewrite;
BEGIN;
CREATE TABLE prepared_create (i int) USING vexec_duckdb;
INSERT INTO prepared_create VALUES (17);
PREPARE TRANSACTION 'vd_create_commit';
COMMIT PREPARED 'vd_create_commit';
SELECT * FROM prepared_create;
BEGIN;
DROP TABLE prepared_create;
PREPARE TRANSACTION 'vd_drop_commit';
COMMIT PREPARED 'vd_drop_commit';
DROP TABLE prep_index, prep_append;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) AS remaining_physical_files
FROM pg_ls_dir('base/' || (SELECT oid FROM pg_database WHERE datname=current_database())) f
WHERE left(f,3)='vd_';
SELECT count(*) AS remaining_journals FROM pg_ls_dir('pg_vexec_duckdb', true, false) f
WHERE split_part(f, '_', 1) = (SELECT oid::text FROM pg_database WHERE datname=current_database());
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
