/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
\echo Use "CREATE EXTENSION vexec_duckdb" to load this file. \quit

-- Create the manifests before the AM so DROP EXTENSION CASCADE visits
-- dependent tables while the manifests are still available.
-- The heap provides snapshot visibility for whole immutable files.
CREATE TABLE vexec_duckdb.files (
    spc oid NOT NULL,
    filenumber oid NOT NULL,
    first_row bigint NOT NULL,
    nrows bigint NOT NULL,
    file_bytes bigint NOT NULL,
    file_id bigint NOT NULL,
    backend integer NOT NULL DEFAULT -1,
    PRIMARY KEY (spc, filenumber, backend, first_row)
) USING heap;
REVOKE ALL ON vexec_duckdb.files FROM PUBLIC;

CREATE TABLE vexec_duckdb.deleted (
    spc oid NOT NULL,
    filenumber oid NOT NULL,
    rowid bigint NOT NULL,
    successor bigint NOT NULL,
    backend integer NOT NULL DEFAULT -1,
    PRIMARY KEY (spc, filenumber, backend, rowid)
) USING heap;
REVOKE ALL ON vexec_duckdb.deleted FROM PUBLIC;

-- Recovery resets unlogged metadata with the unlogged table's native forks.
CREATE UNLOGGED TABLE vexec_duckdb.files_unlogged
    (LIKE vexec_duckdb.files INCLUDING ALL) USING heap;
REVOKE ALL ON vexec_duckdb.files_unlogged FROM PUBLIC;

CREATE UNLOGGED TABLE vexec_duckdb.deleted_unlogged
    (LIKE vexec_duckdb.deleted INCLUDING ALL) USING heap;
REVOKE ALL ON vexec_duckdb.deleted_unlogged FROM PUBLIC;

CREATE FUNCTION vexec_duckdb.am_handler(internal)
RETURNS table_am_handler AS 'MODULE_PATHNAME', 'vexec_duckdb_handler'
LANGUAGE C;

CREATE ACCESS METHOD vexec_duckdb TYPE TABLE HANDLER vexec_duckdb.am_handler;

CREATE FUNCTION vexec_duckdb.manifest_dependencies() RETURNS void
AS 'MODULE_PATHNAME', 'vexec_duckdb_manifest_dependencies' LANGUAGE C;
SELECT vexec_duckdb.manifest_dependencies();
DROP FUNCTION vexec_duckdb.manifest_dependencies();
