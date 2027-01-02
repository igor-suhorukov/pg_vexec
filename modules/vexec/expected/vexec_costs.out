-- SPDX-License-Identifier: Apache-2.0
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
-- Multiway join cardinality can exceed the tuple count costed by a specific
-- hash join. A vector path must not subtract CPU costs that core never charged.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL work_mem='128MB';
SET LOCAL max_parallel_workers_per_gather=3;
CREATE UNLOGGED TABLE cost_stock AS
  SELECT w AS s_w_id, i AS s_i_id, repeat('x',300) extra
  FROM generate_series(1,10) w, generate_series(1,10000) i;
ALTER TABLE cost_stock ADD PRIMARY KEY(s_w_id,s_i_id);
CREATE UNLOGGED TABLE cost_customer AS
  SELECT w c_w_id,d c_d_id,c c_id,chr(65+c%26)::char(2) c_state,repeat('x',600) extra
  FROM generate_series(1,10) w, generate_series(1,10) d, generate_series(1,300) c;
ALTER TABLE cost_customer ADD PRIMARY KEY(c_w_id,c_d_id,c_id);
CREATE UNLOGGED TABLE cost_orders AS
  SELECT c_w_id o_w_id,c_d_id o_d_id,c_id o_id,c_id o_c_id,date '2020-01-01' o_entry_d
  FROM cost_customer;
ALTER TABLE cost_orders ADD PRIMARY KEY(o_w_id,o_d_id,o_id);
CREATE UNIQUE INDEX ON cost_orders(o_w_id,o_d_id,o_c_id,o_id);
CREATE UNLOGGED TABLE cost_lines AS
  SELECT o_w_id ol_w_id,o_d_id ol_d_id,o_id ol_o_id,i ol_number,
    1+mod(o_id*31+i*13+o_w_id*17+o_d_id*19,10000) ol_i_id,10::numeric(6,2) ol_amount
  FROM cost_orders,generate_series(1,10) i;
ALTER TABLE cost_lines ADD PRIMARY KEY(ol_w_id,ol_d_id,ol_o_id,ol_number);
CREATE UNLOGGED TABLE cost_supplier AS
  SELECT i su_suppkey,65+i%26 su_nationkey FROM generate_series(0,9999) i;
ALTER TABLE cost_supplier ADD PRIMARY KEY(su_suppkey);
CREATE UNLOGGED TABLE cost_nation AS
  SELECT i n_nationkey,chr(i) n_name,i%5 n_regionkey FROM generate_series(65,90) i;
ALTER TABLE cost_nation ADD PRIMARY KEY(n_nationkey);
CREATE UNLOGGED TABLE cost_region AS
  SELECT i r_regionkey,i::text r_name FROM generate_series(0,4) i;
ALTER TABLE cost_region ADD PRIMARY KEY(r_regionkey);
ANALYZE cost_stock;
ANALYZE cost_customer;
ANALYZE cost_orders;
ANALYZE cost_lines;
ANALYZE cost_supplier;
ANALYZE cost_nation;
ANALYZE cost_region;
DO $$
DECLARE q text := $q$
  SELECT n_name,sum(ol_amount) revenue
  FROM cost_customer,cost_orders,cost_lines,cost_stock,cost_supplier,cost_nation,cost_region
  WHERE c_id=o_c_id AND c_w_id=o_w_id AND c_d_id=o_d_id
    AND ol_o_id=o_id AND ol_w_id=o_w_id AND ol_d_id=o_d_id
    AND ol_w_id=s_w_id AND ol_i_id=s_i_id AND mod(s_w_id*s_i_id,10000)=su_suppkey
    AND ascii(substring(c_state from 1 for 1))=su_nationkey
    AND su_nationkey=n_nationkey AND n_regionkey=r_regionkey AND r_name='2'
    AND o_entry_d>=date '2007-01-02'
  GROUP BY n_name ORDER BY revenue DESC$q$;
  p jsonb; native jsonb; actual jsonb;
BEGIN
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO p;
  IF jsonb_path_exists(p,'$.**."Total Cost" ? (@ < 0)') THEN
    RAISE EXCEPTION 'negative multiway join cost';
  END IF;
  SET LOCAL vexec.mode=off;
  EXECUTE 'SELECT jsonb_agg(x ORDER BY n_name) FROM (' || q || ') x' INTO native;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'SELECT jsonb_agg(x ORDER BY n_name) FROM (' || q || ') x' INTO actual;
  IF actual IS DISTINCT FROM native THEN RAISE EXCEPTION 'wrong multiway join answer'; END IF;
END $$;
ROLLBACK;
-- A selective left join still emits every preserved index-only probe row.
-- Keep the vector path feeding the aggregate, even when few rows match.
CREATE TABLE cost_outer_fact AS
  SELECT i%10000+1 AS k, repeat('x',384) pad FROM generate_series(1,100000) i;
CREATE INDEX ON cost_outer_fact(k);
CREATE TABLE cost_outer_dim AS SELECT i id, i%100 category FROM generate_series(1,10000) i;
ALTER TABLE cost_outer_dim ADD PRIMARY KEY(id);
VACUUM FREEZE ANALYZE cost_outer_fact, cost_outer_dim;
DO $$
DECLARE q text; p jsonb; n bigint;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=auto;
  q := 'SELECT count(d.category) FROM cost_outer_fact f LEFT JOIN cost_outer_dim d
        ON f.k=d.id AND d.category<1';
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF NOT jsonb_path_exists(p,'$.**."Custom Plan Provider" ? (@ == "VecHashJoin")') OR
     NOT jsonb_path_exists(p,'$.**."Node Type" ? (@ == "Index Only Scan")') THEN
    RAISE EXCEPTION 'lost the index-only vector outer join: %',p;
  END IF;
  EXECUTE q INTO n;
  IF n<>1000 THEN RAISE EXCEPTION 'wrong preserved join answer'; END IF;
END $$;
DROP TABLE cost_outer_fact,cost_outer_dim;
-- Keep a small heap's partial index path available as a streaming join
-- driver when the heap is too small for a partial sequential scan.
BEGIN;
SET LOCAL vexec.mode=off;
CREATE UNLOGGED TABLE cost_driver_key AS
  SELECT i AS id, CASE WHEN i%26000=0 THEN 'yes' ELSE 'no' END AS label
  FROM generate_series(1,130000) i;
ALTER TABLE cost_driver_key ADD PRIMARY KEY(id);
CREATE INDEX ON cost_driver_key(id) INCLUDE(label);
ALTER TABLE cost_driver_key ALTER COLUMN label SET STATISTICS 10000;
CREATE UNLOGGED TABLE cost_driver_fact AS
  SELECT i AS id, CASE WHEN i%5=0 THEN 26000 ELSE i%130000+1 END AS k
  FROM generate_series(1,500000) i;
CREATE INDEX ON cost_driver_fact(k);
ANALYZE cost_driver_key, cost_driver_fact;
DO $$
DECLARE q text := 'SELECT min(f.id) FROM cost_driver_key d JOIN cost_driver_fact f ON f.k=d.id WHERE d.label=''yes''';
  p jsonb; native int; actual int;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=3;
  SET LOCAL min_parallel_table_scan_size='64MB';
  SET LOCAL min_parallel_index_scan_size='0';
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO p;
  IF NOT jsonb_path_exists(p,'$.Vexec.Alternatives[*] ? (@.Target == "d" && @.Reason == "a selective join driver with a streaming partial index path")') THEN
    RAISE EXCEPTION 'lost the streaming partial index alternative: %',p;
  END IF;
  EXECUTE q INTO actual;
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO native;
  IF actual IS DISTINCT FROM native OR actual<>5 THEN
    RAISE EXCEPTION 'wrong streaming join answer';
  END IF;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||replace(q,'''yes''','''absent''') INTO p;
  IF jsonb_path_exists(p,'$.Vexec.Alternatives[*] ? (@.Target == "d" && @.Reason == "a selective join driver with a streaming partial index path")') THEN
    RAISE EXCEPTION 'discarded a single-key scan: %',p;
  END IF;
END $$;
ROLLBACK;
-- Do not credit a dense indexed heap scan when another selective input
-- can drive the joins. Keep the credit if the join key has no index.
BEGIN;
SET LOCAL vexec.mode=off;
CREATE UNLOGGED TABLE cost_credit_probe AS
  SELECT i AS id, i%1000 AS k FROM generate_series(1,1000000) i;
CREATE INDEX ON cost_credit_probe(k);
CREATE INDEX ON cost_credit_probe(id);
CREATE UNLOGGED TABLE cost_credit_dim AS SELECT i AS k, i%100 AS category FROM generate_series(0,999) i;
ALTER TABLE cost_credit_dim ADD PRIMARY KEY(k);
CREATE UNLOGGED TABLE cost_credit_anchor AS SELECT i AS id, (i%26000=0) AS selected FROM generate_series(1,130000) i;
ALTER TABLE cost_credit_anchor ADD PRIMARY KEY(id);
ALTER TABLE cost_credit_anchor ALTER COLUMN selected SET STATISTICS 10000;
CREATE UNLOGGED TABLE cost_credit_tail AS SELECT i AS id FROM generate_series(1,130000) i;
ALTER TABLE cost_credit_tail ADD PRIMARY KEY(id);
ANALYZE cost_credit_probe,cost_credit_dim,cost_credit_anchor,cost_credit_tail;
DO $$
DECLARE q text := 'SELECT min(p.id) FROM cost_credit_probe p, cost_credit_dim d, cost_credit_anchor a,cost_credit_tail t WHERE p.k=d.k AND p.id=a.id AND a.id=t.id AND d.category=0 AND a.selected';
  p jsonb; credited float8; ordinary float8; native int; actual int; indexed boolean;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=0;
  SET LOCAL vexec.mode=off;
  EXECUTE q INTO native;
  SET LOCAL vexec.mode=auto;
  FOREACH indexed IN ARRAY ARRAY[true,false] LOOP
    IF NOT indexed THEN DROP INDEX cost_credit_probe_k_idx; END IF;
    SET LOCAL vexec.enable_join_filter=on;
    EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO p;
    SELECT (value->>'Total Cost')::float8 INTO credited
      FROM jsonb_array_elements(p->0->'Vexec'->'Alternatives')
      WHERE value->>'Node'='VecHashJoin' AND value->>'Target'='p, d';
    EXECUTE q INTO actual;
    IF actual IS DISTINCT FROM native OR actual<>26000 THEN
      RAISE EXCEPTION 'wrong indexed-filter join answer';
    END IF;
    SET LOCAL vexec.enable_join_filter=off;
    EXECUTE 'EXPLAIN (VEXEC, FORMAT JSON) '||q INTO p;
    SELECT (value->>'Total Cost')::float8 INTO ordinary
      FROM jsonb_array_elements(p->0->'Vexec'->'Alternatives')
      WHERE value->>'Node'='VecHashJoin' AND value->>'Target'='p, d';
    IF credited IS NULL OR ordinary IS NULL OR
       (indexed AND credited<>ordinary) OR (NOT indexed AND credited>=ordinary) THEN
      RAISE EXCEPTION 'wrong heap filter credit: indexed %, credited %, ordinary %',indexed,credited,ordinary;
    END IF;
  END LOOP;
END $$;
ROLLBACK;
-- Independent dimension keys let each parallel worker filter the heap.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL work_mem='64MB';
SET LOCAL max_parallel_workers_per_gather=2;
CREATE UNLOGGED TABLE cost_star_fact AS
  SELECT i%10000+1 AS k, (i/10000)%1000+1 AS d,
         (i/100)%97+1 AS e, i AS amount
  FROM generate_series(1,2000000) i;
ALTER TABLE cost_star_fact SET (parallel_workers=2);
CREATE INDEX ON cost_star_fact(k);
CREATE INDEX ON cost_star_fact(d);
CREATE INDEX ON cost_star_fact(e);
CREATE UNLOGGED TABLE cost_star_key AS
  SELECT i AS id, i%100 AS category FROM generate_series(1,10000) i;
ALTER TABLE cost_star_key ADD PRIMARY KEY(id);
CREATE UNLOGGED TABLE cost_star_date AS SELECT i AS id FROM generate_series(1,1000) i;
ALTER TABLE cost_star_date ADD PRIMARY KEY(id);
CREATE UNLOGGED TABLE cost_star_other AS SELECT i AS id FROM generate_series(1,97) i;
ALTER TABLE cost_star_other ADD PRIMARY KEY(id);
-- Sample all 2M rows. A random sample can move the e<23 estimate
-- across the planner's threshold for partial filter credit.
ALTER TABLE cost_star_fact ALTER COLUMN e SET STATISTICS 7000;
ANALYZE cost_star_fact,cost_star_key,cost_star_date,cost_star_other;
DO $$
DECLARE q text := 'SELECT sum(f.amount) FROM cost_star_fact f, cost_star_key k,cost_star_date d,cost_star_other e
 WHERE f.k=k.id AND f.d=d.id AND f.e=e.id AND k.category=0';
  p jsonb; native bigint; actual bigint;
BEGIN
  EXECUTE q INTO native;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF NOT jsonb_path_exists(p,'$.** ? (@."Custom Plan Provider" == "VecScan" && @."Alias" == "f" && @."Parallel Aware" == true)') THEN
    RAISE EXCEPTION 'lost the partial filtered star probe: %',p;
  END IF;
  EXECUTE q INTO actual;
  IF actual IS DISTINCT FROM native THEN
    RAISE EXCEPTION 'wrong filtered star join answer';
  END IF;
END $$;
-- A shared equality key still qualifies for the dense-probe guard.
-- During GEQO, retain a graded partial credit for moderate restrictions.
SET LOCAL vexec.mode=off;
CREATE UNLOGGED TABLE cost_star_key2 AS SELECT id FROM cost_star_key;
ALTER TABLE cost_star_key2 ADD PRIMARY KEY(id);
ANALYZE cost_star_key2;
DO $$
DECLARE q text := 'SELECT sum(f.amount) FROM cost_star_fact f,cost_star_key k,cost_star_key2 k2,cost_star_date d
 WHERE f.k=k.id AND f.k=k2.id AND f.d=d.id AND k.category=0 AND f.e<23';
  p jsonb; credited float8; ordinary float8; native bigint; actual bigint;
BEGIN
  SET LOCAL geqo=on;
  SET LOCAL geqo_threshold=4;
  SET LOCAL enable_nestloop=off;
  EXECUTE q INTO native;
  SET LOCAL vexec.mode=auto;
  SET LOCAL vexec.enable_join_filter=on;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  credited := (p#>>'{0,Plan,Total Cost}')::float8;
  EXECUTE q INTO actual;
  IF actual IS DISTINCT FROM native THEN
    RAISE EXCEPTION 'wrong graded filter join answer';
  END IF;
  SET LOCAL vexec.enable_join_filter=off;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  ordinary := (p#>>'{0,Plan,Total Cost}')::float8;
  IF credited>=ordinary THEN
    RAISE EXCEPTION 'lost graded partial filter credit: %, %',credited,ordinary;
  END IF;
END $$;
ROLLBACK;
-- A revision key depends on the shared foreign key. Avoid one index
-- lookup per detail row when the two equalities look independent.
BEGIN;
SET LOCAL vexec.mode=off;
SET LOCAL max_parallel_workers_per_gather=0;
SET LOCAL join_collapse_limit=1;
SET LOCAL work_mem='4MB';
CREATE TEMP TABLE probe_dim(id int PRIMARY KEY, label text);
CREATE TEMP TABLE probe_version(id int REFERENCES probe_dim, rev int);
CREATE TEMP TABLE probe_detail(id int REFERENCES probe_dim, rev int, pos int);
INSERT INTO probe_dim SELECT i,md5(i::text) FROM generate_series(1,2000) i;
INSERT INTO probe_version SELECT id,id FROM probe_dim;
INSERT INTO probe_detail SELECT id,id,g FROM probe_dim CROSS JOIN generate_series(1,10) g;
ANALYZE probe_dim,probe_version,probe_detail;
DO $$
DECLARE
  q text := 'SELECT d.label,t.pos FROM probe_detail t
    JOIN probe_version v ON t.id=v.id AND t.rev=v.rev
    JOIN probe_dim d ON d.id=t.id ORDER BY d.label,t.pos LIMIT 20';
  p jsonb;
  expected_rows jsonb;
  actual_rows jsonb;
BEGIN
  EXECUTE 'SELECT jsonb_agg(r) FROM ('||q||') r' INTO expected_rows;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%Nested Loop%' THEN RAISE EXCEPTION 'repeated dimension lookup: %',p; END IF;
  EXECUTE 'SELECT jsonb_agg(r) FROM ('||q||') r' INTO actual_rows;
  IF expected_rows IS DISTINCT FROM actual_rows THEN RAISE EXCEPTION 'wrong dimension rows'; END IF;
  -- A small filtered input still deserves an indexed probe.
  q := replace(q,'ORDER BY','WHERE t.id=123 ORDER BY');
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%probe_dim_pkey%' THEN RAISE EXCEPTION 'lost selective lookup: %',p; END IF;
END $$;
ROLLBACK;
