-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
SET max_parallel_maintenance_workers = 0;
CREATE TABLE concurrent_test (id int, payload text) USING vexec_duckdb;
INSERT INTO concurrent_test VALUES (1,'a'), (2,'b'), (3,NULL);
UPDATE concurrent_test SET payload='c' WHERE id=2;
CREATE UNIQUE INDEX CONCURRENTLY concurrent_test_id ON concurrent_test(id);
CREATE INDEX CONCURRENTLY concurrent_test_expr ON concurrent_test (upper(payload)) WHERE payload IS NOT NULL;
SELECT indisready,indisvalid FROM pg_index WHERE indrelid='concurrent_test'::regclass ORDER BY indexrelid;
INSERT INTO concurrent_test VALUES (4,'d');
UPDATE concurrent_test SET id=5 WHERE id=3;
DELETE FROM concurrent_test WHERE id=1;
SET enable_seqscan=off;
SELECT * FROM concurrent_test WHERE id IN (1,2,3,4,5) ORDER BY id;
SELECT id FROM concurrent_test WHERE upper(payload)='C';
RESET enable_seqscan;
REINDEX INDEX CONCURRENTLY concurrent_test_id;
REINDEX TABLE CONCURRENTLY concurrent_test;
SELECT count(*) FROM pg_index WHERE indrelid='concurrent_test'::regclass AND indisvalid;
INSERT INTO concurrent_test VALUES (2,'duplicate');
DROP INDEX CONCURRENTLY concurrent_test_expr;
SELECT id FROM concurrent_test ORDER BY id;
DROP TABLE concurrent_test;
-- A parallel concurrent GIN build supplies its scan to the table AM.
-- Ending that scan must also release the worker's registered snapshot.
SET max_parallel_maintenance_workers = 2;
SET min_parallel_table_scan_size = 0;
SET min_parallel_index_scan_size = 0;
CREATE TABLE concurrent_gin (j jsonb) USING vexec_duckdb WITH (parallel_workers = 2);
INSERT INTO concurrent_gin SELECT jsonb_build_object('id', i) FROM generate_series(1,10000) i;
CREATE INDEX CONCURRENTLY concurrent_gin_idx ON concurrent_gin USING gin (j jsonb_path_ops);
SET enable_seqscan = off;
SELECT count(*) FROM concurrent_gin WHERE j @> '{"id":5}';
RESET enable_seqscan;
DROP TABLE concurrent_gin;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
