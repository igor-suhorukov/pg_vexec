-- SPDX-License-Identifier: Apache-2.0
-- psql -X -d osmworld -v input=/server/input/ways/32767.tsv -f way_load_bench.sql
\set ON_ERROR_STOP on
\if :{?ways}
\else
  \set ways ways
\endif
\if :{?cells}
\else
  \set cells h3_3_bounds_complex
\endif
\if :{?way_columns}
\else
  \set way_columns h3_3,h3_8,id,closed,building,highway,scale,centre,bbox,linestring,points,h3_8_regions,h3_3_multi_regions,tags
\endif
BEGIN ISOLATION LEVEL READ COMMITTED;
SELECT 'vexec_way_load_' || pg_backend_pid() AS bench_schema \gset
-- Capture qualified source names before setting the scratch schema.
SELECT format('%I.%I',n.nspname,c.relname) AS template
FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE c.oid=:'ways'::regclass \gset
SELECT format('%I.%I',n.nspname,c.relname) AS boundaries
FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace WHERE c.oid=:'cells'::regclass \gset
SELECT string_agg(format('%I',trim(col)),',' ORDER BY i) AS copy_cols
FROM unnest(string_to_array(:'way_columns',',')) WITH ORDINALITY AS t(col,i) \gset
SELECT string_agg(CASE WHEN attname='h3_3_multi_regions' THEN 'h.h3_3_multi_regions'
                       ELSE format('w.%I',attname) END,',' ORDER BY attnum) AS projection
FROM pg_attribute WHERE attrelid=:'ways'::regclass AND attnum>0 AND NOT attisdropped \gset
SELECT count(*) = 2 AS versioned FROM pg_attribute
WHERE attrelid=:'ways'::regclass AND attname IN ('version','geom_hash') AND attnum>0 AND NOT attisdropped \gset
CREATE SCHEMA :"bench_schema";
SELECT set_config('search_path',format('%I,',:'bench_schema') || current_setting('search_path'),true);
SELECT current_setting('max_parallel_workers_per_gather') AS parallel_workers,
       current_setting('jit') AS jit, current_setting('work_mem') AS work_mem,
       current_setting('vexec_parquet.write_nested',true) AS write_nested;
\set execution off
\set storage heap
\set reference true
\ir way_load_trial.sql
\set reference false
\set execution auto
\ir way_load_trial.sql
\set storage vexec_parquet
\ir way_load_trial.sql
\set execution off
\ir way_load_trial.sql
ROLLBACK;
