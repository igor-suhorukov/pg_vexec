-- SPDX-License-Identifier: Apache-2.0
SET vexec.mode=off;
CREATE UNLOGGED TABLE probe_keys (id int PRIMARY KEY, label text);
INSERT INTO probe_keys SELECT i,'h'||i FROM generate_series(1,4000)i;
CREATE UNLOGGED TABLE probe_values AS SELECT k, ts, k*ts AS metric
  FROM generate_series(1,3900)k, generate_series(1,32)ts;
CREATE INDEX ON probe_values(k, ts DESC);
ANALYZE probe_keys;
ANALYZE probe_values;
DO $$
DECLARE q text; alt text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather=4;
  SET LOCAL min_parallel_table_scan_size='8MB';
  q := 'SELECT DISTINCT ON(t.label) * FROM probe_keys t JOIN LATERAL
    (SELECT * FROM probe_values v WHERE v.k=t.id ORDER BY ts DESC LIMIT 1) b
    ON true ORDER BY t.label,b.ts DESC';
  EXECUTE 'CREATE TEMP TABLE probe_ref AS '||q;
  SET LOCAL vexec.mode=auto;
  EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) '||q INTO p;
  IF p::text NOT LIKE '%Gather%' OR p::text NOT LIKE '%Index Scan%' THEN
    RAISE EXCEPTION 'missing parallel lookup: %',p;
  END IF;
  EXECUTE 'CREATE TEMP TABLE probe_got AS '||q;
  IF EXISTS ((TABLE probe_ref EXCEPT ALL TABLE probe_got) UNION ALL
             (TABLE probe_got EXCEPT ALL TABLE probe_ref)) THEN
    RAISE EXCEPTION 'mismatched lateral results';
  END IF;
  FOREACH alt IN ARRAY ARRAY[
    replace(q,'LIMIT 1','LIMIT 2'),
    replace(q,'LIMIT 1','LIMIT 1 OFFSET 1'),
    replace(q,'v.k=t.id','v.k=t.id AND metric > 3'),
    replace(q,'v.k=t.id','v.k=42'),
    replace(q,'probe_keys t','probe_keys t TABLESAMPLE SYSTEM (90)'),
    replace(q,'ON true','ON true WHERE t.id < 200')
  ] LOOP
    EXECUTE 'EXPLAIN (FORMAT JSON) '||alt INTO p;
    IF p::text LIKE '%Gather%' THEN RAISE EXCEPTION 'unexpected parallel lookup: %',alt; END IF;
  END LOOP;
  ALTER TABLE probe_keys DROP CONSTRAINT probe_keys_pkey;
  EXECUTE 'EXPLAIN (FORMAT JSON) '||q INTO p;
  IF p::text LIKE '%Gather%' THEN RAISE EXCEPTION 'missing outer key'; END IF;
END $$;
DROP TABLE probe_keys,probe_values,probe_ref,probe_got;
RESET vexec.mode;
