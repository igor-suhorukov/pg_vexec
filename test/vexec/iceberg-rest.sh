#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Opt-in live catalog test against one or two existing disposable v2 tables.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$here/lib.sh"
: "${VPQ_ICEBERG_TEST_REST_URL:?Set the catalog URL including /v1 and any prefix}"
: "${VPQ_ICEBERG_TEST_WAREHOUSE:?Set the warehouse root for this test}"
: "${VPQ_ICEBERG_TEST_TABLE:?Set a disposable namespace.table with k bigint, d date, label string}"
export VPQ_ICEBERG_TEST_CATALOG_NAME="${VPQ_ICEBERG_TEST_CATALOG_NAME:-}"
export VPQ_ICEBERG_TEST_REALM="${VPQ_ICEBERG_TEST_REALM:-}"
export VPQ_ICEBERG_TEST_VENDING="${VPQ_ICEBERG_TEST_VENDING:-off}"
export VPQ_ICEBERG_TEST_DISCOVERY="${VPQ_ICEBERG_TEST_DISCOVERY:-off}"
export VPQ_ICEBERG_TEST_OAUTH_URL="${VPQ_ICEBERG_TEST_OAUTH_URL:-}"
export VPQ_ICEBERG_TEST_CLIENT_ID="${VPQ_ICEBERG_TEST_CLIENT_ID:-}"
export VPQ_ICEBERG_TEST_CLIENT_SECRET="${VPQ_ICEBERG_TEST_CLIENT_SECRET:-}"
export VPQ_ICEBERG_TEST_SCOPE="${VPQ_ICEBERG_TEST_SCOPE:-}"
export VPQ_ICEBERG_TEST_TOKEN="${VPQ_ICEBERG_TEST_TOKEN:-}"
export VPQ_ICEBERG_TEST_SECOND="${VPQ_ICEBERG_TEST_SECOND:-}"
W="$(mktemp -d "${TMPDIR:-/tmp}/iceberg-rest-XXXXXX")"
server_init "$W" "shared_preload_libraries='vexec,vexec_parquet'" "log_min_error_statement=panic"
server_start "$W"
trap 'server_stop "$W"' EXIT

"$BINDIR/psql" -XqAt -h "$W/sock" -U postgres -d postgres -v ON_ERROR_STOP=1 <<'SQL'
\getenv url VPQ_ICEBERG_TEST_REST_URL
\getenv warehouse VPQ_ICEBERG_TEST_WAREHOUSE
\getenv oauth_url VPQ_ICEBERG_TEST_OAUTH_URL
\getenv client_id VPQ_ICEBERG_TEST_CLIENT_ID
\getenv client_secret VPQ_ICEBERG_TEST_CLIENT_SECRET
\getenv scope VPQ_ICEBERG_TEST_SCOPE
\getenv token VPQ_ICEBERG_TEST_TOKEN
\getenv vending VPQ_ICEBERG_TEST_VENDING
\getenv discovery VPQ_ICEBERG_TEST_DISCOVERY
\getenv realm VPQ_ICEBERG_TEST_REALM
\getenv logical VPQ_ICEBERG_TEST_CATALOG_NAME
\getenv target VPQ_ICEBERG_TEST_TABLE
\getenv second VPQ_ICEBERG_TEST_SECOND
CREATE EXTENSION vexec_parquet;
SET vexec_parquet.iceberg_catalog_url = :'url';
SET vexec_parquet.iceberg_catalog_name = :'logical';
SET vexec_parquet.iceberg_vending = :'vending';
SET vexec_parquet.iceberg_discovery = :'discovery';
SET vexec_parquet.iceberg_catalog_realm = :'realm';
SET vexec_parquet.iceberg_warehouse = :'warehouse';
SET vexec_parquet.iceberg_oauth_url = :'oauth_url';
SET vexec_parquet.iceberg_client_id = :'client_id';
SET vexec_parquet.iceberg_client_secret = :'client_secret';
SET vexec_parquet.iceberg_scope = :'scope';
SET vexec_parquet.iceberg_catalog_token = :'token';
SET vexec.mode = force;
SELECT :'second' <> '' AS multi, 'vexec-' || gen_random_uuid() AS marker \gset
\echo Testing Iceberg REST writes with marker :marker
CREATE TABLE first_ice (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table = :'target', iceberg_writable = true);
\if :multi
CREATE TABLE second_ice (k bigint, d date, label text) USING vexec_parquet
  WITH (iceberg_table = :'second', iceberg_writable = true);
\endif
BEGIN;
INSERT INTO first_ice VALUES (1, '2025-01-01', :'marker');
ROLLBACK;
SELECT 1 / (count(*) = 0)::int AS rolled_back FROM first_ice WHERE label = :'marker' \gset
BEGIN;
INSERT INTO first_ice VALUES (2, '2025-01-02', :'marker');
UPDATE first_ice SET k = 3 WHERE label = :'marker';
\if :multi
INSERT INTO second_ice VALUES (4, '2025-01-03', :'marker');
\endif
COMMIT;
-- A new transaction must resolve the new remote head and its position deletes.
SELECT 1 / (count(*) = 1 AND min(k) = 3)::int AS committed FROM first_ice WHERE label = :'marker' \gset
\if :multi
SELECT 1 / (count(*) = 1 AND min(k) = 4)::int AS committed FROM second_ice WHERE label = :'marker' \gset
\endif
BEGIN;
DELETE FROM first_ice WHERE label = :'marker';
\if :multi
DELETE FROM second_ice WHERE label = :'marker';
\endif
COMMIT;
SELECT 1 / (count(*) = 0)::int AS cleaned_up FROM first_ice WHERE label = :'marker' \gset
\if :multi
SELECT 1 / (count(*) = 0)::int AS cleaned_up FROM second_ice WHERE label = :'marker' \gset
\endif
\echo Iceberg REST rollback, publication and cleanup passed.
SQL
