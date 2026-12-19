# SPDX-License-Identifier: Apache-2.0
setup
{
  CREATE TABLE concurrent_build (id int, payload int) USING vexec_duckdb;
  INSERT INTO concurrent_build VALUES (1,10),(2,20);
  CREATE FUNCTION concurrent_key(i int) RETURNS int LANGUAGE plpgsql IMMUTABLE AS $$
  BEGIN
    PERFORM pg_advisory_xact_lock(280115);
    RETURN i;
  END$$;
}

teardown
{
  DROP TABLE concurrent_build;
  DROP FUNCTION concurrent_key(int);
}

session blocker
step hold { BEGIN; DO $$ BEGIN PERFORM pg_advisory_xact_lock(280115); END$$; }
step release { COMMIT; }

session builder
step build { CREATE UNIQUE INDEX CONCURRENTLY concurrent_build_idx ON concurrent_build (concurrent_key(id)); }

session writer
step write { INSERT INTO concurrent_build VALUES (3,30); UPDATE concurrent_build SET payload=31 WHERE id=3; UPDATE concurrent_build SET id=4 WHERE id=2; DELETE FROM concurrent_build WHERE id=1; }
step read { SET enable_seqscan=off; SELECT id,payload FROM concurrent_build WHERE concurrent_key(id) IN (1,2,3,4) ORDER BY id; }
step valid { SELECT (indisready AND indisvalid)::int AS ok FROM pg_index WHERE indexrelid='concurrent_build_idx'::regclass; }

permutation hold build write release read valid
