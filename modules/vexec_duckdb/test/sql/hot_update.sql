-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
CREATE TABLE hot_rows (id int PRIMARY KEY, p int, u int) USING vexec_duckdb;
INSERT INTO hot_rows VALUES (1,10,100),(2,20,200),(3,30,300);
UPDATE hot_rows SET p = 11 WHERE id = 1;
UPDATE hot_rows SET p = 12 WHERE id = 1;
SET enable_seqscan = off;
SELECT * FROM hot_rows WHERE id = 1;
INSERT INTO hot_rows VALUES (1,99,999);
-- A new index must index the latest payload under the original TID.
CREATE UNIQUE INDEX CONCURRENTLY hot_payload_idx ON hot_rows (p);
SELECT * FROM hot_rows WHERE p = 12;
UPDATE hot_rows SET u = 101 WHERE id = 1;
-- Both indexes refer to the same root even though the live row is in
-- another block. Neither an exact nor a lossy bitmap may duplicate it.
SET enable_indexscan = off;
SET enable_indexonlyscan = off;
SELECT array_agg(id ORDER BY id) FROM hot_rows WHERE id = 1 OR p = 12;
DROP INDEX hot_payload_idx;
CREATE INDEX hot_payload_brin ON hot_rows USING brin(p) WITH (pages_per_range=1);
SELECT array_agg(id ORDER BY id) FROM hot_rows WHERE p = 12;
SET vexec.mode = force;
SELECT array_agg(id ORDER BY id) FROM hot_rows WHERE p = 12;
SET vexec.mode = off;
SELECT brin_desummarize_range('hot_payload_brin', 0);
SELECT brin_summarize_range('hot_payload_brin', 0);
SELECT array_agg(id ORDER BY id) FROM hot_rows WHERE p = 12;
RESET enable_indexscan;
RESET enable_indexonlyscan;
VACUUM hot_rows;
SELECT * FROM hot_rows WHERE id = 1;
-- Only BRIN indexes the payload now. A changed payload can retain the
-- root's other index entries if the BRIN summary is extended at the root.
SELECT pg_stat_force_next_flush();
SELECT pg_stat_get_tuples_hot_updated('hot_rows'::regclass) AS hot_before \gset
UPDATE hot_rows SET p = 13 WHERE id = 1;
SELECT pg_stat_force_next_flush();
SELECT pg_stat_get_tuples_hot_updated('hot_rows'::regclass) = :hot_before + 1 AS brin_hot;
SELECT * FROM hot_rows WHERE id = 1;
VACUUM hot_rows;
SELECT count(*) FROM hot_rows WHERE p = 12;
SELECT count(*) FROM hot_rows WHERE p = 13;
-- A changed B-tree key must start a new chain.
UPDATE hot_rows SET id = 4 WHERE id = 1;
SELECT count(*) FROM hot_rows WHERE id = 1;
SELECT * FROM hot_rows WHERE id = 4;
UPDATE hot_rows SET id = 1 WHERE id = 4;
BEGIN;
SAVEPOINT hot_rollback;
UPDATE hot_rows SET u = 102 WHERE id = 1;
SELECT * FROM hot_rows WHERE id = 1;
ROLLBACK TO SAVEPOINT hot_rollback;
SELECT * FROM hot_rows WHERE id = 1;
COMMIT;
DELETE FROM hot_rows WHERE id = 1;
VACUUM hot_rows;
INSERT INTO hot_rows VALUES (1,14,103);
REINDEX TABLE hot_rows;
SELECT * FROM hot_rows WHERE id = 1;
RESET enable_seqscan;
DROP TABLE hot_rows;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
