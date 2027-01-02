-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
-- The same keys recur in several row groups. Neither dictionary indices
-- nor the relative ordering of tied counts are part of the contract.
CREATE TABLE events_source (label text, sequence_no int, bucket int, nullable bigint) USING vexec_parquet
  WITH (row_group_rows=1024);
INSERT INTO events_source
  SELECT CASE WHEN i%7=0 THEN NULL WHEN i%5=0 THEN '' WHEN i%3=0 THEN 'café' ELSE 'news' END, i, i%13, CASE WHEN i<>4096 THEN i END
  FROM generate_series(1,4096) i;
SELECT min(path) AS source FROM vexec_parquet.files('events_source') \gset
CREATE TABLE events (label text, sequence_no int, bucket int, nullable bigint) USING vexec_parquet WITH (location=:'source');
SET vexec.mode=auto;
SELECT vexec_parquet.prepare_codes('events','label');
CREATE FUNCTION pg_temp.uses_projection(q text) RETURNS bool LANGUAGE plpgsql AS $$
DECLARE p json;
BEGIN
  EXECUTE 'EXPLAIN (FORMAT JSON, ANALYZE, TIMING OFF) ' || q INTO p;
  RETURN coalesce((p->0->'Plan'->>'Projection Active')::boolean,false);
END $$;
SELECT pg_temp.uses_projection('SELECT label,count(*) FROM events GROUP BY label ORDER BY 2 DESC LIMIT 5');
SELECT pg_temp.uses_projection('SELECT count(DISTINCT label) FROM events');
SELECT count(DISTINCT label) FROM events;
PREPARE report AS SELECT label IS NULL AS missing,label,count(*) FROM events GROUP BY label ORDER BY 3 DESC LIMIT 5;
EXECUTE report;
PREPARE top_labels AS SELECT label,count(*) FROM events GROUP BY label ORDER BY 2 DESC LIMIT 5;
EXECUTE top_labels;
SELECT pg_temp.uses_projection('SELECT label,count(*) FROM events WHERE sequence_no<100 GROUP BY label ORDER BY 2 DESC LIMIT 5');
SELECT pg_temp.uses_projection('SELECT label,count(*) FROM events GROUP BY label ORDER BY 2 DESC,label LIMIT 5');
SELECT pg_temp.uses_projection('SELECT label,count(*) FROM events GROUP BY label ORDER BY 2 DESC FETCH FIRST 2 ROWS WITH TIES');
SELECT vexec_parquet.clear_projection();
SELECT pg_temp.uses_projection('EXECUTE top_labels');
EXECUTE top_labels;
SELECT vexec_parquet.prepare_like('events','label','%é');
SELECT pg_temp.uses_projection($q$SELECT count(*) FROM events WHERE label LIKE '%é'$q$);
SELECT count(*) FROM events WHERE label LIKE '%é';
SELECT pg_temp.uses_projection($q$SELECT count(*) FROM events WHERE label LIKE '%e'$q$);
SELECT pg_temp.uses_projection($q$SELECT count(*) FROM events WHERE label LIKE '%é' AND sequence_no > 10$q$);
SELECT vexec_parquet.prepare_lengths('events','label');
SELECT pg_temp.uses_projection('SELECT avg(length(label)) FROM events');
SELECT avg(length(label)) FROM events;
SELECT sum(length(label)) FROM events;
SELECT pg_temp.uses_projection('SELECT sum(DISTINCT length(label)) FROM events');
-- Check the entire column before allowing LIMIT to move below GROUP BY.
SELECT vexec_parquet.verify_unique('events','sequence_no');
SELECT pg_temp.uses_projection($q$SELECT sequence_no,count(*),avg(sequence_no)
  FROM events WHERE label <> '' GROUP BY sequence_no ORDER BY 2 DESC LIMIT 5$q$);
SELECT pg_temp.uses_projection($q$SELECT sequence_no,count(*) FROM events
  GROUP BY sequence_no ORDER BY 2 DESC,1 LIMIT 5$q$);
SELECT pg_temp.uses_projection($q$SELECT sequence_no,count(*) FROM events
  GROUP BY sequence_no ORDER BY 2 DESC LIMIT 5 OFFSET 2$q$);
SELECT pg_temp.uses_projection($q$SELECT sequence_no,count(*) FROM events
  GROUP BY sequence_no ORDER BY 2 DESC FETCH FIRST 5 ROWS WITH TIES$q$);
SELECT vexec_parquet.verify_unique('events','bucket');
SELECT vexec_parquet.verify_unique('events','nullable');
DEALLOCATE ALL;
DROP TABLE events, events_source;

-- Two files. One constant year, one mixed group with a sparse exception.
SET vexec.mode = force;
SET max_parallel_workers_per_gather = 0;
CREATE TABLE year_source (id int, ts timestamp, k bigint) USING vexec_parquet WITH (row_group_rows=65536);
INSERT INTO year_source SELECT i, timestamp '2024-02-01' + i * interval '1 second', i%3 FROM generate_series(1,65536) i;
INSERT INTO year_source SELECT i, CASE WHEN i=65535 THEN timestamp '0001-12-31 BC' ELSE timestamp '2025-07-01' END, i%5 FROM generate_series(1,65536) i;
SELECT regexp_replace(min(path), '/[^/]+$', '') AS year_dir FROM vexec_parquet.files('year_source') \gset
CREATE TABLE year_data (id int, ts timestamp, k bigint) USING vexec_parquet WITH (location=:'year_dir');
CREATE FUNCTION pg_temp.year_stats(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE p jsonb;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, VERBOSE, FORMAT JSON, TIMING OFF) ' || q INTO p;
  RETURN concat_ws('/', jsonb_path_query_first(p, '$.**."Year Groups From Statistics"'),
                        jsonb_path_query_first(p, '$.**."Year Groups Built"'),
                        jsonb_path_query_first(p, '$.**."Year Groups Reused"'));
END $$;
SELECT pg_temp.year_stats($q$SELECT date_part('year',ts), count(*) FROM year_data GROUP BY 1$q$);
SET vexec.batch_format = arrow;
SELECT pg_temp.year_stats($q$SELECT date_part('year',ts), k, count(*) FROM year_data GROUP BY 1,2$q$);
SELECT date_part('year',ts), count(*), sum(k) FROM year_data GROUP BY 1 ORDER BY 1;
SELECT pg_temp.year_stats($q$SELECT date_part('year',ts), ts FROM year_data$q$) = '' AS raw_timestamp;
SELECT pg_temp.year_stats($q$SELECT date_part('year',ts), date_part('month',ts) FROM year_data$q$) = '' AS other_field;
SET vexec_parquet.enable_year_cache = off;
SELECT pg_temp.year_stats($q$SELECT date_part('year',ts), count(*) FROM year_data GROUP BY 1$q$);
RESET vexec_parquet.enable_year_cache;
DROP TABLE year_data, year_source;
