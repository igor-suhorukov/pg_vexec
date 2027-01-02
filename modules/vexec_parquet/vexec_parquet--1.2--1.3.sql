-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Each function uses the server-configured lakeFS API identity.

CREATE FUNCTION vexec_parquet.lakefs_resolve(repository text, ref text)
RETURNS text AS 'MODULE_PATHNAME', 'vexec_parquet_lakefs_resolve'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE ALL ON FUNCTION vexec_parquet.lakefs_resolve(text, text) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.lakefs_create_branch(repository text, branch text, source_ref text)
RETURNS text AS 'MODULE_PATHNAME', 'vexec_parquet_lakefs_create_branch'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE ALL ON FUNCTION vexec_parquet.lakefs_create_branch(text, text, text) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.lakefs_create_tag(repository text, tag text, source_ref text)
RETURNS text AS 'MODULE_PATHNAME', 'vexec_parquet_lakefs_create_tag'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE ALL ON FUNCTION vexec_parquet.lakefs_create_tag(text, text, text) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.lakefs_commit(repository text, branch text, message text)
RETURNS text AS 'MODULE_PATHNAME', 'vexec_parquet_lakefs_commit'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE ALL ON FUNCTION vexec_parquet.lakefs_commit(text, text, text) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.lakefs_merge(repository text, source_ref text, destination_branch text)
RETURNS text AS 'MODULE_PATHNAME', 'vexec_parquet_lakefs_merge'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE ALL ON FUNCTION vexec_parquet.lakefs_merge(text, text, text) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.lakefs_revert(repository text, branch text, target_ref text, parent_number integer DEFAULT 1)
RETURNS void AS 'MODULE_PATHNAME', 'vexec_parquet_lakefs_revert'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE ALL ON FUNCTION vexec_parquet.lakefs_revert(text, text, text, integer) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.lakefs_diff(repository text, left_ref text, right_ref text, after_key text DEFAULT '')
RETURNS jsonb AS 'MODULE_PATHNAME', 'vexec_parquet_lakefs_diff'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;
REVOKE ALL ON FUNCTION vexec_parquet.lakefs_diff(text, text, text, text) FROM PUBLIC;
