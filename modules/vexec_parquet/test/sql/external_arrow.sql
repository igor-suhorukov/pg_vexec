-- SPDX-License-Identifier: Apache-2.0
-- Tables that read the files of another writer, pyarrow's
-- (test/data/make_files.py, written into VPQ_TEST_DATA before the test)
\getenv data VPQ_TEST_DATA
SELECT :'data' || '/all.parquet' AS all_file, :'data' || '/part-*.parquet' AS parts,
	:'data' || '/nested.parquet' AS nested, :'data' || '/paged.parquet' AS paged \gset
-- the columns as a table would declare them
SELECT name, type, nullable, arrow_type FROM vexec_parquet.columns(:'all_file');
SELECT vexec_parquet.column_list(:'all_file') AS columns \gset
CREATE TABLE arrow_all (:columns) USING vexec_parquet WITH (location = :'all_file');
SELECT count(*) FROM arrow_all;
SELECT * FROM arrow_all WHERE id IN (0, 1, 3, 5, 999) ORDER BY id;
SELECT count(*), sum(i8), sum(i16), sum(i32), sum(u8), sum(u16), sum(u32), sum(u64), sum(f16), sum(f32),
	count(b) FILTER (WHERE b), count(DISTINCT dict), min(s), max(ls), sum(length(bin)) FROM arrow_all;
SELECT min(d32), max(d64), min(ts_s), max(ts_ms), min(ts_us), max(ts_ns), min(tz_us), max(t32), min(t64)
FROM arrow_all;
SELECT sum(dec9), sum(dec18), sum(dec38), count(uu), count(nul) FROM arrow_all;
SELECT row_group, rows FROM vexec_parquet.file_row_groups(:'all_file');
-- the same rows in three files: other codecs, another order of columns
CREATE TABLE arrow_parts (:columns) USING vexec_parquet WITH (location = :'parts');
SELECT count(*) AS differ FROM ((TABLE arrow_all EXCEPT ALL TABLE arrow_parts)
	UNION ALL (TABLE arrow_parts EXCEPT ALL TABLE arrow_all)) x;
-- through vexec's source, in both formats
SET vexec.mode = force;
SELECT count(*) AS differ FROM ((TABLE arrow_all EXCEPT ALL TABLE arrow_parts)
	UNION ALL (TABLE arrow_parts EXCEPT ALL TABLE arrow_all)) x;
SELECT count(*), sum(u32), sum(f16), min(ts_ns), max(dec38), count(DISTINCT dict) FROM arrow_parts;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
	SELECT count(*), sum(i32) FROM arrow_all WHERE id BETWEEN 600 AND 610;
SELECT count(*), sum(i32) FROM arrow_all WHERE id BETWEEN 600 AND 610;
EXPLAIN (VERBOSE, COSTS OFF) SELECT count(*), min(id), max(ts_us) FROM arrow_all;
SELECT count(*), min(id), max(ts_us) FROM arrow_all;
SET vexec.batch_format = arrow;
SELECT count(*), sum(u64), max(s), min(d64), max(t32) FROM arrow_parts;
RESET vexec.batch_format;
RESET vexec.mode;
-- columns read as other types: integers, half and single floats as
-- doubles, every unit of time, decimals as numeric, a dictionary as text
CREATE TABLE arrow_cast (id int4, u8 int8, f16 float8, f32 float8, s varchar(9), ts_ns timestamptz,
	t32 time, dec9 numeric, u64 numeric, dict varchar) USING vexec_parquet WITH (location = :'all_file');
SELECT * FROM arrow_cast WHERE id < 3 ORDER BY id;
-- a type no file's column is read as
SELECT vpq_error(format('CREATE TABLE arrow_bad (dec9 float8) USING vexec_parquet WITH (location = %L)', :'all_file'));
-- an unsigned value past the column's type, and a nested column as text; columns() declares it an array (PQ20)
CREATE TABLE arrow_narrow (u32 int2) USING vexec_parquet WITH (location = :'all_file');
SELECT max(u32) FROM arrow_narrow;
SELECT vpq_error(format('CREATE TABLE arrow_nested (id int8, l text) USING vexec_parquet WITH (location = %L)', :'nested'));
SELECT * FROM vexec_parquet.columns(:'nested');
-- rows fetched by their TIDs (a TID scan; scan.c's point reads): each
-- column's data page holding the row read alone, walked to by the pages'
-- headers where the file has no offset index (pyarrow's default), found by
-- it where it has one; a type a point read does not make -- a half float, a
-- dictionary, a date64, seconds and nanoseconds -- read from its chunk whole
CREATE TABLE arrow_paged (:columns) USING vexec_parquet WITH (location = :'paged');
SELECT vexec_parquet.fetch_stats(true) IS NOT NULL AS reset;
SET enable_seqscan = off;
CREATE TEMP TABLE fetched_all AS SELECT * FROM arrow_all
WHERE ctid = ANY (ARRAY(SELECT ctid FROM arrow_all WHERE id % 37 = 0 OR id IN (0, 249, 250, 999)));
RESET enable_seqscan;
SELECT fetches, pages > 0 AS pages_read, indexed AS by_offset_index, whole > 0 AS some_read_whole
FROM vexec_parquet.fetch_stats();
SELECT count(*) AS rows, (SELECT count(*) FROM ((TABLE fetched_all EXCEPT ALL
	(SELECT * FROM arrow_all WHERE id % 37 = 0 OR id IN (0, 249, 250, 999))) UNION ALL
	((SELECT * FROM arrow_all WHERE id % 37 = 0 OR id IN (0, 249, 250, 999)) EXCEPT ALL TABLE fetched_all)) x) AS differ
FROM fetched_all;
SELECT vexec_parquet.fetch_stats(true) IS NOT NULL AS reset;
SET enable_seqscan = off;
CREATE TEMP TABLE fetched_paged AS SELECT * FROM arrow_paged
WHERE ctid = ANY (ARRAY(SELECT ctid FROM arrow_paged WHERE id % 37 = 0 OR id IN (0, 399, 400, 999)));
RESET enable_seqscan;
SELECT fetches, pages > 0 AS pages_read, indexed = pages AS by_offset_index, whole > 0 AS some_read_whole
FROM vexec_parquet.fetch_stats();
SELECT count(*) AS rows, (SELECT count(*) FROM ((TABLE fetched_paged EXCEPT ALL
	(SELECT * FROM arrow_all WHERE id % 37 = 0 OR id IN (0, 399, 400, 999))) UNION ALL
	((SELECT * FROM arrow_all WHERE id % 37 = 0 OR id IN (0, 399, 400, 999)) EXCEPT ALL TABLE fetched_paged)) x) AS differ
FROM fetched_paged;
-- Wide point reads without an offset index. Each row group starts a new
-- cache. Read the first, second, middle and last records, with NULLs,
-- adjacent hits and another miss beyond the forward window.
SELECT :'data' || '/wide.parquet' AS wide_file \gset
SELECT vexec_parquet.column_list(:'wide_file') AS wide_cols \gset
CREATE TABLE wide_fetch (:wide_cols) USING vexec_parquet WITH (location = :'wide_file');
CREATE TEMP TABLE wide_ref AS SELECT ctid AS tid, w.* FROM wide_fetch w
  WHERE id IN (0, 1, 16385, 16386, 40003, 40004, 40258, 40259, 45000, 65535);
SET enable_seqscan = off;
DO $$
BEGIN
  PERFORM * FROM vexec_parquet.fetch_stats(true);
  CREATE TEMP TABLE wide_got AS SELECT ctid AS tid, w.* FROM wide_fetch w
    WHERE ctid = ANY (ARRAY(SELECT tid FROM wide_ref));
  IF NOT (SELECT fetches = 10 AND indexed = 0 AND kept > 0 AND whole = 0
          FROM vexec_parquet.fetch_stats())
  THEN RAISE EXCEPTION 'expected point reads with page reuse'; END IF;
  IF EXISTS ((TABLE wide_ref EXCEPT ALL TABLE wide_got)
             UNION ALL (TABLE wide_got EXCEPT ALL TABLE wide_ref))
  THEN RAISE EXCEPTION 'wide point reads differ'; END IF;
END $$;
RESET enable_seqscan;
DROP TABLE wide_fetch, wide_ref, wide_got;
-- Keep a complete group in one participant only when the footer
-- supplies evidence of many different keys.
SELECT :'data' || '/pairs.parquet' AS plain, :'data' || '/pairs_stats.parquet' AS reported \gset
CREATE TABLE pairs_plain (k text, v bigint) USING vexec_parquet WITH (location = :'plain');
CREATE TABLE pairs_stats (k text, v bigint) USING vexec_parquet WITH (location = :'reported');
SET vexec.mode = off;
CREATE TEMP TABLE pair_ref AS SELECT k, count(DISTINCT v) AS n FROM pairs_plain GROUP BY k;
DO $$
DECLARE p jsonb; q text := 'SELECT k, count(DISTINCT v) AS n FROM pairs_stats GROUP BY k';
BEGIN
  SET LOCAL vexec.mode = force;
  SET LOCAL vexec.batch_format = arrow;
  SET LOCAL max_parallel_workers_per_gather = 2;
  SET LOCAL parallel_setup_cost = 0;
  SET LOCAL parallel_tuple_cost = 0;
  SET LOCAL min_parallel_table_scan_size = 0;
  EXECUTE 'EXPLAIN (VERBOSE, FORMAT JSON) ' || replace(q, 'pairs_stats', 'pairs_plain') INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Partition Key"[*] ? (@ == "pairs_plain.v")')
  THEN RAISE EXCEPTION 'expected pair partitioning without distinct counts'; END IF;
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) ' || q INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Partition Key"[*] ? (@ == "pairs_stats.k")')
     OR jsonb_path_exists(p, '$.**."Partition Key"[*] ? (@ == "pairs_stats.v")')
     OR NOT jsonb_path_exists(p, '$.**."Partition Format" ? (@ == "packed groups")')
  THEN RAISE EXCEPTION 'expected one packed exchange'; END IF;
  EXECUTE 'CREATE TEMP TABLE pair_got AS ' || q;
  IF EXISTS ((TABLE pair_ref EXCEPT ALL TABLE pair_got)
             UNION ALL (TABLE pair_got EXCEPT ALL TABLE pair_ref))
  THEN RAISE EXCEPTION 'grouped counts differ'; END IF;
  -- Rank every group, including the NULL key and the all-NULL argument group.
  q := q || ' ORDER BY n DESC LIMIT 9000';
  SET LOCAL work_mem = '32MB';
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) ' || q INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Packed Pairs Ranked" ? (@ > 0)')
  THEN RAISE EXCEPTION 'expected direct ranking of retained pairs'; END IF;
  IF NOT jsonb_path_exists(p, '$.**."Pair Runs Packed" ? (@ > 0)')
  THEN RAISE EXCEPTION 'expected direct packing of pair runs'; END IF;
  EXECUTE 'CREATE TEMP TABLE pair_rank AS ' || q;
  IF EXISTS ((TABLE pair_ref EXCEPT ALL TABLE pair_rank)
             UNION ALL (TABLE pair_rank EXCEPT ALL TABLE pair_ref))
  THEN RAISE EXCEPTION 'ranked counts differ'; END IF;
  SET LOCAL vexec.enable_final_references = off;
  EXECUTE 'CREATE TEMP TABLE pair_copy AS ' || q;
  IF EXISTS ((TABLE pair_ref EXCEPT ALL TABLE pair_copy)
             UNION ALL (TABLE pair_copy EXCEPT ALL TABLE pair_ref))
  THEN RAISE EXCEPTION 'copied counts differ'; END IF;
END $$;
RESET vexec.mode;
DROP TABLE pairs_plain, pairs_stats, pair_ref, pair_got, pair_rank, pair_copy;
-- Preserve the Arrow dictionary across the batch source boundary.
SET vexec.mode = force;
SET vexec.batch_dictionary = on;
SET vexec.batch_varlena_layout = offsets;
DO $$
DECLARE
  p json;
  n int;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT id FROM arrow_all WHERE dict = ''cat4''' INTO p;
  IF p::text NOT LIKE '%Batches With Dictionaries%' THEN
    RAISE EXCEPTION 'expected a dictionary scan';
  END IF;
  SELECT count(*) INTO n FROM arrow_all WHERE dict = 'cat4';
  IF n <> 172 THEN RAISE EXCEPTION 'unexpected dictionary matches %', n; END IF;
END $$;
RESET vexec.batch_varlena_layout;
RESET vexec.batch_dictionary;
RESET vexec.mode;
-- Use page statistics within one row group and preserve payload positions and TIDs.
SELECT :'data' || '/page_bounds.parquet' AS page_bounds_file \gset
CREATE TABLE page_bounds (k int, v text, k64 bigint, payload_id bigint) USING vexec_parquet WITH (location = :'page_bounds_file');
SET vexec.mode = off;
CREATE TEMP TABLE page_ref AS SELECT ctid AS tid,k,v FROM page_bounds WHERE k BETWEEN -130 AND 391;
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
SELECT * FROM vexec_parquet.scan_stats(true) \gset
DO $$
BEGIN
  IF EXISTS (WITH got AS (SELECT ctid AS tid,k,v FROM page_bounds WHERE k BETWEEN -130 AND 391)
             (TABLE got EXCEPT ALL TABLE page_ref) UNION ALL (TABLE page_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'page selection differs'; END IF;
  IF (SELECT units_cut FROM vexec_parquet.scan_stats()) = 0 THEN RAISE EXCEPTION 'no page range selected'; END IF;
END $$;
SELECT * FROM vexec_parquet.scan_stats(true) \gset
DO $$
DECLARE keys int[];
BEGIN
  SELECT array_agg(k ORDER BY k) INTO keys FROM page_bounds WHERE k IN (-31001, 31001);
  IF keys IS DISTINCT FROM ARRAY[-31001,31001] OR (SELECT units_cut FROM vexec_parquet.scan_stats()) < 2
  THEN RAISE EXCEPTION 'expected two disjoint page ranges'; END IF;
END $$;
-- A dense predicate and one hit per batch visit the same row group.
DO $$
DECLARE dense_pages bigint; sparse_pages bigint;
BEGIN
  PERFORM * FROM vexec_parquet.scan_stats(true);
  PERFORM sum(length(v)) FROM page_bounds WHERE k % 4 <> 0;
  SELECT pages_decoded INTO dense_pages FROM vexec_parquet.scan_stats(true);
  PERFORM sum(length(v)) FROM page_bounds WHERE k % 4096 = 37;
  SELECT pages_decoded INTO sparse_pages FROM vexec_parquet.scan_stats();
  IF sparse_pages = 0 OR sparse_pages >= dense_pages
  THEN RAISE EXCEPTION 'expected fewer decoded pages with sparse payloads (%, %)', sparse_pages, dense_pages; END IF;
END $$;
-- A late step containing both bigint and text reads only the selected pages.
SET vexec.mode = off;
CREATE TEMP TABLE mixed_ref AS SELECT ctid AS tid,k,v,payload_id FROM page_bounds WHERE k % 4096 = 37;
SET vexec.mode = force;
DO $$
DECLARE dense_pages bigint; sparse_pages bigint;
BEGIN
  PERFORM * FROM vexec_parquet.scan_stats(true);
  PERFORM v,payload_id FROM page_bounds WHERE k % 4 <> 0;
  SELECT pages_decoded INTO dense_pages FROM vexec_parquet.scan_stats(true);
  CREATE TEMP TABLE mixed_got AS SELECT ctid AS tid,k,v,payload_id FROM page_bounds WHERE k % 4096 = 37;
  SELECT pages_decoded INTO sparse_pages FROM vexec_parquet.scan_stats();
  IF sparse_pages = 0 OR sparse_pages >= dense_pages OR sparse_pages > 2 * (SELECT count(*) FROM mixed_ref) OR
     EXISTS ((TABLE mixed_ref EXCEPT ALL TABLE mixed_got) UNION ALL (TABLE mixed_got EXCEPT ALL TABLE mixed_ref))
  THEN RAISE EXCEPTION 'mixed sparse payload differs (dense %, sparse %)', dense_pages, sparse_pages; END IF;
END $$;
-- Independently indexed columns have different physical page boundaries.
SET vexec.mode = off;
CREATE TEMP TABLE both_ref AS SELECT ctid AS tid,k64,v FROM page_bounds
  WHERE k BETWEEN -13000 AND 9000 AND k64 BETWEEN 28000 AND 40000;
SET vexec.mode = force;
DO $$
BEGIN
  PERFORM * FROM vexec_parquet.scan_stats(true);
  PERFORM v FROM page_bounds WHERE k < -16000 AND k64 > 48000;
  IF FOUND OR (SELECT units_cut FROM vexec_parquet.scan_stats()) <> 0
  THEN RAISE EXCEPTION 'disjoint page ranges should read no span'; END IF;
  IF EXISTS (WITH got AS (SELECT ctid AS tid,k64,v FROM page_bounds
       WHERE k BETWEEN -13000 AND 9000 AND k64 BETWEEN 28000 AND 40000)
       (TABLE got EXCEPT ALL TABLE both_ref) UNION ALL (TABLE both_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'intersected page ranges differ'; END IF;
END $$;
DROP TABLE page_bounds;
-- Native LIST bounds supply Hive keys and prune unrelated directories.
SELECT :'data' || '/hive' AS hive_dir \gset
CREATE TABLE hive_root (k bigint, y int, m int) PARTITION BY LIST(y);
CALL vexec_parquet.refresh_hive('hive_root', :'hive_dir', ARRAY['y','m']::name[]);
CALL vexec_parquet.refresh_hive('hive_root', :'hive_dir', ARRAY['y','m']::name[]);
CREATE TEMP TABLE hive_all AS SELECT tableoid AS rel,ctid AS tid,k,y,m FROM hive_root;
DO $$
DECLARE p json;
BEGIN
  IF (SELECT count(*) FROM hive_all) <> 24 OR
     (SELECT count(*) FROM hive_root WHERE y=2026 AND m=12) <> 8
  THEN RAISE EXCEPTION 'Hive rows differ'; END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT k FROM hive_root WHERE y=2026 AND m=12' INTO p;
  IF p::text LIKE '%Append%' THEN RAISE EXCEPTION 'Hive partitions not pruned'; END IF;
  IF EXISTS ((SELECT tableoid,ctid,k FROM hive_root WHERE y=2026 AND m=12)
             EXCEPT ALL (SELECT rel,tid,k FROM hive_all WHERE y=2026 AND m=12))
  THEN RAISE EXCEPTION 'Hive row identity changed'; END IF;
END $$;
DROP TABLE hive_root;
-- Dictionary pages can back an ordinary string field. Group codes restart
-- in each row group; an unencoded high-cardinality column stays flat.
SELECT :'data' || '/categories.parquet' AS categories_file \gset
CREATE TABLE categories(id bigint, category text, url text) USING vexec_parquet WITH (location = :'categories_file');
SET vexec.mode = off;
CREATE TEMP TABLE category_ref AS SELECT category, count(*) AS n, sum(id) AS ids FROM categories GROUP BY 1;
SET vexec.mode = force;
SET vexec.batch_varlena_layout = offsets;
SET max_parallel_workers_per_gather = 0;
DO $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT id FROM categories WHERE category LIKE ''cat1%''' INTO p;
  IF p::text NOT LIKE '%Batches With Dictionaries%' THEN RAISE EXCEPTION 'expected physical dictionary'; END IF;
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT category,count(*) FROM categories GROUP BY category' INTO p;
  IF p::text NOT LIKE '%Batches Keyed by Columns%'
     OR NOT jsonb_path_exists(p::jsonb, '$.**."Dictionary Group Cache Hits" ? (@ > 1000)')
     OR NOT jsonb_path_exists(p::jsonb, '$.**."Dictionary Group Probes" ? (@ >= 6 && @ <= 24)')
  THEN RAISE EXCEPTION 'expected group reuse within each dictionary'; END IF;
  IF EXISTS (WITH got AS (SELECT category,count(*),sum(id) FROM categories GROUP BY 1)
    (TABLE got EXCEPT ALL TABLE category_ref) UNION ALL (TABLE category_ref EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'dictionary groups differ'; END IF;
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT id FROM categories WHERE url LIKE ''url/00005%''' INTO p;
  IF p::text LIKE '%Batches With Dictionaries%' THEN RAISE EXCEPTION 'plain pages became dictionary batches'; END IF;
END $$;
-- Reordered dictionaries in different row groups must join by value.
SET enable_nestloop = off;
SET enable_mergejoin = off;
CREATE TEMP TABLE cat_dim AS SELECT category, n FROM category_ref;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT c.id,d.n FROM categories c JOIN cat_dim d USING(category)' INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Dictionary Join Values Hashed" ? (@ >= 5 && @ <= 20)')
  THEN RAISE EXCEPTION 'expected dictionary join hashing'; END IF;
  IF EXISTS (WITH got AS (SELECT c.category,count(*) AS n,sum(c.id) AS ids
        FROM categories c JOIN cat_dim d USING(category) GROUP BY 1),
      wanted AS (SELECT * FROM category_ref WHERE category IS NOT NULL)
    (TABLE got EXCEPT ALL TABLE wanted) UNION ALL (TABLE wanted EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'dictionary join differs'; END IF;
END $$;
-- A unique build, including a probe code absent from it and NULL probe rows.
DELETE FROM cat_dim WHERE category = 'cat3';
CREATE UNIQUE INDEX ON cat_dim (category);
ANALYZE cat_dim;
DO $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) SELECT c.id,d.n FROM categories c JOIN cat_dim d USING(category)' INTO p;
  IF NOT jsonb_path_exists(p, '$.**."Dictionary Join Probes" ? (@ >= 5 && @ <= 20)')
  THEN RAISE EXCEPTION 'expected at most one probe per code and dictionary'; END IF;
  IF EXISTS (WITH got AS (SELECT c.category, count(*) AS n, sum(c.id) AS ids, min(d.n) AS payload
        FROM categories c JOIN cat_dim d USING(category) GROUP BY 1),
      wanted AS (SELECT category, n, ids, n AS payload FROM category_ref WHERE category <> 'cat3')
    (TABLE got EXCEPT ALL TABLE wanted) UNION ALL (TABLE wanted EXCEPT ALL TABLE got))
  THEN RAISE EXCEPTION 'cached dictionary matches differ'; END IF;
END $$;
RESET enable_mergejoin;
RESET enable_nestloop;
RESET vexec.batch_varlena_layout;
DROP TABLE categories;
-- Numeric dictionary and plain pages. Check row alignment, NULLs and both layouts.
SELECT :'data' || '/numbers-*.parquet' AS numbers \gset
CREATE TABLE arrow_numbers (id bigint, measure float8, part bigint)
  USING vexec_parquet WITH (location=:'numbers');
SET max_parallel_workers_per_gather=0;
SET vexec.mode=force;
DO $$
DECLARE fmt text;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    IF EXISTS (SELECT part FROM arrow_numbers GROUP BY part
               HAVING count(*)<>131101 OR count(*) FILTER (WHERE measure IS DISTINCT FROM
                 CASE WHEN id>=8192 AND id%17<>0 THEN (id%353-200)*0.25::float8 END)<>0)
       OR (SELECT count(DISTINCT part) FROM arrow_numbers)<>3
    THEN RAISE EXCEPTION 'misaligned doubles for %',fmt; END IF;
  END LOOP;
END $$;
RESET max_parallel_workers_per_gather;
RESET vexec.mode;
DROP TABLE arrow_numbers;

-- Nanoseconds on both sides of 1970, including int64 endpoints and NULLs.
-- The metadata shortcut for max() must round just like a scan.
SELECT :'data' || '/spans.parquet' AS spans_file \gset
CREATE TABLE spans_ns (seq integer, start_time timestamptz, end_time timestamp, clock_time time,
  span_type smallint, code integer, database_oid bigint,
  span_id bytea, parent_span_id bytea)
  USING vexec_parquet WITH (location=:'spans_file');
SET vexec.mode = off;
CREATE TEMP TABLE spans_ref AS TABLE spans_ns;
SET vexec.mode = force;
DO $$
DECLARE fmt text; differs boolean;
BEGIN
  SET LOCAL max_parallel_workers_per_gather = 0;
  SET LOCAL vexec.batch_rows = 1024;
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE $q$
      SELECT EXISTS ((TABLE spans_ns EXCEPT ALL TABLE spans_ref)
                     UNION ALL (TABLE spans_ref EXCEPT ALL TABLE spans_ns))
        OR (SELECT ROW(min(start_time),max(start_time),max(end_time),max(clock_time)) FROM spans_ns)
            IS DISTINCT FROM
           (SELECT ROW(min(start_time),max(start_time),max(end_time),max(clock_time)) FROM spans_ref)
        OR (SELECT sum(octet_length(parent_span_id)) FROM spans_ns)
            IS DISTINCT FROM (SELECT sum(octet_length(parent_span_id)) FROM spans_ref)
    $q$ INTO differs;
    IF differs THEN RAISE EXCEPTION 'span columns differ for %',fmt; END IF;
  END LOOP;
END $$;
-- Physical width and null counts give exact length sums. Scan the other
-- files, including a variable column whose extrema are both eight bytes.
SELECT :'data' || '/byte-width-*.parquet' AS widths,
       :'data' || '/byte-width-1.parquet' AS empty_ids \gset
CREATE TABLE byte_widths (id bytea) USING vexec_parquet WITH (location=:'widths');
CREATE TABLE empty_ids (id bytea) USING vexec_parquet WITH (location=:'empty_ids');
CREATE TABLE required_ids (id bytea NOT NULL) USING vexec_parquet WITH (location=:'empty_ids');
DO $$
DECLARE fmt text; p jsonb; q text; a bigint; b bigint; n bigint;
BEGIN
  SET LOCAL max_parallel_workers_per_gather = 0;
  q := 'SELECT sum(length(id)),sum(octet_length(id)),count(*) FROM byte_widths';
  FOREACH fmt IN ARRAY ARRAY['arrow','postgres'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE q INTO a,b,n;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) ' || q INTO p;
    IF ROW(a,b,n) IS DISTINCT FROM ROW(67::bigint,67::bigint,16::bigint)
       OR NOT jsonb_path_exists(p, '$.**."Rows From Statistics" ? (@ == 8)')
    THEN RAISE EXCEPTION 'mixed binary length sums % % % %',a,b,n,p; END IF;
    IF (SELECT sum(length(id)) FROM empty_ids) IS NOT NULL
       OR (SELECT sum(length(id)) FROM byte_widths WHERE length(id) < 8) IS DISTINCT FROM 3::bigint
       OR (SELECT sum(length(id)) FILTER (WHERE length(id) = 16) FROM byte_widths) IS DISTINCT FROM 32::bigint
    THEN RAISE EXCEPTION 'unexpected null or filtered sum for %',fmt; END IF;
    BEGIN
      PERFORM sum(length(id)) FROM required_ids;
      RAISE EXCEPTION 'missing NOT NULL error';
    EXCEPTION WHEN not_null_violation THEN NULL;
    END;
  END LOOP;
  SET LOCAL vexec.aggregate_statistics = off;
  EXECUTE q INTO a,b,n;
  IF a IS DISTINCT FROM 67::bigint OR b IS DISTINCT FROM 67::bigint
  THEN RAISE EXCEPTION 'binary scan differs'; END IF;
END $$;
-- Eight-byte comparisons in both operand orders, with NULLs, sparse
-- selections, a short last bitmap word and variable-length values.
DO $$
DECLARE fmt text; differs boolean;
BEGIN
  SET LOCAL max_parallel_workers_per_gather = 0;
  SET LOCAL vexec.batch_rows = 1024;
  FOREACH fmt IN ARRAY ARRAY['arrow','postgres'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    EXECUTE $q$
      WITH cmp AS (
        SELECT seq, span_id = decode('0000000000003038','hex') AS eq,
               decode('4000000000000000','hex') <> parent_span_id AS ne
        FROM spans_ns WHERE seq % 3 <> 1
      ), ref AS (
        SELECT seq, span_id = decode('0000000000003038','hex') AS eq,
               decode('4000000000000000','hex') <> parent_span_id AS ne
        FROM spans_ref WHERE seq % 3 <> 1
      )
      SELECT EXISTS ((TABLE cmp EXCEPT ALL TABLE ref) UNION ALL (TABLE ref EXCEPT ALL TABLE cmp))
    $q$ INTO differs;
    IF differs OR (SELECT count(*) FROM byte_widths WHERE id = '12345678'::bytea) <> 2
       OR (SELECT count(*) FROM byte_widths WHERE '12345678'::bytea <> id) <> 5
    THEN RAISE EXCEPTION 'binary comparisons differ for %',fmt; END IF;
  END LOOP;
END $$;
DROP TABLE byte_widths,empty_ids,required_ids;
-- A constant read from a footer is also the real projected value.
SELECT :'data' || '/constant-key-*.parquet' AS constant_files \gset
CREATE TABLE constant_keys (k bigint) USING vexec_parquet WITH (location=:'constant_files');
SELECT :'data' || '/one-value.parquet' AS single_key_file \gset
CREATE TABLE single_key (s smallint) USING vexec_parquet WITH (location=:'single_key_file');
DO $$
DECLARE fmt text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather = 0;
  SET LOCAL enable_sort = off;
  SET LOCAL vexec.batch_rows = 1024;
  FOREACH fmt IN ARRAY ARRAY['arrow','postgres'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT k,count(*) FROM constant_keys GROUP BY k',
      'SELECT k,count(*),sum(k) FROM constant_keys GROUP BY k',
      'SELECT k,count(*) FROM constant_keys WHERE k BETWEEN 1 AND 23 GROUP BY k',
      'SELECT k,k+1 AS next_key FROM constant_keys WHERE k IS NULL OR k > 2'
    ] LOOP
      SET LOCAL vexec.mode = off;
      EXECUTE 'CREATE TEMP TABLE key_ref AS ' || q;
      SET LOCAL vexec.mode = force;
      EXECUTE 'CREATE TEMP TABLE key_got AS ' || q;
      SET LOCAL vexec.mode = off;
      IF EXISTS ((TABLE key_ref EXCEPT ALL TABLE key_got) UNION ALL (TABLE key_got EXCEPT ALL TABLE key_ref))
      THEN RAISE EXCEPTION 'constant key mismatch for % in %',q,fmt; END IF;
      DROP TABLE key_ref,key_got;
    END LOOP;
  END LOOP;
  SET LOCAL vexec.mode = force;
  -- With pruning disabled the flat smallint batches use the histogram.
  q := 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) SELECT s,count(*) FROM single_key GROUP BY s';
  EXECUTE q INTO p;
  IF p::text NOT LIKE '%Batches of One Key%' OR p::text LIKE '%Count Histogram Rows%'
  THEN RAISE EXCEPTION 'missing constant groups %',p; END IF;
  SET LOCAL vexec_parquet.enable_pruning = off;
  EXECUTE q INTO p;
  IF p::text NOT LIKE '%Count Histogram Rows%' THEN RAISE EXCEPTION 'missing flat groups %',p; END IF;
END $$;
DROP TABLE constant_keys,single_key;
-- A later step can keep a small dictionary. Codes restart at each row group.
SELECT :'data' || '/late-keys.parquet' AS late_file \gset
CREATE TABLE late_keys (id int, label text, val float8) USING vexec_parquet WITH (location=:'late_file');
DO $$
DECLARE p jsonb; q text; layout text;
BEGIN
  SET LOCAL max_parallel_workers_per_gather = 0;
  SET LOCAL vexec.batch_rows = 1024;
  SET LOCAL vexec.batch_format = arrow;
  SET LOCAL enable_sort = off;
  q := 'SELECT label,count(*),sum(val),count(val) FILTER (WHERE val>0.25) AS hi
        FROM late_keys WHERE id%5<>0 GROUP BY label';
  SET LOCAL vexec.mode = off;
  EXECUTE 'CREATE TEMP TABLE late_ref AS ' || q;
  FOREACH layout IN ARRAY ARRAY['view','offsets'] LOOP
    PERFORM set_config('vexec.batch_varlena_layout',layout,true);
    SET LOCAL vexec.mode = force;
    SET LOCAL vexec.batch_dictionary = on;
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) ' || q INTO p;
    IF p::text NOT LIKE '%Batches With Dictionaries%' OR p::text NOT LIKE '%Batches Keyed by Columns%'
       OR p::text NOT LIKE '%Columns by Step%'
    THEN RAISE EXCEPTION 'missing late dictionary groups for % %',layout,p; END IF;
    EXECUTE 'CREATE TEMP TABLE late_got AS ' || q;
    SET LOCAL vexec.batch_dictionary = off;
    EXECUTE 'CREATE TEMP TABLE late_flat AS ' || q;
    SET LOCAL vexec.mode = off;
    IF EXISTS ((TABLE late_ref EXCEPT ALL TABLE late_got) UNION ALL (TABLE late_got EXCEPT ALL TABLE late_ref)
        UNION ALL (TABLE late_ref EXCEPT ALL TABLE late_flat) UNION ALL (TABLE late_flat EXCEPT ALL TABLE late_ref))
    THEN RAISE EXCEPTION 'late dictionary mismatch for %',layout; END IF;
    DROP TABLE late_got,late_flat;
  END LOOP;
  DROP TABLE late_ref;
END $$;
DROP TABLE late_keys;
-- A late key in an empty slot and keys beyond the current array range
-- must retry the batch without duplicating the counts accumulated so far.
SELECT :'data' || '/key-groups.parquet' AS keys_file \gset
CREATE TABLE key_groups (i integer, k smallint, label text) USING vexec_parquet WITH (location=:'keys_file');
DO $$
DECLARE fmt text; q text; p jsonb;
BEGIN
  SET LOCAL max_parallel_workers_per_gather = 0;
  SET LOCAL enable_sort = off;
  SET LOCAL vexec.batch_rows = 1024;
  FOREACH fmt IN ARRAY ARRAY['arrow','postgres'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    FOREACH q IN ARRAY ARRAY[
      'SELECT label,count(*),sum(i::float8) FROM key_groups WHERE i % 5 <> 0 GROUP BY label',
      'SELECT label,count(*) FROM key_groups GROUP BY label',
      'SELECT k,count(*) FROM key_groups GROUP BY k',
      'SELECT k,count(*) FROM key_groups WHERE i % 3 <> 0 GROUP BY k',
      'SELECT k,count(*) FILTER (WHERE i % 3 <> 0) FROM key_groups GROUP BY k'
    ] LOOP
      SET LOCAL vexec.mode = off;
      EXECUTE 'CREATE TEMP TABLE key_ref AS ' || q;
      SET LOCAL vexec.mode = force;
      EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,FORMAT JSON) ' || q INTO p;
      IF q LIKE 'SELECT k,count(*) FROM key_groups GROUP%' AND fmt = 'arrow'
         AND p::text NOT LIKE '%Count Histogram Rows%'
      THEN RAISE EXCEPTION 'missing count histogram %',p; END IF;
      IF q LIKE 'SELECT label,count(*),sum%' AND fmt = 'arrow'
         AND p::text NOT LIKE '%Batches Keyed by Columns%'
      THEN RAISE EXCEPTION 'missing text group reuse %',p; END IF;
      EXECUTE 'CREATE TEMP TABLE key_got AS ' || q;
      SET LOCAL vexec.mode = off;
      IF EXISTS ((TABLE key_ref EXCEPT ALL TABLE key_got) UNION ALL (TABLE key_got EXCEPT ALL TABLE key_ref))
      THEN RAISE EXCEPTION 'group counts differ for % %',fmt,q; END IF;
      DROP TABLE key_ref,key_got;
    END LOOP;
  END LOOP;
END $$;
DROP TABLE key_groups;
DROP TABLE spans_ns, spans_ref;
RESET vexec.mode;

-- A fresh backend projects scalar fields on opposite sides of nested
-- groups. Asking for the list itself must still use the complete schema.
CREATE TABLE span_attrs (seq integer, tags text[], span_type smallint)
  USING vexec_parquet WITH (location=:'spans_file');
\c
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
DO $$
BEGIN
  PERFORM * FROM vexec_parquet.scan_stats(true);
  IF (SELECT count(*) FROM span_attrs WHERE span_type IS DISTINCT FROM
      CASE WHEN seq % 7 <> 3 THEN seq % 256 END) <> 0
     OR (SELECT footers_projected FROM vexec_parquet.scan_stats()) = 0
  THEN RAISE EXCEPTION 'expected projected scalar columns'; END IF;
  PERFORM * FROM vexec_parquet.scan_stats(true);
  IF (SELECT count(*) FROM span_attrs WHERE tags IS DISTINCT FROM ARRAY[seq::text]) <> 0
     OR (SELECT footers_projected FROM vexec_parquet.scan_stats()) <> 0
  THEN RAISE EXCEPTION 'expected full schema for lists'; END IF;
END $$;
DROP TABLE span_attrs;
RESET max_parallel_workers_per_gather;
RESET vexec.mode;

-- Full timestamp groups can be counted, even around a negative fractional
-- microsecond. The group containing a NULL still needs the scan.
SELECT :'data' || '/windows.parquet' AS windows_file \gset
CREATE TABLE time_groups (seq integer, started timestamptz, finished timestamp)
  USING vexec_parquet WITH (location=:'windows_file');
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
DO $$
DECLARE p jsonb; n bigint;
BEGIN
  EXECUTE $q$EXPLAIN (ANALYZE, FORMAT JSON) SELECT count(*) FROM time_groups
    WHERE started >= timestamptz '1969-12-31 23:59:59.999998+00'$q$ INTO p;
  SELECT count(*) INTO n FROM time_groups WHERE started >= timestamptz '1969-12-31 23:59:59.999998+00';
  IF n <> 15 OR NOT jsonb_path_exists(p, '$.**."Rows From Statistics" ? (@ == 12)')
  THEN RAISE EXCEPTION 'unexpected timestamp group count % %',n,p; END IF;
  EXECUTE $q$EXPLAIN (ANALYZE, FORMAT JSON) SELECT count(*) FROM time_groups
    WHERE timestamp '1970-01-01' >= finished$q$ INTO p;
  IF (SELECT count(*) FROM time_groups WHERE timestamp '1970-01-01' >= finished) <> 10
     OR NOT jsonb_path_exists(p, '$.**."Rows From Statistics" ? (@ == 8)')
  THEN RAISE EXCEPTION 'unexpected upper bound %',p; END IF;
END $$;
-- Both timestamps and the integer must qualify. Only one group is covered.
DO $$
DECLARE p jsonb; n bigint; q text;
BEGIN
  q := $q$SELECT count(*) FROM time_groups WHERE started >= timestamptz '1969-12-31 23:59:59.999998+00'
    AND finished < timestamp '1970-01-01 00:00:00.000009' AND seq >= 8$q$;
  EXECUTE q INTO n;
  EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) ' || q INTO p;
  IF n <> 9 OR NOT jsonb_path_exists(p, '$.**."Rows From Statistics" ? (@ == 4)')
  THEN RAISE EXCEPTION 'unexpected window count % %',n,p; END IF;
  SET LOCAL vexec.enable_count_under_quals = off;
  EXECUTE 'EXPLAIN (ANALYZE, FORMAT JSON) ' || q INTO p;
  IF jsonb_path_exists(p, '$.**."Rows From Statistics"')
  THEN RAISE EXCEPTION 'count shortcut disabled %',p; END IF;
END $$;
-- A parameter excluded from the pruning list still restricts the count.
SET plan_cache_mode = force_generic_plan;
PREPARE window_limit(int) AS SELECT count(*) FROM time_groups
  WHERE started >= timestamptz '1969-12-31 23:59:59.999998+00' AND seq < $1;
DO $$
DECLARE n bigint;
BEGIN
  EXECUTE 'EXECUTE window_limit(10)' INTO n;
  IF n <> 2 THEN RAISE EXCEPTION 'missed parameter %',n; END IF;
  EXECUTE 'EXECUTE window_limit(15)' INTO n;
  IF n <> 6 THEN RAISE EXCEPTION 'missed new parameter %',n; END IF;
END $$;
DEALLOCATE window_limit;
RESET plan_cache_mode;
-- A filter-only timestamp can skip its first step on a fully covered
-- group. A second bound, a NULL or a projected timestamp still matters.
DO $$
DECLARE fmt text; p jsonb; n bigint; q text;
BEGIN
  FOREACH fmt IN ARRAY ARRAY['postgres','arrow'] LOOP
    PERFORM set_config('vexec.batch_format',fmt,true);
    q := $q$ FROM time_groups WHERE started >= timestamptz '1969-12-31 23:59:59.999998+00'
      AND started < timestamptz '1970-01-01 00:00:00.000008+00'$q$;
    EXECUTE 'SELECT sum(seq)' || q INTO n;
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT sum(seq)' || q INTO p;
    IF n <> 111 OR NOT jsonb_path_exists(p, '$.**."Filter Batches From Statistics" ? (@ == 1)')
    THEN RAISE EXCEPTION 'unexpected timestamp projection % % %',fmt,n,p; END IF;
    EXECUTE 'SELECT count(DISTINCT started) + sum(seq)' || q INTO n;
    IF n <> 120 THEN RAISE EXCEPTION 'lost projected timestamps % %',fmt,n; END IF;
    EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON) SELECT max(started), sum(seq)' || q INTO p;
    IF jsonb_path_exists(p, '$.**."Filter Batches From Statistics"')
    THEN RAISE EXCEPTION 'projected timestamp was skipped %',p; END IF;
  END LOOP;
END $$;
DROP TABLE time_groups;
RESET max_parallel_workers_per_gather;
RESET vexec.mode;
