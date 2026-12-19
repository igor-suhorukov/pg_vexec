# SPDX-License-Identifier: Apache-2.0
setup { SET allow_in_place_tablespaces = true; }
setup { CREATE TABLESPACE vd_isolation_space LOCATION ''; }
setup
{
  CREATE TABLE moved_snapshot (id int PRIMARY KEY, val int) USING vexec_duckdb;
  INSERT INTO moved_snapshot VALUES (1,10),(2,20);
}

teardown { DROP TABLE moved_snapshot; }

session reader
step snapshot { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1 FROM pg_class LIMIT 1; }
step read_old { SELECT * FROM moved_snapshot ORDER BY id; }
step finish { COMMIT; }
step read_new { SELECT * FROM moved_snapshot ORDER BY id; }

session mover
step change { UPDATE moved_snapshot SET val=21 WHERE id=2; INSERT INTO moved_snapshot VALUES (3,30); }
step move { ALTER TABLE moved_snapshot SET TABLESPACE vd_isolation_space; }
step return { ALTER TABLE moved_snapshot SET TABLESPACE pg_default; }
step drop_space { DROP TABLESPACE vd_isolation_space; }

permutation snapshot change move return read_old finish read_new drop_space
