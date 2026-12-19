# SPDX-License-Identifier: Apache-2.0
setup
{
  CREATE TABLE vacuum_versions (id int) USING vexec_duckdb;
  INSERT INTO vacuum_versions VALUES (1);
  INSERT INTO vacuum_versions VALUES (2);
}
teardown { DROP TABLE vacuum_versions; }

session reader
step start { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1 AS snapshot; }
step read_rows { SET LOCAL vexec.mode=off; SELECT sum(id) FROM vacuum_versions; }
step read_vector { SET LOCAL vexec.mode=force; SELECT sum(id) FROM vacuum_versions; }
step finish { COMMIT; }

session writer
step del { DELETE FROM vacuum_versions WHERE id=1; }
step clean { VACUUM vacuum_versions; }
step files { SELECT count(*) FROM vexec_duckdb.files WHERE filenumber=pg_relation_filenode('vacuum_versions'); }

permutation start del clean files read_rows finish clean files
permutation del start read_rows clean files finish clean files
permutation del start clean files read_rows read_vector finish
