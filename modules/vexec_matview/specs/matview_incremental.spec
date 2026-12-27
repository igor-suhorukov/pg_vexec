# SPDX-License-Identifier: Apache-2.0
setup
{
    CREATE EXTENSION vexec_matview;
    DO $$
    BEGIN
        IF EXISTS (SELECT FROM pg_extension WHERE extname='vexec_parquet') THEN
            CREATE TABLE events (k int, amount int) USING vexec_parquet;
        ELSE
            CREATE TABLE events (k int, amount int);
        END IF;
    END $$;
    INSERT INTO events SELECT 1,1 FROM generate_series(1,10000);
    CREATE MATERIALIZED VIEW totals AS SELECT k,sum(amount) AS s FROM events GROUP BY k;
    SELECT vexec_matview.register_incremental('totals','k');
    ANALYZE events;
    ANALYZE totals;
}
teardown
{
    DROP MATERIALIZED VIEW totals;
    DROP TABLE events;
    DROP EXTENSION vexec_matview;
}

session reader
setup { DEALLOCATE ALL; LOAD 'vexec_matview'; SET vexec_matview.enabled = on; }
step prepare { PREPARE report AS SELECT sum(amount) FROM events; EXECUTE report; }
step state { SELECT fresh FROM vexec_matview.status; EXECUTE report; SELECT sum(s) FROM totals; }
step snapshot { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT sum(s) FROM totals; }
step finish { COMMIT; }

session writer
step write { BEGIN; INSERT INTO events VALUES (1,10),(2,5); }
step publish { COMMIT; }
step cancel { ROLLBACK; }

session maintainer
step refresh { SELECT vexec_matview.refresh_incremental('totals'); }
step hold { BEGIN; SELECT vexec_matview.refresh_incremental('totals'); }
step release { COMMIT; }

# Refresh waits for an active writer before choosing its snapshot.
permutation prepare write refresh publish state
permutation prepare write refresh cancel state
# Readers keep their previous generation while maintenance commits.
permutation prepare snapshot write publish refresh state finish state
# A writer arriving during maintenance leaves a new change pending.
permutation prepare write publish hold write release publish state refresh state
