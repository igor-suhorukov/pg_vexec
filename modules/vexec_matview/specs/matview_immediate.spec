# SPDX-License-Identifier: Apache-2.0
setup
{
    CREATE EXTENSION vexec_matview;
    CREATE TABLE messages (k integer, v integer);
    CREATE MATERIALIZED VIEW running AS
        SELECT k, count(*) AS n, count(v) AS m, sum(v) AS s FROM messages GROUP BY k;
    DO $$ BEGIN PERFORM vexec_matview.register_immediate('running','k'); END $$;
}
teardown
{
    DROP MATERIALIZED VIEW running;
    DROP TABLE messages;
    DROP EXTENSION vexec_matview;
}
session first
step start { BEGIN; INSERT INTO messages VALUES (1,10); }
step finish { COMMIT; }
step cancel { ROLLBACK; }

session second
step append { INSERT INTO messages VALUES (1,20); }
step refresh { REFRESH MATERIALIZED VIEW running; }
step snapshot { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT count(*) FROM running; }
step end_snapshot { ROLLBACK; }

session reader
step check { SELECT count(*) AS groups, coalesce(sum(s),0) AS total FROM running; }

permutation start append check finish check
permutation start append cancel check
permutation start refresh finish check
permutation snapshot start finish refresh check end_snapshot
