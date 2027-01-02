# SPDX-License-Identifier: Apache-2.0
setup
{
  CREATE TABLE compact_iso (id int PRIMARY KEY) USING vexec_parquet;
  INSERT INTO compact_iso VALUES (1),(2);
}
teardown { DROP TABLE compact_iso; }

session reader
step snapshot { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT * FROM compact_iso ORDER BY id; }
step reread { SELECT * FROM compact_iso ORDER BY id; }
step oldcount { SET LOCAL vexec.mode=force; SELECT count(*) FROM compact_iso; }
step release { COMMIT; }

session writer
step erase { DELETE FROM compact_iso; }
step newcount { SET vexec.mode=force; SELECT count(*) FROM compact_iso; }
step vacuum { VACUUM compact_iso; }
step stats { SELECT files,live_rows,dead_rows FROM vexec_parquet.compaction_stats('compact_iso'); }
step retry { SELECT * FROM vexec_parquet.compact('compact_iso'); }

permutation snapshot erase vacuum stats retry reread release vacuum stats
permutation erase snapshot vacuum stats vacuum reread release vacuum stats
permutation snapshot erase newcount oldcount release
