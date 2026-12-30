-- SPDX-License-Identifier: Apache-2.0
-- Run in a scratch database with vexec_matview installed. Check all
-- summaries against recomputation after every batch, including low-memory
-- transition capture and multiple registrations on the same input.
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL vexec_matview.enabled=off;
CREATE TABLE movement(id int PRIMARY KEY, k int, x bigint);
INSERT INTO movement SELECT i, i%21, i%18 FROM generate_series(1,1000) i;
CREATE INDEX ON movement(k,x);
CREATE MATERIALIZED VIEW totals AS
SELECT k,count(*) AS n,count(x) AS nx,sum(x) AS s,avg(x) AS a FROM movement GROUP BY k;
CREATE MATERIALIZED VIEW distribution AS
SELECT k,count(*) AS n,count(x) AS nx,sum(x) AS s,avg(x) AS a,
       min(x) AS lo,max(x) AS hi,count(DISTINCT x) AS c FROM movement GROUP BY k;
CREATE MATERIALIZED VIEW live_totals AS SELECT k,sum(x) AS s FROM movement GROUP BY k;
SELECT vexec_matview.register_incremental('totals','k');
SELECT vexec_matview.register_incremental('distribution','k');
SELECT vexec_matview.register_immediate('live_totals','k');
SELECT setseed(0.333);
SET LOCAL work_mem='64kB';
DO $$
BEGIN
    FOR trial IN 1..75 LOOP
        UPDATE movement SET k=CASE WHEN random()<0.9 THEN (random()*21)::int END,
            x=CASE WHEN random()<0.7 THEN (random()*30-15)::int END WHERE random()<0.2;
        DELETE FROM movement WHERE random()<0.05;
        INSERT INTO movement
        SELECT 1000+trial*50+i, CASE WHEN random()<0.95 THEN (random()*22)::int END,
               (random()*33-15)::int FROM generate_series(1,50) i;
        UPDATE movement SET x=x WHERE false;
        PERFORM vexec_matview.refresh_incremental('totals');
        PERFORM vexec_matview.refresh_incremental('distribution');
        ASSERT NOT EXISTS (
            WITH expected AS (
                SELECT k,count(*),count(x),sum(x),avg(x),min(x),max(x),count(DISTINCT x)
                FROM movement GROUP BY k
            )
            (TABLE expected EXCEPT ALL TABLE distribution)
            UNION ALL (TABLE distribution EXCEPT ALL TABLE expected)
        ) AND NOT EXISTS (
            (SELECT k,n,nx,s,a FROM distribution EXCEPT ALL TABLE totals)
            UNION ALL (TABLE totals EXCEPT ALL SELECT k,n,nx,s,a FROM distribution)
        ) AND NOT EXISTS (
            (TABLE live_totals EXCEPT ALL SELECT k,s FROM distribution)
            UNION ALL (SELECT k,s FROM distribution EXCEPT ALL TABLE live_totals)
        ), format('mismatch after batch %s',trial);
    END LOOP;
END $$;
ROLLBACK;
