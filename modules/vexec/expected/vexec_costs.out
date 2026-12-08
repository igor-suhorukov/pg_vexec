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
DROP TABLE cost_input;
