-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=force;
DO $$
DECLARE q text; native jsonb; vector jsonb; fmt text; p jsonb;
BEGIN
 FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
  PERFORM set_config('vexec.batch_format',fmt,true);
  FOREACH q IN ARRAY ARRAY[
   'SELECT i FROM generate_series(1,10001) i',
   'SELECT i FROM generate_series(10001,1,-3) i',
   'SELECT i FROM generate_series(-8191,8192,4) i',
   'SELECT i FROM generate_series(8192::bigint,-8192,-4) i',
   'SELECT i FROM generate_series(2147483647,-2147483647-1,-2147483647-1) i',
   'SELECT i FROM generate_series(''-9223372036854775808''::bigint,9223372036854775807,9223372036854775807) i',
   'SELECT i FROM generate_series(9223372036854775807,''-9223372036854775808''::bigint,''-9223372036854775808''::bigint) i',
   'SELECT i FROM generate_series(9223372036854767615,9223372036854775807,2) i',
   'SELECT i FROM generate_series(2147483646,2147483647) i',
   'SELECT i FROM generate_series(-2147483647-1,-2147483647-1,-1) i',
   'SELECT i FROM generate_series(9223372036854775806::bigint,9223372036854775807::bigint) i',
   'SELECT i FROM generate_series(1::bigint,10::bigint,-1::bigint) i',
   'SELECT i FROM generate_series(NULL::integer,10,0) i',
   'SELECT i FROM generate_series(1,10000) i WHERE i%7=0',
   'SELECT i FROM generate_series(1,10000) i LIMIT 3'] LOOP
   SET LOCAL vexec.mode=off;
   EXECUTE 'SELECT jsonb_agg(t ORDER BY t.i) FROM ('||q||') t' INTO native;
   SET LOCAL vexec.mode=force;
   EXECUTE 'SELECT jsonb_agg(t ORDER BY t.i) FROM ('||q||') t' INTO vector;
   IF native IS DISTINCT FROM vector THEN RAISE EXCEPTION 'series mismatch: %, %',q,fmt; END IF;
  END LOOP;
 END LOOP;
 EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) CREATE TEMP TABLE series_ctas(a,b) AS SELECT i,repeat(''x'',20) FROM generate_series(1,10001) i' INTO p;
 IF p->0->'Plan'->>'Custom Plan Provider' IS DISTINCT FROM 'VecSeries' OR
    coalesce((p->0->'Plan'->>'CTAS Heap Batches')::int,0)<10 THEN RAISE EXCEPTION 'missing bulk CTAS: %',p; END IF;
 IF (SELECT count(*) FROM series_ctas)<>10001 OR
    (SELECT sum(a) FROM series_ctas)<>50015001 OR
    EXISTS(SELECT FROM series_ctas WHERE b<>repeat('x',20)) THEN RAISE EXCEPTION 'CTAS mismatch'; END IF;
 DROP TABLE series_ctas;
 CREATE TEMP TABLE series_ctas AS SELECT 1 i;
 CREATE TEMP TABLE IF NOT EXISTS series_ctas AS SELECT i FROM generate_series(1,20000) i;
 IF (SELECT count(*) FROM series_ctas)<>1 THEN RAISE EXCEPTION 'IF NOT EXISTS executed'; END IF;
 DROP TABLE series_ctas;
 CREATE TEMP TABLE series_ctas AS SELECT i FROM generate_series(1,10000) i WITH NO DATA;
 IF EXISTS(SELECT FROM series_ctas) THEN RAISE EXCEPTION 'WITH NO DATA executed'; END IF;
 DROP TABLE series_ctas;
END $$;
CREATE FUNCTION series_ddl_noop() RETURNS event_trigger LANGUAGE plpgsql AS $$BEGIN END$$;
CREATE EVENT TRIGGER series_ddl ON ddl_command_end EXECUTE FUNCTION series_ddl_noop();
DO $$
DECLARE p jsonb;
BEGIN
 EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) CREATE TEMP TABLE series_ddl_ctas AS SELECT i FROM generate_series(1,10001) i' INTO p;
 IF coalesce((p->0->'Plan'->>'CTAS Heap Batches')::int,0)<10 OR (SELECT count(*) FROM series_ddl_ctas)<>10001 THEN
  RAISE EXCEPTION 'DDL callback path changed: %',p;
 END IF;
 DROP TABLE series_ddl_ctas;
END $$;
DROP EVENT TRIGGER series_ddl;
DROP FUNCTION series_ddl_noop();
-- A DDL-end callback may rename the target and create a decoy under its old
-- name. The native receiver and the batch writer must use the original OID.
CREATE FUNCTION series_ddl_rename() RETURNS event_trigger LANGUAGE plpgsql AS $$
DECLARE obj record;
BEGIN
 IF to_regclass('pg_temp.series_actual') IS NOT NULL THEN RETURN; END IF;
 FOR obj IN SELECT * FROM pg_event_trigger_ddl_commands() LOOP
  IF obj.classid='pg_class'::regclass AND
     (SELECT relname FROM pg_class WHERE oid=obj.objid)='series_rename' THEN
   ALTER TABLE series_rename RENAME TO series_actual;
   CREATE TEMP TABLE series_rename(decoy int);
   INSERT INTO series_rename VALUES(777);
  END IF;
 END LOOP;
END $$;
CREATE EVENT TRIGGER series_rename_trigger ON ddl_command_end EXECUTE FUNCTION series_ddl_rename();
CREATE TEMP TABLE series_rename AS SELECT i FROM generate_series(1,10001) i;
DO $$
BEGIN
 IF (SELECT count(*) FROM series_actual)<>10001 OR
    (SELECT sum(i) FROM series_actual)<>50015001 OR
    (SELECT sum(decoy) FROM series_rename)<>777 THEN RAISE EXCEPTION 'CTAS wrote the renamed target incorrectly'; END IF;
END $$;
DROP EVENT TRIGGER series_rename_trigger;
DROP FUNCTION series_ddl_rename();
DROP TABLE series_actual,series_rename;
-- An additional object-access plugin must still get native CTAS.
CREATE FUNCTION series_access(oid) RETURNS void AS '$libdir/vexec_test','vexec_test_vector_access_hook'
LANGUAGE C VOLATILE;
DO $$
DECLARE p jsonb;
BEGIN
 PERFORM series_access(0::oid);
 EXECUTE 'EXPLAIN (ANALYZE,FORMAT JSON) CREATE TEMP TABLE series_native AS SELECT i FROM generate_series(1,10001) i' INTO p;
 IF p::text LIKE '%CTAS Heap Batches%' OR (SELECT count(*) FROM series_native)<>10001 THEN
  RAISE EXCEPTION 'expected native CTAS with an additional object hook';
 END IF;
 PERFORM series_access(NULL);
 DROP TABLE series_native;
END $$;
DROP FUNCTION series_access(oid);
CREATE ROLE series_denied;
REVOKE EXECUTE ON FUNCTION pg_catalog.generate_series(integer,integer) FROM PUBLIC;
SET ROLE series_denied;
SELECT count(*) FROM generate_series(1,10001);
RESET ROLE;
GRANT EXECUTE ON FUNCTION pg_catalog.generate_series(integer,integer) TO PUBLIC;
DROP ROLE series_denied;
SET plan_cache_mode=force_generic_plan;
PREPARE series_params(bigint,bigint,bigint) AS SELECT * FROM generate_series($1,$2,$3);
EXECUTE series_params(9,3,-3);
EXECUTE series_params(3,1,1);
EXECUTE series_params(1,3,0);
DEALLOCATE series_params;
RESET plan_cache_mode;
SELECT * FROM generate_series(1,2,0) LIMIT 0;
RESET vexec.mode;
