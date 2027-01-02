-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.5'" to load this file. \quit

CREATE TABLE vexec_matview.external_keys (
    mv oid PRIMARY KEY REFERENCES vexec_matview.external_sources ON DELETE CASCADE,
    key_attnum smallint NOT NULL,
    ranges text
) USING heap;
REVOKE ALL ON vexec_matview.external_keys FROM PUBLIC;

CREATE FUNCTION vexec_matview.register_external_incremental(
    matview regclass, freshness name, key_column name) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_register_external_incremental'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.refresh_external_incremental(matview regclass) RETURNS bigint
AS 'MODULE_PATHNAME', 'vexec_matview_refresh_external_incremental'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

REVOKE ALL ON FUNCTION vexec_matview.register_external_incremental(regclass,name,name),
    vexec_matview.refresh_external_incremental(regclass) FROM PUBLIC;
