/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
\echo Use "CREATE EXTENSION vexec_duckdb" to load this file. \quit

-- Create the manifest before the AM so DROP EXTENSION CASCADE visits
-- dependent tables while the manifest is still available.
-- The heap provides snapshot visibility for whole immutable files.
CREATE TABLE vexec_duckdb.files (
    spc oid NOT NULL,
    filenumber oid NOT NULL,
    first_row bigint NOT NULL,
    nrows bigint NOT NULL,
    file_bytes bigint NOT NULL,
    file_id bigint NOT NULL,
    PRIMARY KEY (spc, filenumber, first_row)
) USING heap;
REVOKE ALL ON vexec_duckdb.files FROM PUBLIC;

CREATE FUNCTION vexec_duckdb.am_handler(internal)
RETURNS table_am_handler AS 'MODULE_PATHNAME', 'vexec_duckdb_handler'
LANGUAGE C;

CREATE ACCESS METHOD vexec_duckdb TYPE TABLE HANDLER vexec_duckdb.am_handler;
