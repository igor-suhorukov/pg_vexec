# SPDX-License-Identifier: Apache-2.0
setup
{
  CREATE TABLE vis (n int) USING vexec_duckdb;
  INSERT INTO vis VALUES (1);
}

teardown { DROP TABLE vis; }

session a
step start_a { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step read_a  { SELECT ctid, n FROM vis ORDER BY n; }
step add_a   { INSERT INTO vis VALUES (3); }
step fetch_a { SELECT ctid, n FROM vis WHERE ctid IN ('(0,2)', '(0,3)'); }
step end_a   { COMMIT; }

session b
step add_b   { INSERT INTO vis VALUES (2); }
step read_b  { SELECT ctid, n FROM vis ORDER BY n; }

permutation start_a read_a add_b add_a read_a fetch_a read_b end_a read_b
permutation start_a add_a add_b read_a end_a read_b
