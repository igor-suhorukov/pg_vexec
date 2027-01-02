/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
-- PostgreSQL resets these manifests after crash recovery, together with
-- the unlogged table's reservation fork and indexes.
CREATE UNLOGGED TABLE vexec_duckdb.files_unlogged
    (LIKE vexec_duckdb.files INCLUDING ALL) USING heap;
REVOKE ALL ON vexec_duckdb.files_unlogged FROM PUBLIC;

CREATE UNLOGGED TABLE vexec_duckdb.deleted_unlogged
    (LIKE vexec_duckdb.deleted INCLUDING ALL) USING heap;
REVOKE ALL ON vexec_duckdb.deleted_unlogged FROM PUBLIC;

CREATE FUNCTION vexec_duckdb.manifest_dependencies() RETURNS void
AS 'MODULE_PATHNAME', 'vexec_duckdb_manifest_dependencies' LANGUAGE C;
SELECT vexec_duckdb.manifest_dependencies();
DROP FUNCTION vexec_duckdb.manifest_dependencies();
