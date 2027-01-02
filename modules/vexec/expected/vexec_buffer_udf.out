-- SPDX-License-Identifier: Apache-2.0
SET client_min_messages = warning;
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE SCHEMA vu_buffer;
SET search_path = vu_buffer, public;
CREATE FUNCTION identity_col(n integer, x bytea) RETURNS bytea LANGUAGE SQL IMMUTABLE RETURN x;
CREATE FUNCTION identity_col(x bigint) RETURNS bigint AS '$libdir/vexec','vexec_buffer_function'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
CREATE TABLE signals AS SELECT i,nullif((i%31)::bigint,3) x FROM generate_series(1,3001) i;
SET vexec.mode = force;
DO $$
DECLARE fmt text; p jsonb;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT identity_col(x) FROM signals WHERE i%3=0' INTO p;
    IF coalesce((p->0->'Plan'->>'Vector UDF Rows')::int,0)<>1000 THEN RAISE EXCEPTION 'missing buffer calls %',p; END IF;
    IF EXISTS (SELECT FROM signals WHERE i%3=0 AND identity_col(x) IS DISTINCT FROM x)
      THEN RAISE EXCEPTION 'invalid buffer values/validity'; END IF;
  END LOOP;
END $$;
CREATE FUNCTION bad(n integer,x bytea) RETURNS bytea LANGUAGE SQL IMMUTABLE RETURN ''::bytea;
CREATE FUNCTION bad(real) RETURNS real AS '$libdir/vexec','vexec_buffer_function'
LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
DO $$ BEGIN
  PERFORM bad(1::real);
  RAISE EXCEPTION 'malformed result accepted';
EXCEPTION WHEN data_exception THEN NULL; END $$;
CREATE FUNCTION add_rows(s text,n integer,x bytea) RETURNS text LANGUAGE SQL IMMUTABLE
RETURN (s::bigint+n)::text;
CREATE FUNCTION add_rows(text,bigint) RETURNS text AS '$libdir/vexec','vexec_buffer_transition'
LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
CREATE AGGREGATE nrows(bigint) (SFUNC=add_rows,STYPE=text,INITCOND='0');
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT i%11,nrows(x) FROM signals GROUP BY i%11' INTO p;
  IF coalesce((p->0->'Plan'->>'Vector SFUNC Calls')::int,0)=0 OR EXISTS
    (SELECT FROM signals GROUP BY i%11 HAVING nrows(x)::bigint<>count(x))
    THEN RAISE EXCEPTION 'missing or incorrect grouped buffer transition %',p; END IF;
  PERFORM set_config('vexec.mode','off',true);
  IF EXISTS (SELECT FROM signals GROUP BY i%11 HAVING nrows(x)::bigint<>count(x))
    THEN RAISE EXCEPTION 'incorrect singleton buffer transition'; END IF;
END $$;
DO $test$
DECLARE p jsonb;
BEGIN
  IF NOT EXISTS (SELECT FROM pg_available_extensions WHERE name='plpython3u') THEN RETURN; END IF;
  CREATE EXTENSION IF NOT EXISTS plpython3u;
  EXECUTE $sql$CREATE FUNCTION product(n integer, x bytea, y bytea) RETURNS bytea LANGUAGE plpython3u IMMUTABLE AS $py$
from array import array
a = memoryview(x)[:4*n].cast('i')
b = memoryview(y)[:4*n].cast('i')
valid = bytes(l & r for l, r in zip(x[4*n:], y[4*n:]))
return array('q', (a[i]*b[i] for i in range(n))).tobytes() + valid
$py$ $sql$;
  CREATE FUNCTION product(integer,integer) RETURNS bigint AS '$libdir/vexec','vexec_buffer_function'
    LANGUAGE C IMMUTABLE SUPPORT vexec.vector_function;
  EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT product(i,x::int) FROM signals WHERE i%3=0' INTO p;
  IF coalesce((p->0->'Plan'->>'Vector UDF Rows')::int,0)<>1000 OR EXISTS
    (SELECT FROM signals WHERE product(i,x::int) IS DISTINCT FROM i*x)
    THEN RAISE EXCEPTION 'PL/Python column call failed %',p; END IF;
  EXECUTE $sql$CREATE FUNCTION dot_step(s bigint,n integer,x bytea,y bytea) RETURNS bigint
    LANGUAGE plpython3u IMMUTABLE AS $py$
a = memoryview(x)[:4*n].cast('i')
b = memoryview(y)[:4*n].cast('i')
return s + sum(left*right for left, right in zip(a,b))
$py$ $sql$;
  CREATE FUNCTION dot_step(bigint,integer,integer) RETURNS bigint AS '$libdir/vexec','vexec_buffer_transition'
    LANGUAGE C IMMUTABLE STRICT SUPPORT vexec.vector_function;
  CREATE AGGREGATE dot(integer,integer) (SFUNC=dot_step,STYPE=bigint,INITCOND='0');
  IF EXISTS(SELECT FROM signals GROUP BY i%5 HAVING dot(i,x::int)<>sum(i*x))
    THEN RAISE EXCEPTION 'incorrect PL/Python dot product'; END IF;
END $test$;
DROP SCHEMA vu_buffer CASCADE;
