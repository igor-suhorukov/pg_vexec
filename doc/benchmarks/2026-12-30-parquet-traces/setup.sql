-- SPDX-License-Identifier: Apache-2.0
-- Run on both servers in a scratch database.
\set ON_ERROR_STOP on
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION IF NOT EXISTS vexec_parquet;
CREATE TABLE trace_spans (
  span_type smallint, name text, span_id bytea, parent_span_id bytea, trace_id uuid,
  start_time timestamptz, end_time timestamptz, application_name text,
  database_oid bigint, query_id bigint, node_type text, ntuples double precision
) USING vexec_parquet WITH (location = :'traces');
SET vexec.mode = auto;
SET vexec.batch_format = arrow;
SET max_parallel_workers_per_gather = 0;
SELECT count(*), min(start_time), max(start_time) FROM trace_spans;
SELECT span_type, count(*) FROM trace_spans GROUP BY 1 ORDER BY 1;
