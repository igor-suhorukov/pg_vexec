-- Cost only the kernels that the executor actually compiles.
CREATE TABLE cost_input AS SELECT i, repeat('x',20) payload FROM generate_series(1,100000) i;
ANALYZE cost_input;
DO $$
DECLARE p jsonb; n bigint;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=auto;
  -- LIKE has a kernel, but its I/O-coerced argument makes the whole qual lazy.
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT * FROM cost_input WHERE i::text LIKE ''%7x%''' INTO p;
  IF p::text LIKE '%VecScan%' THEN RAISE EXCEPTION 'discounted an uncompiled qual: %',p; END IF;
  -- A raw scan feeding useful batch work must still be eligible.
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT sum(i) FROM cost_input WHERE i>100' INTO p;
  IF p::text NOT LIKE '%Vec%' THEN RAISE EXCEPTION 'lost useful batch work: %',p; END IF;
  SELECT count(*) INTO n FROM cost_input WHERE i::text LIKE '%7x%';
  IF n<>0 THEN RAISE EXCEPTION 'wrong scalar result'; END IF;
  SET LOCAL vexec.mode=force;
  SELECT count(*) INTO n FROM cost_input WHERE i::text LIKE '%7x%';
  IF n<>0 THEN RAISE EXCEPTION 'wrong forced result'; END IF;
END $$;
-- A CustomScan name alone does not promise batch output. Lazy quals and
-- targets must pay to repack rows; eager scans still remove the boundary.
DO $$
DECLARE q text; p jsonb; conversion float8; node text; lazy boolean;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=force;
  FOR q,node,lazy IN SELECT * FROM (VALUES
    ('SELECT sum(i) FROM cost_input WHERE i::text LIKE ''%7x%''','VecAgg',true),
    ('SELECT sum(i) FROM cost_input WHERE i::text COLLATE "C" LIKE ''%7%''','VecAgg',false),
    ('SELECT sum(i) FROM cost_input WHERE i>100','VecAgg',false),
    ('SELECT i::text FROM cost_input ORDER BY i::text','VecSort',true),
    ('SELECT i FROM cost_input ORDER BY i','VecSort',false),
    ('SELECT count(*) FROM cost_input a JOIN cost_input b USING(i) WHERE a.i::text LIKE ''%7x%'' AND b.i::text LIKE ''%7x%''','VecHashJoin',true),
    ('SELECT count(*) FROM cost_input a JOIN cost_input b USING(i) WHERE a.i::text COLLATE "C" LIKE ''%7%'' AND b.i::text COLLATE "C" LIKE ''%7%''','VecHashJoin',false),
    ('SELECT count(*) FROM cost_input a JOIN cost_input b USING(i)','VecHashJoin',false)
  ) t(query,kind,is_lazy)
  LOOP
    EXECUTE 'EXPLAIN (VEXEC,FORMAT JSON) '||q INTO p;
    SELECT (value->>'Rows In Cost')::float8 INTO conversion
      FROM jsonb_array_elements(p->0->'Vexec'->'Alternatives')
      WHERE value->>'Node'=node AND (value->>'Possible')::boolean;
    IF conversion IS NULL OR (lazy AND conversion<=0) OR (NOT lazy AND conversion>=0) THEN
      RAISE EXCEPTION 'wrong % boundary cost % for %',node,conversion,q;
    END IF;
  END LOOP;
END $$;
DROP TABLE cost_input;
-- Four columns make VecScan lose on row output alone. VecAgg can take
-- batches directly, including a nullable column following variable data.
CREATE TEMP TABLE cost_sums AS
SELECT i, (i%97)::int2 b, i::bigint c, i::float8 d, i::text t, nullif(i%7,3) n
FROM generate_series(1,20000) i;
ANALYZE cost_sums;
DO $$
DECLARE cols text; q text; p jsonb; native record; actual record;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.min_rows=10000;
  FOREACH cols IN ARRAY ARRAY['sum(i),sum(b),sum(c),sum(d)','sum(i),sum(b),sum(c),sum(n)'] LOOP
    q := 'SELECT ' || cols || ' FROM cost_sums';
    SET LOCAL vexec.mode=off;
    EXECUTE q INTO native;
    SET LOCAL vexec.mode=auto;
    EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
    IF p#>>'{0,Plan,Custom Plan Provider}' IS DISTINCT FROM 'VecAgg' OR
       p#>>'{0,Plan,Plans,0,Custom Plan Provider}' IS DISTINCT FROM 'VecScan' THEN
      RAISE EXCEPTION 'missing batch path for %: %',q,p;
    END IF;
    EXECUTE q INTO actual;
    IF actual IS DISTINCT FROM native THEN RAISE EXCEPTION 'wrong sums for %',q; END IF;
  END LOOP;
  SET LOCAL vexec.min_rows=20001;
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
  IF p::text LIKE '%VecScan%' THEN RAISE EXCEPTION 'ignored minimum rows'; END IF;
  SET LOCAL vexec.min_rows=10000;
  SET LOCAL vexec.enable_scan=off;
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
  IF p::text LIKE '%VecScan%' THEN RAISE EXCEPTION 'ignored disabled scans'; END IF;
END $$;
DROP TABLE cost_sums;
-- The cheap planning gate must keep single-row writes, RETURNING,
-- defaults and their errors; low min_rows/force still exercise VecInsert.
CREATE TEMP TABLE short_insert(i int PRIMARY KEY, v int DEFAULT 7 CHECK(v>0));
DO $$
DECLARE m text; n int; p jsonb;
BEGIN
  FOREACH m IN ARRAY ARRAY['off','auto','force'] LOOP
    PERFORM set_config('vexec.mode',m,true);
    EXECUTE 'INSERT INTO short_insert(i) VALUES (1) RETURNING v' INTO n;
    IF n<>7 THEN RAISE EXCEPTION 'lost default in %',m; END IF;
    BEGIN
      EXECUTE 'INSERT INTO short_insert VALUES (2,-1)';
      RAISE EXCEPTION 'lost CHECK in %',m;
    EXCEPTION WHEN check_violation THEN NULL; END;
    EXECUTE 'DELETE FROM short_insert';
  END LOOP;
  SET LOCAL vexec.mode=auto;
  SET LOCAL vexec.min_rows=0;
  EXECUTE 'EXPLAIN (FORMAT JSON,VEXEC) INSERT INTO short_insert VALUES (3,1)' INTO p;
  IF p::text NOT LIKE '%VecInsert%' THEN RAISE EXCEPTION 'skipped eligible insert: %',p; END IF;
END $$;
DROP TABLE short_insert;
