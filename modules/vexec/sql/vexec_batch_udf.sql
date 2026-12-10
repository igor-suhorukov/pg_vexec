-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET max_parallel_workers_per_gather = 0;
SET vexec.mode = off;
CREATE TABLE vu_input AS
SELECT i, CASE WHEN i % 31 <> 0 THEN 'r' || i END AS label
FROM generate_series(1, 4099) i;
CREATE FUNCTION vu_labels(xs integer[], labels text[], suffixes text[], offsets integer[])
RETURNS text[] LANGUAGE sql IMMUTABLE AS $$
  SELECT array_agg(label || suffix || (x+off) ORDER BY ord)
  FROM unnest(xs,labels,suffixes,offsets) WITH ORDINALITY AS t(x,label,suffix,off,ord)
$$;
CREATE FUNCTION vu_label(x integer, label text, delta integer DEFAULT 4)
RETURNS text LANGUAGE sql IMMUTABLE
RETURN vexec.batch_value(vu_labels(ARRAY[x],ARRAY[label],ARRAY[':'],ARRAY[delta]));
CREATE TEMP TABLE vu_ref AS
SELECT i, vu_label(label => label, x => i) AS s FROM vu_input WHERE i%3=1;
SET vexec.mode = force;
SET vexec.batch_rows = 1024;
DO $$
DECLARE fmt text; p jsonb; q text; calls int; rows int;
BEGIN
  q := 'SELECT i, vu_label(label => label, x => i) AS s FROM vu_input WHERE i%3=1';
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) '||q INTO p;
    calls := (p->0->'Plan'->>'Batch UDF Calls')::int;
    rows := (p->0->'Plan'->>'Batch UDF Rows')::int;
    IF calls IS NULL OR calls < 2 OR calls >= rows OR rows IS DISTINCT FROM 1367 THEN
      RAISE EXCEPTION 'expected real batch calls over selected rows: %',p;
    END IF;
    EXECUTE 'CREATE TEMP TABLE vu_got AS '||q;
    IF EXISTS ((TABLE vu_ref EXCEPT ALL TABLE vu_got) UNION ALL
               (TABLE vu_got EXCEPT ALL TABLE vu_ref)) THEN
      RAISE EXCEPTION 'batch UDF mismatch: %',fmt;
    END IF;
    DROP TABLE vu_got;
  END LOOP;
END $$;
-- Conditional evaluation, including a row-level exception beyond a LIMIT.
CREATE FUNCTION vu_checked(xs integer[]) RETURNS integer[]
LANGUAGE plpgsql IMMUTABLE AS $$
BEGIN
  IF 31=ANY(xs) THEN RAISE EXCEPTION 'bad value'; END IF;
  RETURN xs;
END $$;
SELECT vexec.batch_value(vu_checked(ARRAY[i])) FROM vu_input WHERE i > 0 LIMIT 2;
SELECT sum(CASE WHEN i<>31 THEN vexec.batch_value(vu_checked(ARRAY[i])) END) FROM vu_input;
DO $$
BEGIN
  PERFORM vexec.batch_value(vu_checked(ARRAY[i])) FROM vu_input;
  RAISE EXCEPTION 'missing row error';
EXCEPTION WHEN raise_exception THEN
  IF SQLERRM <> 'bad value' THEN RAISE; END IF;
END $$;
-- A VOLATILE implementation must see singleton arrays even in force mode.
CREATE OR REPLACE FUNCTION vu_checked(xs integer[]) RETURNS integer[]
LANGUAGE plpgsql VOLATILE AS $$
BEGIN
  IF cardinality(xs)<>1 THEN
    RAISE EXCEPTION USING ERRCODE='58000', MESSAGE='unexpected batch';
  END IF;
  RETURN xs;
END $$;
SELECT count(*) FROM vu_input WHERE vexec.batch_value(vu_checked(ARRAY[i]))=i;
-- A prepared plan must honor ALTER FUNCTION and executor permissions.
PREPARE vu_count AS SELECT count(*) FROM vu_input WHERE vexec.batch_value(vu_checked(ARRAY[i]))=i;
ALTER FUNCTION vu_checked(integer[]) STABLE SECURITY DEFINER;
EXECUTE vu_count;
ALTER FUNCTION vu_checked(integer[]) SECURITY INVOKER SET search_path = pg_catalog;
EXECUTE vu_count;
ALTER FUNCTION vu_checked(integer[]) RESET ALL;
DEALLOCATE vu_count;
CREATE ROLE vu_reader;
GRANT SELECT ON vu_input TO vu_reader;
REVOKE EXECUTE ON FUNCTION vu_checked(integer[]) FROM PUBLIC;
SET ROLE vu_reader;
SELECT vexec.batch_value(vu_checked(ARRAY[i])) FROM vu_input WHERE i=3;
RESET ROLE;
REVOKE SELECT ON vu_input FROM vu_reader;
DROP ROLE vu_reader;
SELECT vexec.batch_value('[0:0]={42}'::int[]), vexec.batch_value(ARRAY[NULL::text]) IS NULL;
SELECT vexec.batch_value(ARRAY[1,2]);
CREATE OR REPLACE FUNCTION vu_checked(xs integer[]) RETURNS integer[]
LANGUAGE plpgsql IMMUTABLE AS $$ BEGIN RETURN ARRAY[1]; END $$;
DO $$
BEGIN
  PERFORM vexec.batch_value(vu_checked(ARRAY[i])) FROM vu_input;
  RAISE EXCEPTION 'accepted wrong batch cardinality';
EXCEPTION WHEN array_subscript_error THEN NULL;
END $$;
DROP TABLE vu_ref,vu_input;
DROP FUNCTION vu_label(integer,text,integer),vu_checked(integer[]),vu_labels(integer[],text[],text[],integer[]);
RESET vexec.batch_rows;
RESET vexec.mode;
RESET max_parallel_workers_per_gather;
