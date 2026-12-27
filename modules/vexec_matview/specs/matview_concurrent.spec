# SPDX-License-Identifier: Apache-2.0
setup
{
    CREATE EXTENSION vexec_matview;
    DO $$
    BEGIN
        IF EXISTS (SELECT FROM pg_extension WHERE extname='vexec_parquet') THEN
            CREATE TABLE ledger (amount int) USING vexec_parquet;
        ELSE
            CREATE TABLE ledger (amount int);
        END IF;
    END $$;
    INSERT INTO ledger SELECT 1 FROM generate_series(1,10000);
    CREATE MATERIALIZED VIEW total AS SELECT sum(amount) AS s FROM ledger;
    SELECT vexec_matview.register('total');
    ANALYZE ledger;
    ANALYZE total;
}
teardown
{
    DROP MATERIALIZED VIEW total;
    DROP TABLE ledger;
    DROP EXTENSION vexec_matview;
}

session reader
setup { LOAD 'vexec_matview'; SET vexec_matview.enabled = on; }
step prepare { PREPARE report AS SELECT sum(amount) FROM ledger; EXECUTE report; }
step report { EXECUTE report; }
step snapshot { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT fresh FROM vexec_matview.status; }
step old { SELECT sum(amount) FROM ledger; }
step finish { COMMIT; }
step state { SELECT fresh FROM vexec_matview.status; SELECT sum(amount) FROM ledger; }

session writer
step start { BEGIN; }
step lock_source { LOCK TABLE ledger IN ACCESS EXCLUSIVE MODE; }
step change { INSERT INTO ledger VALUES (25); }
step publish { COMMIT; }
step abort_write { ROLLBACK; }

session maintainer
step refresh { REFRESH MATERIALIZED VIEW total; }
step other { INSERT INTO ledger VALUES (5); }

# A generic plan built before the change must fall back when it commits.
permutation prepare start change report publish report refresh report
# A second writer can complete independently while the first is outstanding.
permutation start change other abort_write state refresh state
# The first refresh has taken its snapshot before the writer commits.
permutation start lock_source change refresh publish state refresh state
# A heap swap must not leak new totals into an older transaction.
permutation snapshot change refresh old finish state
