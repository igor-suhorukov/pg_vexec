-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb VERSION '1.2';
SET vexec.mode = off;
SET allow_in_place_tablespaces = true;
CREATE TABLESPACE vd_move_space LOCATION '';
CREATE TABLE moved (id int PRIMARY KEY, val text) USING vexec_duckdb;
INSERT INTO moved VALUES (1,'one'), (2,'two'), (3,'three');
UPDATE moved SET val = 'TWO' WHERE id = 2;
DELETE FROM moved WHERE id = 3;
ALTER TABLE moved SET TABLESPACE vd_move_space;
ALTER EXTENSION vexec_duckdb UPDATE;
CREATE TEMP TABLE before_move USING heap AS SELECT id, ctid AS tid, xmin AS created FROM moved;
ALTER TABLE moved SET TABLESPACE vd_move_space;
SELECT id,val FROM moved ORDER BY id;
SELECT bool_and(m.ctid = b.tid AND m.xmin = b.created) AS same_versions
FROM moved m JOIN before_move b USING (id);
SELECT count(*) FROM vexec_duckdb.locations;
SELECT count(*) AS physical_files FROM pg_ls_dir(regexp_replace(pg_relation_filepath('moved'), '/[^/]+$', '')) f
WHERE left(f, 3) = 'vd_';
SET enable_seqscan = off;
SELECT id,val FROM moved WHERE id=2;
RESET enable_seqscan;
BEGIN;
ALTER TABLE moved SET TABLESPACE pg_default;
INSERT INTO moved VALUES (4,'four');
ROLLBACK;
SELECT id,val FROM moved ORDER BY id;
SELECT (SELECT reltablespace FROM pg_class WHERE oid = 'moved'::regclass) =
       (SELECT oid FROM pg_tablespace WHERE spcname = 'vd_move_space');
INSERT INTO moved VALUES (5,'five');
DELETE FROM moved WHERE id = 1;
ALTER TABLE moved SET TABLESPACE pg_default;
SELECT id,val FROM moved ORDER BY id;
VACUUM FULL moved;
SELECT count(*) FROM vexec_duckdb.locations;
ALTER TABLE moved SET TABLESPACE vd_move_space;
TRUNCATE moved;
INSERT INTO moved VALUES (7,'seven');
SELECT * FROM moved;
DROP TABLE moved;
CREATE UNLOGGED TABLE movable_unlogged (i int PRIMARY KEY) USING vexec_duckdb;
INSERT INTO movable_unlogged VALUES (11),(12);
ALTER TABLE movable_unlogged SET TABLESPACE vd_move_space;
SELECT * FROM movable_unlogged ORDER BY i;
ALTER TABLE movable_unlogged SET TABLESPACE pg_default;
DROP TABLE movable_unlogged;
SELECT count(*) FROM vexec_duckdb.locations;
SELECT count(*) FROM vexec_duckdb.files;
SELECT count(*) FROM vexec_duckdb.files_unlogged;
DROP TABLE before_move;
DROP TABLESPACE vd_move_space;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
