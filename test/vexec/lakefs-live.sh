#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Run only inside catalogs-live.sh's isolated lakeFS quickstart instance.
set -euo pipefail
. /src/test/vexec/lib.sh
W="$(mktemp -d /tmp/vpq-lakefs-XXXXXX)"
server_init "$W" "shared_preload_libraries='vexec,vexec_parquet'"
server_start "$W"
trap 'server_stop "$W"' EXIT
"$BINDIR/psql" -XqAt -h "$W/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
CREATE EXTENSION vexec_parquet;
SET vexec_parquet.lakefs_api_url = 'http://127.0.0.1:8000/api/v1';
SET vexec_parquet.lakefs_access_key = 'AKIAIOSFOLQUICKSTART';
SET vexec_parquet.lakefs_secret_key = 'wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY';
SET vexec_parquet.s3_endpoint = 'http://127.0.0.1:8000';
SET vexec_parquet.s3_access_key_id = 'AKIAIOSFOLQUICKSTART';
SET vexec_parquet.s3_secret_access_key = 'wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY';
SET vexec_parquet.s3_region = 'us-east-1';
SET vexec.mode = force;
CREATE TABLE events (k bigint) USING vexec_parquet
  WITH (location='s3://vpq-live/events/*.parquet', lakefs_ref='branch:main', lakefs_writable=true);
CREATE TABLE more (k bigint) USING vexec_parquet
  WITH (location='s3://vpq-live/more/*.parquet', lakefs_ref='branch:main', lakefs_writable=true);
BEGIN;
INSERT INTO events VALUES (41), (42);
SELECT 1 / (coalesce(sum(k), -1) = 83)::int AS staged FROM events \gset
ROLLBACK;
SELECT 1 / (count(*) = 0)::int AS rolled_back FROM events \gset
BEGIN;
INSERT INTO events VALUES (73);
SAVEPOINT skip;
INSERT INTO events VALUES (74);
ROLLBACK TO skip;
INSERT INTO more SELECT generate_series(1, 10);
SELECT 1 / (coalesce(sum(k), -1) = 73)::int AS kept FROM events \gset
COMMIT;
SELECT 1 / (coalesce(sum(k), -1) = 73)::int AS published FROM events \gset
SELECT 1 / (coalesce(sum(k), -1) = 55)::int AS companion FROM more \gset
BEGIN;
SELECT vexec_parquet.lakefs_create_branch('vpq-live', 'review', 'main');
ROLLBACK;
BEGIN;
SELECT vexec_parquet.lakefs_create_branch('vpq-live', 'review', 'main');
COMMIT;
ALTER TABLE events SET (lakefs_ref='branch:review');
COPY events FROM STDIN;
3
4
\.
SELECT 1 / (coalesce(sum(k), -1) = 80)::int AS copied FROM events \gset
SELECT vexec_parquet.lakefs_create_tag('vpq-live','v1','review') AS tag \gset
SELECT 1 / (coalesce(vexec_parquet.lakefs_diff('vpq-live','main','review') #>> '{results,0,type}', '') = 'added')::int AS diff \gset
SELECT vexec_parquet.lakefs_merge('vpq-live','review','main') AS dest \gset
SELECT vexec_parquet.lakefs_revert('vpq-live','main', :'dest');
ALTER TABLE events SET (lakefs_ref='branch:main');
SELECT 1 / (coalesce(sum(k), -1) = 73)::int AS reverted FROM events \gset
ALTER TABLE events SET (lakefs_writable=false, lakefs_ref='tag:v1');
SELECT 1 / (coalesce(sum(k), -1) = 80)::int AS tagged FROM events \gset
SQL
if find "$W/data/base/pgsql_tmp" -name 'pgsql_tmp*-vpq-*' -print | grep -q .; then
	echo 'leaked lakeFS staging files' >&2
	exit 1
fi
