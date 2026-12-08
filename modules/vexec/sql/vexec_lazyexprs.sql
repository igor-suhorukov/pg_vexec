-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages=warning;
CREATE EXTENSION IF NOT EXISTS vexec;
RESET client_min_messages;
SET vexec.mode=off;
CREATE TABLE lazy_input AS SELECT i::float8 v FROM generate_series(-1,40) i;
INSERT INTO lazy_input VALUES(NULL),('NaN'),('Infinity'),('-Infinity');
CREATE FUNCTION lazy_metric(float8) RETURNS float8 LANGUAGE plpgsql IMMUTABLE STRICT COST 1000 AS $$
BEGIN
 IF $1<0 THEN RAISE EXCEPTION USING ERRCODE='22023', MESSAGE='negative metric'; END IF;
 RETURN $1*$1;
END $$;
CREATE FUNCTION lazy_result(q text,m text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE r text;
BEGIN
 PERFORM set_config('vexec.mode',m,true);
 EXECUTE 'SELECT string_agg(t::text,'','' ORDER BY t::text COLLATE "C") FROM ('||q||') t' INTO r;
 RETURN r;
EXCEPTION WHEN OTHERS THEN RETURN SQLSTATE||':'||SQLERRM;
END $$;
DO $$
DECLARE q text; p jsonb;
BEGIN
 FOREACH q IN ARRAY ARRAY[
  'SELECT v FROM lazy_input WHERE v>=0 AND (lazy_metric(v)<10 OR lazy_metric(v)>300)',
  'SELECT v FROM lazy_input WHERE v>=0 AND (lazy_metric(v)>=10 AND lazy_metric(v)<=300)',
  'SELECT v FROM lazy_input WHERE v>=0 AND (10>lazy_metric(v) OR 300<lazy_metric(v))',
  'SELECT v FROM lazy_input WHERE v>=0 AND (lazy_metric(v)<NULL::float8 OR lazy_metric(v)>300)',
  'SELECT v FROM lazy_input WHERE lazy_metric(v)<NULL::float8 AND lazy_metric(v)>300',
  'SELECT v FROM lazy_input WHERE lazy_metric(v)<NULL::float8 AND lazy_metric(v)>NULL::float8',
  'SELECT v FROM lazy_input WHERE lazy_metric(v)<10 OR lazy_metric(v)>300',
  'SELECT v FROM lazy_input WHERE lazy_metric(v)<10 OR lazy_metric(v)>300 LIMIT 0'] LOOP
  IF lazy_result(q,'off') IS DISTINCT FROM lazy_result(q,'auto') OR
     lazy_result(q,'off') IS DISTINCT FROM lazy_result(q,'force') THEN
   RAISE EXCEPTION 'lazy expression mismatch: %',q;
  END IF;
 END LOOP;
 SET LOCAL vexec.mode=auto;
 EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT v FROM lazy_input WHERE lazy_metric(v)<10 OR lazy_metric(v)>300' INTO p;
 IF position('CASE lazy_metric' in p::text)=0 OR
    regexp_count(p->0->'Plan'->>'Filter','lazy_metric')<>1 THEN RAISE EXCEPTION 'no lazy CASE: %',p; END IF;
 SET LOCAL vexec.enable_shared_exprs=off;
 EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT v FROM lazy_input WHERE lazy_metric(v)<10 OR lazy_metric(v)>300' INTO p;
 IF position('CASE' in p::text)>0 THEN RAISE EXCEPTION 'ignored shared expressions switch'; END IF;
END $$;
-- A volatile omitted default remains two independent evaluations.
CREATE FUNCTION lazy_default(float8,float8 DEFAULT random()) RETURNS float8
 LANGUAGE sql IMMUTABLE COST 1000 AS 'SELECT $1+$2';
SET vexec.mode=auto;
DO $$
DECLARE p jsonb;
BEGIN
 EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT v FROM lazy_input WHERE lazy_default(v)<10 OR lazy_default(v)>300' INTO p;
 IF position('CASE' in p::text)>0 THEN RAISE EXCEPTION 'shared volatile default'; END IF;
END $$;
DROP FUNCTION lazy_default(float8,float8);
-- Reusing an operand must not hide native expression-index conditions.
CREATE TABLE lazy_indexed AS SELECT v FROM lazy_input WHERE v>=0;
CREATE INDEX lazy_metric_idx ON lazy_indexed(lazy_metric(v));
SET enable_seqscan=off;
DO $$
DECLARE p jsonb;
BEGIN
 EXECUTE 'EXPLAIN (VERBOSE,FORMAT JSON) SELECT v FROM lazy_indexed WHERE lazy_metric(v)<10 OR lazy_metric(v)>300' INTO p;
 IF position('CASE' in p::text)>0 OR position('lazy_metric_idx' in p::text)=0 THEN
  RAISE EXCEPTION 'hidden expression index: %',p;
 END IF;
END $$;
RESET enable_seqscan;
DROP TABLE lazy_indexed;
DROP FUNCTION lazy_result(text,text),lazy_metric(float8);
DROP TABLE lazy_input;
RESET vexec.mode;
