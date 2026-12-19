-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = auto;
-- The FK fast path calls the equality function under a B-tree page lock.
-- A HOT update of an unindexed column retains the existing index entry.
BEGIN;
CREATE TABLE fp_pk_cid (id int, v int DEFAULT 0) USING vexec_duckdb;
CREATE FUNCTION fp_cid_eq(int, int) RETURNS bool LANGUAGE plpgsql AS $$
BEGIN
    UPDATE fp_pk_cid SET v = v + 1 WHERE id OPERATOR(pg_catalog.=) $1;
    RETURN $1 OPERATOR(pg_catalog.=) $2;
END$$;
CREATE OPERATOR =~= (LEFTARG = int, RIGHTARG = int, FUNCTION = fp_cid_eq);
CREATE OPERATOR CLASS fp_cid_ops FOR TYPE int USING btree AS
    OPERATOR 1 pg_catalog.<, OPERATOR 2 pg_catalog.<=, OPERATOR 3 =~=,
    OPERATOR 4 pg_catalog.>=, OPERATOR 5 pg_catalog.>,
    FUNCTION 1 btint4cmp(int, int);
CREATE UNIQUE INDEX fp_pk_cid_id ON fp_pk_cid (id fp_cid_ops);
INSERT INTO fp_pk_cid VALUES (1);
CREATE TABLE fp_fk_cid (a int REFERENCES fp_pk_cid (id)) USING vexec_duckdb;
SAVEPOINT fp_cid;
INSERT INTO fp_fk_cid VALUES (1);
ROLLBACK TO SAVEPOINT fp_cid;
SELECT * FROM fp_pk_cid;
SELECT count(*) FROM fp_fk_cid;
UPDATE fp_pk_cid SET v = 2 WHERE id = 1;
SELECT * FROM fp_pk_cid;
-- Changing an indexed column would recursively insert an index entry.
CREATE INDEX fp_pk_cid_v ON fp_pk_cid (v);
SAVEPOINT indexed_update;
INSERT INTO fp_fk_cid VALUES (1);
ROLLBACK TO SAVEPOINT indexed_update;
SELECT * FROM fp_pk_cid;
ROLLBACK;
-- Ordinary FK checks still work, including the deferred trigger path.
CREATE TABLE normal_pk (id int PRIMARY KEY) USING vexec_duckdb;
CREATE TABLE normal_fk (id int REFERENCES normal_pk DEFERRABLE INITIALLY DEFERRED) USING vexec_duckdb;
INSERT INTO normal_pk VALUES (1);
INSERT INTO normal_fk VALUES (1);
INSERT INTO normal_fk VALUES (2);
SELECT * FROM normal_fk;
DROP TABLE normal_fk, normal_pk;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
