-- SPDX-License-Identifier: Apache-2.0
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL work_mem='64kB';
SET LOCAL vexec_matview.enabled=off;
CREATE EXTENSION IF NOT EXISTS file_fdw;
CREATE SERVER delta_server FOREIGN DATA WRAPPER file_fdw;
SELECT current_setting('data_directory')||'/delta-'||pg_backend_pid() AS fn \gset
CREATE TEMP TABLE source_rows AS
SELECT 'key-'||i AS k, i::text::int v, md5(i::text)::uuid u,
       timestamp '2020-01-01' + i * interval '1 second' AS ts
FROM generate_series(1,2000) i;
INSERT INTO source_rows VALUES ('same',42,NULL,NULL), ('same',42,NULL,NULL), (NULL,NULL,NULL,NULL);
COPY source_rows TO :'fn';
CREATE FOREIGN TABLE delta_source(k text,v integer,u uuid,ts timestamp)
 SERVER delta_server OPTIONS(filename :'fn');
CREATE MATERIALIZED VIEW text_keys AS SELECT k,sum(v) total FROM delta_source GROUP BY k;
CREATE UNIQUE INDEX ON text_keys(k);
CREATE MATERIALIZED VIEW composite_keys AS SELECT u,ts,v FROM delta_source;
CREATE MATERIALIZED VIEW expression_keys AS SELECT lower(k) AS key,count(*) n
 FROM delta_source GROUP BY lower(k);
CREATE MATERIALIZED VIEW hidden_key AS SELECT v FROM delta_source;
SELECT vexec_matview.register_external_incremental('text_keys','manual','k');
SELECT vexec_matview.register_external_incremental('composite_keys','manual');
SELECT vexec_matview.register_external_incremental('expression_keys','manual','key');
SELECT vexec_matview.register_external_incremental('hidden_key','manual','u');
CREATE TEMP TABLE kept AS SELECT ctid AS tid,k,pg_relation_filenode('text_keys') AS file
 FROM text_keys WHERE k='key-100';
UPDATE source_rows SET v=88 WHERE k='key-8';
UPDATE source_rows SET k=upper(k) WHERE k='key-30';
DELETE FROM source_rows WHERE k='key-1' OR k IS NULL;
DELETE FROM source_rows WHERE ctid=(SELECT ctid FROM source_rows WHERE k='same' LIMIT 1);
INSERT INTO source_rows VALUES ('same',61,NULL,NULL), (NULL,5,NULL,NULL);
COPY source_rows TO :'fn';
SAVEPOINT retry;
DO $$ BEGIN ASSERT vexec_matview.refresh_external_incremental('text_keys')=4; END $$;
ROLLBACK TO retry;
DO $$ BEGIN
    ASSERT vexec_matview.refresh_external_incremental('text_keys')=4;
    ASSERT (SELECT t.ctid=k.tid AND pg_relation_filenode('text_keys')=k.file
            FROM text_keys t JOIN kept k USING(k));
    ASSERT vexec_matview.refresh_external_incremental('text_keys')=0;
    ASSERT vexec_matview.refresh_external_incremental('composite_keys')=3;
    ASSERT vexec_matview.refresh_external_incremental('expression_keys')=0;
    ASSERT vexec_matview.refresh_external_incremental('hidden_key')=3;
    ASSERT NOT EXISTS (TABLE text_keys EXCEPT ALL SELECT k,sum(v) FROM source_rows GROUP BY k);
    ASSERT NOT EXISTS (SELECT k,sum(v) FROM source_rows GROUP BY k EXCEPT ALL TABLE text_keys);
    ASSERT NOT EXISTS (TABLE composite_keys EXCEPT ALL SELECT u,ts,v FROM source_rows);
    ASSERT NOT EXISTS (SELECT u,ts,v FROM source_rows EXCEPT ALL TABLE composite_keys);
    ASSERT NOT EXISTS (TABLE hidden_key EXCEPT ALL SELECT v FROM source_rows);
    ASSERT NOT EXISTS (SELECT v FROM source_rows EXCEPT ALL TABLE hidden_key);
    ASSERT NOT EXISTS (TABLE expression_keys EXCEPT ALL SELECT lower(k),count(*) FROM source_rows GROUP BY lower(k));
END $$;
ROLLBACK;
