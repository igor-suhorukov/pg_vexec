-- SPDX-License-Identifier: Apache-2.0
-- Isolate the provider from PostgreSQL's own work_mem threshold.
BEGIN;
SET LOCAL work_mem='64MB';
SET LOCAL enable_nestloop=off;
SET LOCAL enable_mergejoin=off;
SET LOCAL vexec_resource.max_memory_kb='2MB';
SET LOCAL vexec_resource.auto_spill=off;
CREATE TEMP TABLE before_spill ON COMMIT DROP AS
    SELECT * FROM vexec_resource.spills() WHERE pool='batch';
CREATE TEMP TABLE expected_order ON COMMIT DROP AS SELECT i, val FROM sales ORDER BY val,i;
DO $$ BEGIN
    ASSERT (SELECT a.external_sorts=b.external_sorts FROM vexec_resource.spills() a
            JOIN before_spill b USING(pool));
END $$;
SET LOCAL vexec_resource.auto_spill=on;
CREATE TEMP TABLE spilled_order ON COMMIT DROP AS SELECT i, val FROM sales ORDER BY val,i;
SET LOCAL enable_sort=off;
CREATE TEMP TABLE grouped ON COMMIT DROP AS SELECT i, sum(length(val)) AS n FROM sales GROUP BY i;
CREATE TEMP TABLE joined ON COMMIT DROP AS
    SELECT a.i,b.i AS other FROM sales a JOIN sales b ON a.i=b.i;
DO $$
BEGIN
    ASSERT (SELECT a.external_sorts>b.external_sorts AND a.aggregate_files>b.aggregate_files
              AND a.join_files>b.join_files FROM vexec_resource.spills() a JOIN before_spill b USING(pool));
    ASSERT current_setting('work_mem')='64MB';
END $$;
SET LOCAL vexec.mode=off;
DO $$
BEGIN
    ASSERT (SELECT array_agg(i ORDER BY ctid) FROM expected_order) =
           (SELECT array_agg(i ORDER BY ctid) FROM spilled_order);
    ASSERT NOT EXISTS ((SELECT i,32::bigint FROM sales EXCEPT ALL TABLE grouped)
                  UNION ALL (TABLE grouped EXCEPT ALL SELECT i,32::bigint FROM sales));
    ASSERT NOT EXISTS ((SELECT i,i FROM sales EXCEPT ALL TABLE joined)
                  UNION ALL (TABLE joined EXCEPT ALL SELECT i,i FROM sales));
END $$;
ROLLBACK;
SELECT pg_temp.idle();

-- An explicit soft target also works with unlimited buffer quotas.
-- A temporary file failure must unwind the admission and buffer charges.
BEGIN;
SET LOCAL work_mem='64MB';
SET LOCAL vexec_resource.spill_threshold_kb=64;
SET LOCAL temp_file_limit=0;
DO $$ BEGIN
    BEGIN
        EXECUTE 'SELECT i,val FROM sales ORDER BY val,i';
        RAISE EXCEPTION 'expected temporary file limit';
    EXCEPTION WHEN configuration_limit_exceeded THEN
        ASSERT position('temp_file_limit' IN SQLERRM)>0;
    END;
END $$;
ROLLBACK;
SELECT pg_temp.idle();
\echo 'PASS budget-driven sort, aggregate, join and disk failure cleanup'
