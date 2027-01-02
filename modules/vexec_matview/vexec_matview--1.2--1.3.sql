-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.3'" to load this file. \quit

ALTER TABLE vexec_matview.registry
    ADD COLUMN capture oid,
    ADD COLUMN capture_xmin xid,
    ADD COLUMN capture_tid tid,
    ADD COLUMN key_attnum smallint,
    ADD COLUMN output_attnum smallint;

-- The same watch id ties statement barriers and changed keys to the same
-- snapshot. Native refresh and unregister remove both kinds of records.
ALTER TABLE vexec_matview.changes
    ADD COLUMN bucket bigint,
    ADD COLUMN kind smallint NOT NULL DEFAULT 0;

CREATE FUNCTION vexec_matview.register_incremental(regclass, name) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_register'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.refresh_incremental(regclass) RETURNS bigint
AS 'MODULE_PATHNAME', 'vexec_matview_refresh_incremental'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

REVOKE ALL ON FUNCTION vexec_matview.register_incremental(regclass, name),
    vexec_matview.refresh_incremental(regclass) FROM PUBLIC;
