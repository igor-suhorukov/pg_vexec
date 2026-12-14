-- SPDX-License-Identifier: Apache-2.0
-- Run as the bootstrap superuser in a disposable database.
BEGIN;
CREATE ROLE like_test_reader;
SET LOCAL vexec.mode=off;
CREATE TEMP TABLE like_keys(i integer PRIMARY KEY);
INSERT INTO like_keys SELECT generate_series(1,150000);
ANALYZE like_keys;
GRANT SELECT ON like_keys TO like_test_reader;
REVOKE EXECUTE ON FUNCTION pg_catalog.int4eq(integer,integer) FROM PUBLIC;
SET LOCAL vexec.mode=auto;
SET LOCAL ROLE like_test_reader;
DO $$
DECLARE p jsonb; matched integer;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT i FROM like_keys WHERE i::text COLLATE "C" LIKE ''501''' INTO p;
  IF p::text LIKE '%Index Cond%' THEN
    RAISE EXCEPTION 'unavailable equality used for index probe';
  END IF;
  SELECT i INTO STRICT matched FROM like_keys WHERE i::text COLLATE "C" LIKE '501';
  IF matched::text IS DISTINCT FROM '501' THEN RAISE EXCEPTION 'wrong match'; END IF;
END $$;
RESET ROLE;
GRANT EXECUTE ON FUNCTION pg_catalog.int4eq(integer,integer) TO PUBLIC;
REVOKE EXECUTE ON FUNCTION pg_catalog.textlike(text,text) FROM PUBLIC;
SET LOCAL ROLE like_test_reader;
DO $$
DECLARE pat text;
BEGIN
  FOREACH pat IN ARRAY ARRAY['501','%01','%01%','50%'] LOOP
    BEGIN
      EXECUTE format('SELECT i FROM like_keys WHERE i::text COLLATE "C" LIKE %L',pat);
      RAISE EXCEPTION 'missing LIKE permission check for %',pat;
    EXCEPTION WHEN insufficient_privilege THEN NULL;
    END;
  END LOOP;
END $$;
RESET ROLE;
ROLLBACK;
SELECT 'permission checks passed';
