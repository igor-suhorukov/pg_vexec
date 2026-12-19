-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
BEGIN;
SET LOCAL enable_seqscan = off;
SET LOCAL enable_indexonlyscan = off;
SET LOCAL enable_bitmapscan = off;
CREATE TABLE cleanup_rows (id int, payload text) USING vexec_duckdb;
CREATE INDEX cleanup_idx ON cleanup_rows (id);
INSERT INTO cleanup_rows VALUES (0, 'live');
SELECT pg_relation_size('cleanup_idx') AS initial_size \gset
-- Each aborted subtransaction abandons its reserved TIDs. A later index
-- scan must let B-tree reclaim their entries without killing live rows.
DO $$
BEGIN
    FOR i IN 1..100 LOOP
        BEGIN
            IF EXISTS (SELECT FROM cleanup_rows WHERE id > 0 AND id < 100) THEN
                RAISE data_corrupted USING MESSAGE = 'aborted row is visible';
            END IF;
            INSERT INTO cleanup_rows SELECT j, 'abort' FROM generate_series(1,100) j;
            RAISE reading_sql_data_not_permitted;
        EXCEPTION WHEN reading_sql_data_not_permitted THEN
            NULL;
        END;
    END LOOP;
END;
$$;
SELECT pg_relation_size('cleanup_idx') = :initial_size AS reused_index_space;
SELECT * FROM cleanup_rows WHERE id = 0;
COMMIT;
DROP TABLE cleanup_rows;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
