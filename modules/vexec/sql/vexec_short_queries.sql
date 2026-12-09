-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TABLE short_probe(id int PRIMARY KEY, payload text);
INSERT INTO short_probe SELECT i,repeat('x',1000) FROM generate_series(1,12000) i;
ANALYZE short_probe;
SET vexec.mode=force;
SET vexec.debug_require_vector=on;
CREATE FUNCTION short_plan(q text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  RETURN p->0->'Plan';
END $$;
SELECT short_plan('SELECT payload FROM short_probe WHERE id=7 LIMIT 1')::text
       LIKE '%Index Scan%' AS point_index,
       short_plan('SELECT 1 FROM short_probe LIMIT 1')::text
       NOT LIKE '%Custom Scan%' AS first_row;
SELECT payload=repeat('x',1000) AS found FROM short_probe WHERE id=7;
SELECT EXISTS(SELECT 1 FROM short_probe WHERE id=-1) AS missing;
-- Auto's cheap point/probe paths must keep parameter binding and LIMIT's
-- boundary; a scalar aggregate must still consume its entire input.
SET vexec.mode=auto;
SET vexec.debug_require_vector=off;
PREPARE short_lookup(int) AS SELECT id FROM short_probe WHERE id=$1;
EXECUTE short_lookup(7);
EXECUTE short_lookup(9);
DEALLOCATE short_lookup;
SELECT short_plan('SELECT 1 FROM short_probe LIMIT 1')::text
       NOT LIKE '%Custom Scan%' AS auto_first_row;
SELECT sum(id+7)=72090000 AS scalar_aggregate FROM short_probe;
SET vexec.mode=force;
SET vexec.debug_require_vector=on;
-- A multirow range retains force coverage.
SELECT short_plan('SELECT id FROM short_probe WHERE id BETWEEN 1 AND 2000')::text
       LIKE '%Vec%' AS vector_range;
-- A LIMIT above a blocking subquery must retain vector aggregation.
SELECT short_plan('SELECT * FROM (SELECT count(*) FROM short_probe) s LIMIT 1')::text
       LIKE '%VecAgg%' AS aggregate_kept;
DROP FUNCTION short_plan(text);
DROP TABLE short_probe;
RESET vexec.debug_require_vector;
RESET vexec.mode;
