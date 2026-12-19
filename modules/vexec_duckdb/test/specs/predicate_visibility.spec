# SPDX-License-Identifier: Apache-2.0
setup
{
  CREATE TABLE ssi_pts (id int) USING vexec_duckdb;
  INSERT INTO ssi_pts VALUES (1),(2);
}
teardown { DROP TABLE ssi_pts; }

session a
step a_start { BEGIN ISOLATION LEVEL SERIALIZABLE; SET LOCAL enable_seqscan=off; }
step a_read { SELECT id FROM ssi_pts WHERE ctid='(0,1)'; }
step a_point_lock { SELECT (count(*) FILTER (WHERE locktype='tuple') > 0 AND count(*) FILTER (WHERE locktype='relation') = 0)::int AS ok FROM pg_locks WHERE relation='ssi_pts'::regclass AND mode='SIReadLock' AND pid=pg_backend_pid(); }
step a_range { SELECT id FROM ssi_pts WHERE ctid >= '(0,3)' AND ctid <= '(0,4)'; }
step a_page_lock { SELECT (count(*) FILTER (WHERE locktype='page') > 0 AND count(*) FILTER (WHERE locktype='relation') = 0)::int AS ok FROM pg_locks WHERE relation='ssi_pts'::regclass AND mode='SIReadLock' AND pid=pg_backend_pid(); }
step a_write { UPDATE ssi_pts SET id=10 WHERE ctid='(0,1)'; }
step a_other { UPDATE ssi_pts SET id=20 WHERE ctid='(0,2)'; }
step a_end { COMMIT; }

session b
step b_start { BEGIN ISOLATION LEVEL SERIALIZABLE; SET LOCAL enable_seqscan=off; }
step b_read { SELECT id FROM ssi_pts WHERE ctid='(0,2)'; }
step b_first { SELECT id FROM ssi_pts WHERE ctid='(0,1)'; }
step b_write { UPDATE ssi_pts SET id=11 WHERE ctid='(0,1)'; }
step b_insert { INSERT INTO ssi_pts VALUES (3); }
step b_end { COMMIT; }

permutation a_start a_read a_point_lock b_start b_read a_other a_end b_write b_end
permutation a_start a_range a_page_lock b_start b_first b_insert b_end a_write a_end
