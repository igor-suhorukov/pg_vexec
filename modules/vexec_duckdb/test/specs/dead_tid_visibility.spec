# SPDX-License-Identifier: Apache-2.0
setup { CREATE TABLE dead_tid(id int PRIMARY KEY) USING vexec_duckdb; INSERT INTO dead_tid VALUES(0); }
teardown { DROP TABLE dead_tid; }

session reader
step start { BEGIN ISOLATION LEVEL REPEATABLE READ; SET enable_seqscan=off; SELECT id FROM dead_tid WHERE id=0; }
step probe { SELECT count(*) FROM dead_tid WHERE id=1; }
step finish { COMMIT; SELECT count(*) FROM dead_tid WHERE id=1; }

session writer
step insert { BEGIN; INSERT INTO dead_tid VALUES (1); }
step commit_insert { COMMIT; }

permutation start insert probe commit_insert probe finish
