-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "CREATE EXTENSION vexec_matview" to load this file. \quit

LOAD 'MODULE_PATHNAME';
GRANT USAGE ON SCHEMA vexec_matview TO PUBLIC;

-- These are local OIDs. Re-register after a logical restore.
CREATE TABLE vexec_matview.registry (
    mv oid PRIMARY KEY,
    source oid NOT NULL,
    watch oid UNIQUE NOT NULL,
    source_file oid NOT NULL,
    mv_file oid NOT NULL,
    watch_xmin xid NOT NULL,
    watch_tid tid NOT NULL
) USING heap;

-- Each writer appends independently. A refresh removes only the changes
-- visible to its own snapshot, including its own earlier writes.
CREATE TABLE vexec_matview.changes (watch oid NOT NULL) USING heap;
CREATE INDEX changes_watch ON vexec_matview.changes (watch);

CREATE FUNCTION vexec_matview.register(regclass) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_register'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.unregister(regclass) RETURNS void
AS 'MODULE_PATHNAME', 'vexec_matview_unregister'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.invalidate() RETURNS trigger
AS 'MODULE_PATHNAME', 'vexec_matview_invalidate'
LANGUAGE C;

CREATE FUNCTION vexec_matview.refreshed() RETURNS event_trigger
AS 'MODULE_PATHNAME', 'vexec_matview_refreshed'
LANGUAGE C SECURITY DEFINER SET search_path = pg_catalog, pg_temp;

CREATE EVENT TRIGGER vexec_matview_refresh ON ddl_command_end
WHEN TAG IN ('REFRESH MATERIALIZED VIEW')
EXECUTE FUNCTION vexec_matview.refreshed();

-- Dropping a view drops its internal trigger by dependency.
CREATE FUNCTION vexec_matview.dropped() RETURNS event_trigger
LANGUAGE plpgsql SECURITY DEFINER SET search_path = pg_catalog, pg_temp AS $$
BEGIN
    IF NOT EXISTS (SELECT FROM pg_event_trigger_dropped_objects()
                   WHERE classid = 'pg_trigger'::regclass) THEN
        RETURN;
    END IF;
    WITH removed AS (
        DELETE FROM vexec_matview.registry r
        USING pg_event_trigger_dropped_objects() d
        WHERE d.classid = 'pg_trigger'::regclass AND d.objid = r.watch
        RETURNING r.watch
    )
    DELETE FROM vexec_matview.changes c USING removed
    WHERE c.watch = removed.watch;
END
$$;

CREATE EVENT TRIGGER vexec_matview_drop ON sql_drop
EXECUTE FUNCTION vexec_matview.dropped();

REVOKE ALL ON FUNCTION vexec_matview.register(regclass),
    vexec_matview.unregister(regclass), vexec_matview.invalidate(),
    vexec_matview.refreshed(), vexec_matview.dropped() FROM PUBLIC;

CREATE VIEW vexec_matview.status AS
SELECT r.mv::regclass AS matview, r.source::regclass AS source,
       m.relispopulated AND NOT s.relrowsecurity AND NOT s.relhassubclass
       AND s.relpersistence = 'p' AND t.tgenabled = 'A'
       AND t.xmin = r.watch_xmin AND t.ctid = r.watch_tid
       AND r.source_file = pg_relation_filenode(r.source)
       AND r.mv_file = pg_relation_filenode(r.mv)
       AND NOT EXISTS (SELECT FROM vexec_matview.changes c WHERE c.watch = r.watch)
       AS fresh
FROM vexec_matview.registry r
JOIN pg_catalog.pg_class m ON m.oid = r.mv
JOIN pg_catalog.pg_class s ON s.oid = r.source
JOIN pg_catalog.pg_trigger t ON t.oid = r.watch;
