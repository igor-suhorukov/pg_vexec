-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
-- Optional integration test in a database with all three extensions.
BEGIN;
CREATE TABLE duck_source(k integer,x integer) USING vexec_duckdb;
INSERT INTO duck_source SELECT n%10,n FROM generate_series(1,5000) n;
CREATE MATERIALIZED VIEW duck_totals AS SELECT k,sum(x) FROM duck_source GROUP BY k;
SELECT vexec_matview.register_incremental('duck_totals','k');
ANALYZE duck_source;
ANALYZE duck_totals;
SET LOCAL vexec_matview.enabled = on;
PREPARE duck_report AS SELECT sum(x) FROM duck_source;
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE duck_report' INTO p;
    ASSERT p::text LIKE '%"Relation Name": "duck_totals"%';
END $$;
SAVEPOINT clean;
INSERT INTO duck_source VALUES(3,17);
DO $$ BEGIN
    ASSERT NOT (SELECT fresh FROM vexec_matview.status WHERE matview='duck_totals'::regclass);
END $$;
ROLLBACK TO clean;
DO $$ BEGIN
    ASSERT (SELECT fresh FROM vexec_matview.status WHERE matview='duck_totals'::regclass);
END $$;
UPDATE duck_source SET k=0 WHERE x=1;
DELETE FROM duck_source WHERE x=2;
DO $$ BEGIN
    ASSERT vexec_matview.refresh_incremental('duck_totals')=3;
    ASSERT (SELECT sum(sum) FROM duck_totals)=12502498;
END $$;
DEALLOCATE duck_report;
ROLLBACK;
