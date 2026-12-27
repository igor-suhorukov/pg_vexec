-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
-- Supply -v target=vexec_parquet or -v target=vexec_duckdb.
BEGIN;
CREATE TABLE target_data(k int,x int);
INSERT INTO target_data SELECT n%10,n FROM generate_series(1,10000) n;
CREATE MATERIALIZED VIEW target_groups USING :target AS
SELECT k,sum(x) FROM target_data GROUP BY k WITH NO DATA;
SELECT vexec_matview.register_incremental('target_groups','k');
CREATE UNIQUE INDEX ON target_groups(k);
ANALYZE target_data;
ANALYZE target_groups;
SET LOCAL vexec_matview.enabled=on;
PREPARE target_report AS SELECT sum(x) FROM target_data;
DO $$
DECLARE p json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) EXECUTE target_report' INTO p;
    ASSERT p::text LIKE '%"Relation Name": "target_groups"%',p::text;
END $$;
INSERT INTO target_data VALUES (2,100);
SAVEPOINT pending;
DO $$ BEGIN ASSERT vexec_matview.refresh_incremental('target_groups')=1; END $$;
DO $$ BEGIN ASSERT (SELECT sum(sum) FROM target_groups)=50005100; END $$;
ROLLBACK TO pending;
DO $$ BEGIN ASSERT (SELECT sum(sum) FROM target_groups)=50005000; END $$;
REFRESH MATERIALIZED VIEW target_groups;
DO $$ BEGIN ASSERT (SELECT sum(sum) FROM target_groups)=50005100; END $$;
DELETE FROM target_data WHERE k=2;
DO $$ BEGIN ASSERT vexec_matview.refresh_incremental('target_groups')=0; END $$;
DO $$ BEGIN ASSERT (SELECT count(*) FROM target_groups)=9; END $$;
DEALLOCATE target_report;
ROLLBACK;
