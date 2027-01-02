-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.4'" to load this file. \quit

CREATE TABLE vexec_matview.external_sources (
    mv oid PRIMARY KEY,
    source oid NOT NULL,
    provider name NOT NULL,
    reader oid NOT NULL,
    version_relation oid NOT NULL,
    max_age_us bigint NOT NULL,
    version text NOT NULL,
    refreshed_at timestamptz NOT NULL,
    mv_file oid NOT NULL,
    valid boolean NOT NULL
) USING heap;
REVOKE ALL ON vexec_matview.external_sources FROM PUBLIC;

CREATE FUNCTION vexec_matview.register_external(
    matview regclass, freshness name, max_age interval DEFAULT NULL,
    version_relation regclass DEFAULT NULL) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_register_external'
LANGUAGE C VOLATILE SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.refresh_external(matview regclass) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_refresh_external'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.mark_stale(matview regclass) RETURNS void
LANGUAGE SQL STRICT VOLATILE SET search_path = pg_catalog, pg_temp
BEGIN ATOMIC
    UPDATE vexec_matview.external_sources SET valid=false WHERE mv=matview;
END;

-- A native refresh has no provider handshake. Disable reuse until a
-- verified refresh succeeds, even for concurrent refresh without heap swap.
CREATE FUNCTION vexec_matview.external_ddl() RETURNS event_trigger
LANGUAGE plpgsql SECURITY DEFINER SET search_path = pg_catalog, pg_temp AS $$
BEGIN
    IF tg_event='sql_drop' THEN
        DELETE FROM vexec_matview.external_sources b
        USING pg_event_trigger_dropped_objects() d
        WHERE d.classid='pg_class'::regclass AND d.objid IN (b.mv,b.source,b.version_relation);
    ELSE
        UPDATE vexec_matview.external_sources b SET valid=false
        FROM pg_event_trigger_ddl_commands() d
        WHERE d.classid='pg_class'::regclass AND d.objid IN (b.mv,b.source,b.version_relation);
    END IF;
END
$$;
CREATE EVENT TRIGGER vexec_matview_external_drop ON sql_drop
EXECUTE FUNCTION vexec_matview.external_ddl();
CREATE EVENT TRIGGER vexec_matview_external_refresh ON ddl_command_end
WHEN TAG IN ('REFRESH MATERIALIZED VIEW','ALTER MATERIALIZED VIEW','ALTER FOREIGN TABLE')
EXECUTE FUNCTION vexec_matview.external_ddl();

REVOKE ALL ON FUNCTION vexec_matview.register_external(regclass,name,interval,regclass),
    vexec_matview.refresh_external(regclass), vexec_matview.mark_stale(regclass),
    vexec_matview.external_ddl() FROM PUBLIC;

CREATE VIEW vexec_matview.external_status AS
SELECT mv::regclass AS matview, source::regclass AS source, provider,
       reader::regrole AS reader, refreshed_at, valid AS registered_version_valid,
       CASE WHEN max_age_us > 0 THEN refreshed_at + max_age_us * interval '1 microsecond' END AS expires_at
FROM vexec_matview.external_sources;
