-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE TABLE modulo_input AS SELECT i AS id,
  CASE WHEN i%97=0 THEN NULL WHEN i%1009=0 THEN -2147483648
       WHEN i%1013=0 THEN 2147483647 ELSE i%2001-1000 END AS a,
  repeat(md5(i::text),4) AS t FROM generate_series(1,32769)i;
ANALYZE modulo_input;
CREATE FUNCTION pg_temp.modulo_answer(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
  EXECUTE 'SELECT md5(coalesce(string_agg(q::text,'','' ORDER BY q::text COLLATE "C"),''''))
    FROM ('||q||')q' INTO r;
  RETURN r;
EXCEPTION WHEN OTHERS THEN RETURN SQLSTATE||':'||SQLERRM;
END $$;
DO $$
DECLARE fmt text; layout text; q text; expected text; actual text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH layout IN ARRAY ARRAY['datum','view','offsets'] LOOP
      PERFORM set_config('vexec.batch_varlena_layout',layout,true);
      FOREACH q IN ARRAY ARRAY[
        'SELECT id,length(t) FROM modulo_input WHERE a%97=0',
        'SELECT id,octet_length(t) FROM modulo_input WHERE 0=a%7',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%7=-1',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%2=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%1=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%7=2147483647',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%7=-2147483648',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%0=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%(-1)=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%(-7)=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%NULL=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%7=NULL',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%97=0 AND id>100',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%97=0 AND t LIKE ''%123%''',
        'SELECT id,t FROM modulo_input WHERE a%97=0 LIMIT 17',
        'SELECT 1/(a+1000),length(t) FROM modulo_input WHERE a%97=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE 1/(a+1000)>0 AND a%97=0',
        'SELECT sum(length(t)) FROM modulo_input WHERE a%97=0 OR a IS NULL'
      ] LOOP
        SET LOCAL vexec.mode=off;
        expected:=pg_temp.modulo_answer(q);
        SET LOCAL vexec.mode=force;
        actual:=pg_temp.modulo_answer(q);
        IF expected IS DISTINCT FROM actual THEN
          RAISE EXCEPTION 'modulo prefilter mismatch in %/%: %: % <> %',fmt,layout,q,expected,actual;
        END IF;
      END LOOP;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.batch_format=postgres;
  SET LOCAL vexec.batch_varlena_layout=datum;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT sum(length(t)) FROM modulo_input WHERE a%97=0' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Modulo Prefilter Rows Checked" ? (@ > 0)') OR
     NOT jsonb_path_exists(p,'$.**."Rows Prefiltered" ? (@ > 0)') THEN
    RAISE EXCEPTION 'selective modulo check was not used: %',p; END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT sum(length(t)) FROM modulo_input WHERE a%1=0' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Modulo Prefilter Batches Skipped" ? (@ > 0)') THEN
    RAISE EXCEPTION 'unselective modulo check did not back off: %',p; END IF;
  -- With no varlena materialization, vector quals remain preferable.
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT sum(id) FROM modulo_input WHERE a%97=0' INTO p;
  IF p::text LIKE '%Modulo Prefilter%' THEN RAISE EXCEPTION 'unneeded scalar modulo check'; END IF;
  SET LOCAL vexec.enable_prefilter=off;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT sum(length(t)) FROM modulo_input WHERE a%97=0' INTO p;
  IF p::text LIKE '%Modulo Prefilter%' THEN RAISE EXCEPTION 'disabled prefilter was used'; END IF;
  SET LOCAL vexec.enable_prefilter=on;
  SET LOCAL plan_cache_mode=force_generic_plan;
  EXECUTE 'PREPARE modulo_param(int,int) AS SELECT sum(length(t)) FROM modulo_input WHERE a%$1=$2';
  EXECUTE 'EXECUTE modulo_param(97,0)' INTO actual;
  SET LOCAL vexec.mode=off;
  SELECT sum(length(t))::text INTO expected FROM modulo_input WHERE a%97=0;
  IF expected IS DISTINCT FROM actual THEN RAISE EXCEPTION 'generic modulo parameter mismatch'; END IF;
  SET LOCAL vexec.mode=force;
  EXECUTE 'EXECUTE modulo_param(NULL,0)' INTO actual;
  IF actual IS NOT NULL THEN RAISE EXCEPTION 'NULL modulo parameter changed'; END IF;
  BEGIN
    EXECUTE 'EXECUTE modulo_param(0,0)';
    RAISE EXCEPTION 'zero divisor stopped raising';
  EXCEPTION WHEN division_by_zero THEN NULL;
  END;
  EXECUTE 'DEALLOCATE modulo_param';
END $$;
-- A user operator with the same spelling is not the builtin modulo.
CREATE FUNCTION pg_temp.other_modulo(int,int) RETURNS int
  LANGUAGE plpgsql IMMUTABLE STRICT AS $$ BEGIN RETURN $1; END $$;
CREATE OPERATOR pg_temp.% (LEFTARG=int,RIGHTARG=int,FUNCTION=pg_temp.other_modulo);
DO $$
DECLARE expected text; q text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  FOREACH q IN ARRAY ARRAY[
    'SELECT sum(length(t)) FROM modulo_input WHERE a OPERATOR(pg_temp.%) 7=0',
    'SELECT sum(length(t)) FROM modulo_input WHERE a%7=0 AND id%97=0',
    'SELECT sum(length(t)) FROM modulo_input WHERE a%1=0 AND id%2=0'
  ] LOOP
    SET LOCAL vexec.mode=off;
    expected:=pg_temp.modulo_answer(q);
    SET LOCAL vexec.mode=force;
    IF expected IS DISTINCT FROM pg_temp.modulo_answer(q) THEN
      RAISE EXCEPTION 'mixed modulo checks changed results: %',q; END IF;
  END LOOP;
END $$;
DROP OPERATOR pg_temp.% (int,int);
DROP FUNCTION pg_temp.other_modulo(int,int);
-- Retry after backoff: the first region keeps every row, the next rejects
-- almost all. A check disabled by the first region must become useful again.
SET vexec.mode=off;
CREATE TABLE modulo_regions AS SELECT i AS id,
  CASE WHEN i<=131072 THEN 0 ELSE i%2001-1000 END AS a,
  md5(i::text) AS t FROM generate_series(1,300000)i;
VACUUM FREEZE ANALYZE modulo_regions;
DO $$
DECLARE expected bigint; actual bigint; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=off;
  SELECT sum(length(t)) INTO expected FROM modulo_regions WHERE a%997=0;
  SET LOCAL vexec.mode=force;
  SELECT sum(length(t)) INTO actual FROM modulo_regions WHERE a%997=0;
  IF expected IS DISTINCT FROM actual THEN RAISE EXCEPTION 'modulo region mismatch'; END IF;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT sum(length(t)) FROM modulo_regions WHERE a%997=0' INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Modulo Prefilter Batches Skipped" ? (@ > 0)') OR
     NOT jsonb_path_exists(p,'$.**."Rows Prefiltered" ? (@ > 10000)') THEN
    RAISE EXCEPTION 'modulo check did not resume after backoff: %',p; END IF;
END $$;
-- Missing attributes (pre-ALTER tuples) must be left to the ordinary qual.
ALTER TABLE modulo_input ADD COLUMN added int DEFAULT 7;
DO $$
DECLARE expected text; q text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  q:='SELECT sum(length(t)) FROM modulo_input WHERE added%7=0';
  SET LOCAL vexec.mode=off;
  expected:=pg_temp.modulo_answer(q);
  SET LOCAL vexec.mode=force;
  IF expected IS DISTINCT FROM pg_temp.modulo_answer(q) THEN
    RAISE EXCEPTION 'missing attribute modulo mismatch'; END IF;
  q:='SELECT o.n,g.* FROM (VALUES(2),(13),(29))o(n) CROSS JOIN LATERAL
    (SELECT sum(length(t)) FROM modulo_input WHERE id<o.n*1000 AND a%7=0 OFFSET 0)g';
  SET LOCAL vexec.mode=off;
  expected:=pg_temp.modulo_answer(q);
  SET LOCAL vexec.mode=force;
  IF expected IS DISTINCT FROM pg_temp.modulo_answer(q) THEN
    RAISE EXCEPTION 'modulo rescan mismatch'; END IF;
END $$;
-- Worker-local feedback must not affect partial aggregation answers.
ALTER TABLE modulo_input SET (parallel_workers=2);
DO $$
DECLARE expected text; q text:='SELECT sum(length(t)) FROM modulo_input WHERE a%7=0';
BEGIN
  SET LOCAL max_parallel_workers_per_gather=2;
  SET LOCAL vexec.mode=off;
  expected:=pg_temp.modulo_answer(q);
  SET LOCAL vexec.mode=force;
  IF expected IS DISTINCT FROM pg_temp.modulo_answer(q) THEN
    RAISE EXCEPTION 'parallel modulo mismatch'; END IF;
END $$;
BEGIN;
ALTER FUNCTION pg_catalog.int4mod(integer,integer) SET search_path=pg_catalog;
SET LOCAL vexec.mode=force;
DO $$
DECLARE p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON)
    SELECT sum(length(t)) FROM modulo_input WHERE a%7=0' INTO p;
  IF p::text LIKE '%Modulo Prefilter%' THEN RAISE EXCEPTION 'modulo settings bypassed'; END IF;
END $$;
ROLLBACK;
BEGIN;
CREATE ROLE vexec_modulo_guard;
GRANT SELECT ON modulo_input TO vexec_modulo_guard;
REVOKE EXECUTE ON FUNCTION pg_catalog.int4mod(integer,integer) FROM PUBLIC;
SET LOCAL ROLE vexec_modulo_guard;
SET LOCAL vexec.mode=force;
DO $$
BEGIN
  BEGIN
    PERFORM sum(length(t)) FROM modulo_input WHERE a%7=0;
    RAISE EXCEPTION 'missing modulo EXECUTE was bypassed';
  EXCEPTION WHEN insufficient_privilege THEN NULL;
  END;
END $$;
ROLLBACK;
DROP FUNCTION pg_temp.modulo_answer(text);
DROP TABLE modulo_input,modulo_regions;
RESET vexec.mode;
