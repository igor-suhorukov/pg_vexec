-- SPDX-License-Identifier: Apache-2.0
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
