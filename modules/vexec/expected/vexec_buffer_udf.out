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
END $test$;
DROP SCHEMA vu_buffer CASCADE;
