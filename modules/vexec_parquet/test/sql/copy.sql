-- SPDX-License-Identifier: Apache-2.0
\pset format unaligned
-- The server preloads the library in every database. Only this extension
-- enables the two formats. Native COPY must continue to pass through.
CREATE TEMP TABLE cp_source (id int, v text, amount numeric(10,2), stamp timestamp,
                           doubled int GENERATED ALWAYS AS (id * 2) STORED);
-- Give another utility hook the whole distributed command, even when the
-- format precedes the marker. With core alone that format is unknown.
\set VERBOSITY terse
COPY cp_source FROM '/dev/null' WITH (FORMAT parquet, DISTRIBUTED true);
COPY cp_source FROM '/dev/null' WITH (DISTRIBUTED true, FORMAT iceberg);
\set VERBOSITY default
INSERT INTO cp_source SELECT i, CASE WHEN i%5 <> 0 THEN 'v'||i END, i*.01,
  timestamp '2020-01-01 10:00:00.7' FROM generate_series(1,3000) i;
COPY (SELECT id,v FROM cp_source WHERE id<=2 ORDER BY id) TO STDOUT (FORMAT csv);
SELECT current_setting('data_directory') || '/copy-' || pg_backend_pid() AS root \gset
SELECT :'root' || '.parquet' AS pq, :'root' || '-parts' AS parts,
       'file://' || :'root' || '-ice' AS ice, :'root' || '-empty' AS empty \gset
SET vexec_parquet.buffer_rows = 1024;

-- Multiple buffer flushes produce a single file. Dropped and generated
-- attributes stay out of COPY and projection uses file column names.
COPY cp_source TO :'pq' WITH (FORMAT parquet, compression 'zstd:3', row_group_rows 512,
    page_size '16kB', dictionary on, bloom_filter 'id');
SELECT name FROM vexec_parquet.file_schema(:'pq') ORDER BY field_id;
SELECT count(*), sum(rows), max(rows) FROM vexec_parquet.file_row_groups(:'pq');
CREATE TEMP TABLE cp_target (id int PRIMARY KEY, gone text, v text, stamp timestamp(0),
    note text DEFAULT 'ok', doubled int GENERATED ALWAYS AS (id * 2) STORED);
ALTER TABLE cp_target DROP COLUMN gone;
COPY cp_target (v, stamp, id) FROM :'pq' (FORMAT parquet) WHERE id <= 5;
TABLE cp_target ORDER BY id;
COPY cp_target (id) FROM :'pq' (FORMAT parquet) WHERE id <= 5;
SELECT count(*) FROM cp_target;

CREATE TEMP TABLE cp_external (id int, amount numeric(10,2)) USING vexec_parquet WITH (location = :'pq');
COPY cp_external TO :'parts' WITH (FORMAT parquet, compression gzip, compression_level 4,
    row_group_size '4kB', target_file_size '16kB', dictionary off);
CREATE TEMP TABLE cp_parts (id int, amount numeric(10,2)) USING vexec_parquet;
COPY cp_parts FROM :'parts' (FORMAT parquet);
SELECT count(*), sum(id), sum(amount) FROM cp_parts;
COPY (SELECT id FROM cp_source WHERE false) TO :'empty' (FORMAT parquet, compression none);
COPY cp_parts (id) FROM :'empty' (FORMAT parquet);
SELECT count(*) FROM cp_parts;

-- Iceberg data and metadata are portable without a registered relation.
COPY (SELECT id, v, amount FROM cp_source) TO :'ice' (FORMAT iceberg, compression snappy,
    partition_by 'bucket(3, id)', bloom_filter 'id', target_file_size '16kB');
CREATE TEMP TABLE cp_ice (id int, v text, amount numeric(10,2));
COPY cp_ice FROM :'ice' (FORMAT iceberg, iceberg_ref 'main');
SELECT count(*), sum(id), count(v), sum(amount) FROM cp_ice;
TRUNCATE cp_ice;
SELECT :'ice' || '/metadata/v1.metadata.json' AS meta \gset
SELECT pg_read_file(substr(:'meta', 8))::jsonb ->> 'current-snapshot-id' AS snapshot \gset
COPY cp_ice FROM :'meta' (FORMAT iceberg, snapshot_id :'snapshot') WHERE id < 3;
TABLE cp_ice ORDER BY id;
COPY cp_source TO :'ice' (FORMAT iceberg);

-- Client COPY uses binary messages and needs no server file privileges.
\set stream_file `mktemp`
\setenv VPQ_COPY_STREAM :stream_file
SET ROLE regress_vpq_user;
CREATE TEMP TABLE cp_client (id int, v text);
\copy (SELECT i AS id, repeat(md5(i::text), 3) AS v FROM generate_series(1,3000) i) TO PROGRAM 'cat > "$VPQ_COPY_STREAM"' (FORMAT parquet, compression lz4)
\copy cp_client FROM PROGRAM 'cat "$VPQ_COPY_STREAM"' (FORMAT parquet)
SELECT count(*), sum(id), bool_and(v = repeat(md5(id::text), 3)) FROM cp_client;
COPY cp_client TO :'pq' (FORMAT parquet);
COPY cp_client FROM :'pq' (FORMAT parquet);
COPY cp_client FROM :'ice' (FORMAT iceberg);
RESET ROLE;
\! rm -f -- "$VPQ_COPY_STREAM"

-- Reject incompatible or redundant options before opening a file.
COPY cp_ice FROM :'ice' (FORMAT iceberg, snapshot_id 1, iceberg_ref 'main');
COPY cp_source TO STDOUT (FORMAT iceberg);
COPY cp_source TO PROGRAM 'false' (FORMAT parquet);
COPY cp_source TO :'pq' (FORMAT parquet, compression 'snappy:2');
COPY cp_source TO :'pq' (FORMAT parquet, compression 'zstd:4', compression_level 2);
COPY cp_source TO :'pq' (FORMAT parquet, row_group_rows 0);
COPY cp_source TO :'pq' (FORMAT parquet, bloom_filter 'missing');
COPY cp_source FROM :'pq' (FORMAT parquet, compression snappy);
COPY cp_source TO :'pq' (FORMAT parquet, header);
COPY cp_source TO :'pq' (FORMAT parquet, FORMAT csv);
COPY (SELECT 1 AS a, 2 AS a) TO :'pq' (FORMAT parquet);
-- A failed query must not replace a previous file with a partial export.
COPY (SELECT i, 1/(i-1500) AS v FROM generate_series(1,2000) i) TO :'pq' (FORMAT parquet);
SELECT sum(rows) FROM vexec_parquet.file_row_groups(:'pq');
