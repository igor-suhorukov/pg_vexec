/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
-- A physical tablespace move preserves the metadata identity of the table.
-- This catalog is logged even for unlogged tables: the physical locator
-- survives crash recovery although their manifests are reset.
CREATE TABLE vexec_duckdb.locations (
    spc oid NOT NULL,
    filenumber oid NOT NULL,
    backend integer NOT NULL,
    key_spc oid NOT NULL,
    key_filenumber oid NOT NULL,
    PRIMARY KEY (spc, filenumber, backend),
    CONSTRAINT locations_key UNIQUE (key_spc, key_filenumber, backend)
) USING heap;
REVOKE ALL ON vexec_duckdb.locations FROM PUBLIC;

CREATE FUNCTION vexec_duckdb.location_dependency() RETURNS void
AS 'MODULE_PATHNAME', 'vexec_duckdb_location_dependency' LANGUAGE C;
SELECT vexec_duckdb.location_dependency();
DROP FUNCTION vexec_duckdb.location_dependency();
