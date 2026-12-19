-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_duckdb;
SET vexec.mode = off;
CREATE TABLE sampled (id int PRIMARY KEY, val text) USING vexec_duckdb;
SELECT count(*) FROM sampled TABLESAMPLE SYSTEM (100);
INSERT INTO sampled SELECT g, g::text FROM generate_series(1,1000) g;
DELETE FROM sampled WHERE id <= 100;
UPDATE sampled SET val = 'changed' WHERE id = 101;
BEGIN;
INSERT INTO sampled VALUES (1001,'aborted');
ROLLBACK;
INSERT INTO sampled VALUES (1002,'new');
SELECT count(*), count(DISTINCT ctid), count(*) FILTER (WHERE val='changed')
FROM sampled TABLESAMPLE SYSTEM (100);
SELECT count(*), count(DISTINCT ctid), count(*) FILTER (WHERE val='changed')
FROM sampled TABLESAMPLE BERNOULLI (100);
SELECT count(*) FROM sampled TABLESAMPLE SYSTEM (0);
SELECT count(*) FROM sampled TABLESAMPLE BERNOULLI (0);
SELECT (SELECT array_agg(id ORDER BY id) FROM sampled TABLESAMPLE SYSTEM (50) REPEATABLE (42))
    IS NOT DISTINCT FROM
    (SELECT array_agg(id ORDER BY id) FROM sampled TABLESAMPLE SYSTEM (50) REPEATABLE (42)) AS repeatable;
SELECT (SELECT array_agg(id ORDER BY id) FROM sampled TABLESAMPLE BERNOULLI (30) REPEATABLE (42))
    IS NOT DISTINCT FROM
    (SELECT array_agg(id ORDER BY id) FROM sampled TABLESAMPLE BERNOULLI (30) REPEATABLE (42)) AS repeatable;
SELECT count(*) BETWEEN 1 AND 900 AS partial_sample
FROM sampled TABLESAMPLE BERNOULLI (30) REPEATABLE (42);
SELECT g, (SELECT count(*) FROM sampled TABLESAMPLE BERNOULLI (g))
FROM (VALUES (0), (100), (0), (100)) AS rates(g);
SET vexec.mode = auto;
SELECT count(*) FROM sampled TABLESAMPLE SYSTEM (100) WHERE id > 1000;
CREATE TABLE empty_columns () USING vexec_duckdb;
INSERT INTO empty_columns SELECT FROM generate_series(1,300);
SELECT count(*) FROM empty_columns TABLESAMPLE BERNOULLI (100);
DROP TABLE sampled, empty_columns;
DROP EXTENSION vexec_duckdb;
DROP EXTENSION vexec;
