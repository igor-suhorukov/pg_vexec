# SPDX-License-Identifier: Apache-2.0
setup
{
  CREATE TABLE brin_versions (id int PRIMARY KEY, val int) USING vexec_duckdb;
  INSERT INTO brin_versions VALUES (1,0);
  CREATE INDEX brin_versions_idx ON brin_versions USING brin(val) WITH (pages_per_range=1);
}
teardown { DROP TABLE brin_versions; }

session reader
step start { BEGIN ISOLATION LEVEL REPEATABLE READ; SET enable_seqscan=off; SET enable_indexscan=off; SET enable_indexonlyscan=off; }
step read_old { SELECT count(*) FROM brin_versions WHERE val=0; }
step read_new { SELECT count(*) FROM brin_versions WHERE val=1; }
step finish { COMMIT; }

session writer
step change { UPDATE brin_versions SET val=1 WHERE id=1; }
step resummarize { DO $$ BEGIN PERFORM brin_desummarize_range('brin_versions_idx', 0); END $$; SELECT brin_summarize_range('brin_versions_idx', 0); }

permutation start read_old change resummarize read_old read_new finish read_old read_new
