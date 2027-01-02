-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.7'" to load this file. \quit

CREATE FUNCTION vexec_matview.destination(regclass) RETURNS text
AS 'MODULE_PATHNAME', 'vexec_matview_destination_name'
LANGUAGE C STABLE STRICT SET search_path = pg_catalog, pg_temp;

CREATE FUNCTION vexec_matview.refresh_destination(regclass) RETURNS bigint
AS 'MODULE_PATHNAME', 'vexec_matview_refresh_destination'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.refresh_destination(regclass) FROM PUBLIC;

CREATE TABLE vexec_matview.destination_versions (
    mv oid PRIMARY KEY,
    provider name NOT NULL,
    version text NOT NULL,
    files_pruned integer NOT NULL DEFAULT 0,
    refreshed_at timestamptz NOT NULL DEFAULT clock_timestamp()
) USING heap;
REVOKE ALL ON vexec_matview.destination_versions FROM PUBLIC;

CREATE FUNCTION vexec_matview.remove_destination() RETURNS trigger
LANGUAGE plpgsql SECURITY DEFINER SET search_path = pg_catalog, pg_temp AS $$
BEGIN
    DELETE FROM vexec_matview.destination_versions WHERE mv=OLD.mv;
    RETURN NULL;
END
$$;
REVOKE ALL ON FUNCTION vexec_matview.remove_destination() FROM PUBLIC;
CREATE TRIGGER remove_destination AFTER DELETE ON vexec_matview.registry
FOR EACH ROW EXECUTE FUNCTION vexec_matview.remove_destination();
CREATE TRIGGER remove_external_destination AFTER DELETE ON vexec_matview.external_sources
FOR EACH ROW EXECUTE FUNCTION vexec_matview.remove_destination();

CREATE FUNCTION vexec_matview.publish_iceberg(matview regclass, destination regclass) RETURNS bigint
AS 'MODULE_PATHNAME', 'vexec_matview_publish_iceberg'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.publish_iceberg(regclass,regclass) FROM PUBLIC;

CREATE FUNCTION vexec_matview.refresh_destination(matview regclass, allow_readers boolean,
                                                   expected_version text) RETURNS bigint
AS 'MODULE_PATHNAME', 'vexec_matview_refresh_destination'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.refresh_destination(regclass,boolean,text) FROM PUBLIC;

CREATE TABLE vexec_matview.destination_objects (
    mv oid NOT NULL REFERENCES vexec_matview.destination_versions(mv) ON DELETE CASCADE,
    paths text[] NOT NULL,
    retired boolean NOT NULL DEFAULT false
) USING heap;
CREATE INDEX ON vexec_matview.destination_objects (mv, retired);
REVOKE ALL ON vexec_matview.destination_objects FROM PUBLIC;

CREATE FUNCTION vexec_matview.compact_iceberg(matview regclass, expire_history boolean DEFAULT false)
RETURNS bigint AS 'MODULE_PATHNAME', 'vexec_matview_compact_iceberg'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;
CREATE FUNCTION vexec_matview.cleanup_iceberg(matview regclass)
RETURNS bigint AS 'MODULE_PATHNAME', 'vexec_matview_cleanup_iceberg'
LANGUAGE C STRICT VOLATILE SET search_path = pg_catalog, pg_temp;
REVOKE ALL ON FUNCTION vexec_matview.compact_iceberg(regclass,boolean) FROM PUBLIC;
REVOKE ALL ON FUNCTION vexec_matview.cleanup_iceberg(regclass) FROM PUBLIC;

CREATE FUNCTION vexec_matview.destination_matches(regclass) RETURNS boolean
AS 'MODULE_PATHNAME', 'vexec_matview_destination_matches'
LANGUAGE C STABLE STRICT SET search_path = pg_catalog, pg_temp;

CREATE OR REPLACE VIEW vexec_matview.status AS
SELECT r.mv::regclass AS matview, r.source::regclass AS source,
       bool_and(m.relispopulated AND NOT s.relrowsecurity AND NOT s.relhassubclass
       AND s.relpersistence = 'p' AND t.tgenabled = 'A'
       AND t.xmin = r.watch_xmin AND t.ctid = r.watch_tid
       AND r.source_file = pg_relation_filenode(r.source)
       AND r.mv_file = pg_relation_filenode(r.mv)
       AND vexec_matview.destination_matches(r.mv)
       AND NOT EXISTS (SELECT FROM vexec_matview.changes c WHERE c.watch = r.watch)
       ) OVER (PARTITION BY r.mv) AS fresh
FROM vexec_matview.registry r
JOIN pg_catalog.pg_class m ON m.oid = r.mv
JOIN pg_catalog.pg_class s ON s.oid = r.source
JOIN pg_catalog.pg_trigger t ON t.oid = r.watch;
