\pset format unaligned
\getenv catalog VPQ_TEST_REST
SELECT replace(:'catalog', '/v1/warehouse', '/api/v1') AS lakefs \gset
SET vexec_parquet.lakefs_api_url = :'lakefs';
SET vexec_parquet.lakefs_token = 'lakefs-test';
SET vexec_parquet.s3_endpoint = 'http://127.0.0.1:9000';
SET vexec_parquet.s3_access_key_id = 'test';
SET vexec_parquet.s3_secret_access_key = 'test';
SET vexec_parquet.s3_region = 'us-east-1';

-- The branch moves on the first lookup. Both tables must share the commit.
BEGIN;
CREATE TABLE lf_events (old_key bigint) USING vexec_parquet
  WITH (location='s3://vpq-repo/events/*.parquet', lakefs_ref='branch:main');
CREATE TABLE lf_other (old_key bigint) USING vexec_parquet
  WITH (location='s3://vpq-repo/other/part.parquet', lakefs_ref='branch:main');
PREPARE versions AS SELECT (SELECT min(old_key) FROM lf_events), (SELECT min(old_key) FROM lf_other);
SET LOCAL vexec.mode = force;
EXECUTE versions;
SET LOCAL vexec.mode = off;
EXECUTE versions;
COMMIT;
EXECUTE versions;
DEALLOCATE versions;
ALTER TABLE lf_events SET (lakefs_ref='tag:release');
SELECT min(old_key) FROM lf_events;
BEGIN;
SELECT min(old_key) FROM lf_events;
SET LOCAL vexec_parquet.lakefs_token = 'changed';
SELECT min(old_key) FROM lf_events;
ROLLBACK;
ALTER TABLE lf_events SET (lakefs_ref='branch:bad');
ALTER TABLE lf_events SET (lakefs_ref='branch:missing');
ALTER TABLE lf_events SET (location='s3://vpq-repo/../unsafe');
SET ROLE regress_vpq_user;
CREATE TABLE lf_denied (k bigint) USING vexec_parquet
  WITH (location='s3://vpq-repo/events', lakefs_ref='branch:main');
RESET ROLE;
RESET vexec_parquet.lakefs_token;
RESET vexec_parquet.lakefs_api_url;
SELECT 'commit:' || repeat('b', 64) AS commit_ref \gset
ALTER TABLE lf_events SET (lakefs_ref=:'commit_ref');
SELECT min(old_key) FROM lf_events;
DROP TABLE lf_events, lf_other;

-- Only explicitly granted operations can use the configured API identity.
SET vexec_parquet.lakefs_api_url = :'lakefs';
SET vexec_parquet.lakefs_token = 'lakefs-test';
SET ROLE regress_vpq_user;
SELECT vexec_parquet.lakefs_merge('vpq-repo', 'test', 'main');
RESET ROLE;
SELECT left(vexec_parquet.lakefs_resolve('vpq-repo', 'branch:main'), 4);
BEGIN;
SELECT vexec_parquet.lakefs_create_branch('vpq-repo', 'deferred', 'main') IS NULL;
ROLLBACK;
BEGIN;
SAVEPOINT discard;
SELECT vexec_parquet.lakefs_create_branch('vpq-repo', 'deferred', 'main') IS NULL;
ROLLBACK TO discard;
COMMIT;
BEGIN;
SELECT vexec_parquet.lakefs_create_branch('vpq-repo', 'deferred', 'main') IS NULL;
SELECT pg_current_xact_id() IS NOT NULL;
COMMIT;
BEGIN;
SELECT vexec_parquet.lakefs_create_branch('vpq-repo', 'deferred', 'main') IS NULL;
SELECT vexec_parquet.lakefs_create_tag('vpq-repo', 'v1', 'test');
ROLLBACK;
BEGIN;
SELECT vexec_parquet.lakefs_create_branch('vpq-repo', 'deferred', 'main') IS NULL;
COMMIT;
SELECT left(vexec_parquet.lakefs_resolve('vpq-repo', 'branch:deferred'), 4);
SELECT left(vexec_parquet.lakefs_create_branch('vpq-repo', 'test', 'main'), 4);
SELECT left(vexec_parquet.lakefs_commit('vpq-repo', 'test', 'stage one'), 4);
SELECT left(vexec_parquet.lakefs_create_tag('vpq-repo', 'v1', 'test'), 4);
SELECT vexec_parquet.lakefs_diff('vpq-repo', 'main', 'test') #>> '{results,0,path}';
SELECT vexec_parquet.lakefs_diff('vpq-repo', 'main', 'test', 'events/1') #>> '{pagination,has_more}';
SELECT left(vexec_parquet.lakefs_merge('vpq-repo', 'test', 'main'), 4);
SELECT vexec_parquet.lakefs_revert('vpq-repo', 'main', 'v1');
SELECT vexec_parquet.lakefs_merge('vpq-repo', 'conflict', 'main');
SELECT vexec_parquet.lakefs_merge('vpq-repo', 'uncertain', 'main');
