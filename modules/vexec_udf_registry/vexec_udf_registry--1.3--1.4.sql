-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_udf_registry UPDATE TO '1.4'" to load this file. \quit

CREATE FUNCTION vexec_udf_registry.create_ddl(script text, target_schema text)
RETURNS text[] AS '$libdir/vexec_udf_registry', 'registry_create_ddl'
LANGUAGE C STRICT;
REVOKE ALL ON FUNCTION vexec_udf_registry.create_ddl(text, text) FROM PUBLIC;

CREATE OR REPLACE FUNCTION vexec_udf_registry.install(directory text, target_schema text)
RETURNS integer LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $install$
DECLARE
    receipt jsonb;
    pkg jsonb;
    source jsonb;
    script bytea;
    is_ddl boolean;
    created text[];
    pending jsonb;
BEGIN
    IF NOT current_setting('is_superuser')::boolean THEN
        RAISE EXCEPTION 'registry installation requires superuser' USING ERRCODE = '42501';
    END IF;
    IF directory !~ '^/' OR directory ~ '(^|/)[.][.]?(/|$)' OR
       target_schema = '' OR octet_length(target_schema) > current_setting('max_identifier_length')::int THEN
        RAISE EXCEPTION 'expected an absolute package directory and a valid new schema name';
    END IF;

    IF (pg_stat_file(directory || '/receipt.json')).size NOT BETWEEN 1 AND 1048576 THEN
        RAISE EXCEPTION 'invalid receipt size';
    END IF;
    receipt := pg_read_file(directory || '/receipt.json', 0, 1048576)::jsonb;
    pkg := receipt->'package';
    source := pkg->'source';
    is_ddl := coalesce(source->>'format' = 'ddl', false);
    IF is_ddl THEN
        IF (receipt->>'format' = '3' AND source->>'type' = 'git'
            AND source->>'commit' ~ '^([a-f0-9]{40}|[a-f0-9]{64})$'
            AND source->>'path' ~ '[.](sql|plpgsql)$'
            AND NOT (source ? 'requirements') AND NOT (pkg ? 'functions')) IS NOT TRUE THEN
            RAISE EXCEPTION 'invalid Git DDL receipt';
        END IF;
        IF (pg_stat_file(directory || '/functions.sql')).size NOT BETWEEN 1 AND 8388608 THEN
            RAISE EXCEPTION 'invalid Git DDL file size';
        END IF;
        script := pg_read_binary_file(directory || '/functions.sql');
        IF encode(sha256(script), 'hex') IS DISTINCT FROM source->>'sha256'
           OR source->>'sha256' IS DISTINCT FROM receipt->>'sha256' THEN
            RAISE EXCEPTION 'staged Git DDL SHA-256 mismatch';
        END IF;
    ELSIF (receipt->>'format' IN ('1', '2')
        AND source->>'type' IN ('oci', 'nexus_raw', 'pip', 'git')
        AND coalesce(source->>'format', 'body') = 'body'
        AND jsonb_array_length(pkg->'functions') > 0) IS NOT TRUE THEN
        RAISE EXCEPTION 'invalid registry receipt';
    END IF;
    EXECUTE format('CREATE SCHEMA %I', target_schema);
    EXECUTE format('REVOKE ALL ON SCHEMA %I FROM PUBLIC', target_schema);
    IF is_ddl THEN
        -- Resolve sibling references in SQL-standard bodies during creation.
        PERFORM set_config('search_path', format('pg_catalog, %I, pg_temp', target_schema), true);
        created := vexec_udf_registry.create_ddl(convert_from(script, 'UTF8'), target_schema);
        PERFORM set_config('search_path', 'pg_catalog, pg_temp', true);
        pending := '{}';
    ELSE
        SELECT signatures, pending_vexec INTO STRICT created, pending
        FROM vexec_udf_registry.create_functions(directory, target_schema, receipt);
    END IF;
    EXECUTE format('REVOKE ALL ON ALL FUNCTIONS IN SCHEMA %I FROM PUBLIC', target_schema);
    INSERT INTO vexec_udf_registry.packages
        (package_name, package_version, target_schema, directory, source, sha256, signatures, pending_vexec)
    VALUES (pkg->>'name', pkg->>'version', target_schema, directory, pkg->'source', receipt->>'sha256', created, pending);
    RETURN CASE WHEN is_ddl THEN cardinality(created)
                ELSE jsonb_array_length(pkg->'functions') END;
END
$install$;
