# SPDX-License-Identifier: Apache-2.0
setup
{
  CREATE TABLE versions (id int PRIMARY KEY, n int) USING vexec_duckdb;
  INSERT INTO versions VALUES (1, 10), (2, 20);
}

teardown { DROP TABLE versions; }

session a
step snapshot_a { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step start_a { BEGIN; }
step read_a { SET enable_seqscan=off; SELECT id,n FROM versions ORDER BY id; }
step change_a { UPDATE versions SET n=n+1 WHERE id=1; }
step end_a { COMMIT; }

session b
step change_b { BEGIN; UPDATE versions SET n=11 WHERE id=1; DELETE FROM versions WHERE id=2; INSERT INTO versions VALUES (3,30); COMMIT; }
step update_b { UPDATE versions SET n=n+2 WHERE id=1; }
step read_b { SET enable_seqscan=off; SELECT id,n FROM versions ORDER BY id; }
step vacuum_b { VACUUM versions; }

permutation snapshot_a read_a change_b vacuum_b read_a end_a read_b vacuum_b read_b
permutation start_a change_a update_b end_a read_b
