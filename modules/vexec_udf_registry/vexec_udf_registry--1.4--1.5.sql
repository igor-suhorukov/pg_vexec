-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_udf_registry UPDATE TO '1.5'" to load this file. \quit

-- The client and server installers use the same single-snapshot protocol.
-- Recheck the actual bytes before the first schema or function is created.
CREATE FUNCTION vexec_udf_registry.install_git_data(payload text, target_schema text, expected_sha256 text)
RETURNS integer LANGUAGE plpgsql SET search_path = pg_catalog, pg_temp AS $install$
DECLARE
    data jsonb;
    pkg jsonb;
    source jsonb;
    script text;
    digest text;
    locator text;
    created text[];
BEGIN
    IF NOT current_setting('is_superuser')::boolean THEN
        RAISE EXCEPTION 'registry installation requires superuser' USING ERRCODE = '42501';
    END IF;
    data := convert_from(decode(payload, 'base64'), 'UTF8')::jsonb;
    pkg := data->'package';
    source := pkg->'source';
    script := data->>'script';
    IF (source->>'type' = 'git' AND source->>'format' = 'ddl'
        AND source->>'commit' ~ '^([a-f0-9]{40}|[a-f0-9]{64})$'
        AND source->>'path' ~ '[.](sql|plpgsql)$'
        AND pkg->>'name' ~ '^[A-Za-z0-9][A-Za-z0-9_.+-]{0,127}$'
        AND pkg->>'version' ~ '^[A-Za-z0-9][A-Za-z0-9_.+-]{0,127}$'
        AND octet_length(script) BETWEEN 1 AND 8388608) IS NOT TRUE THEN
        RAISE EXCEPTION 'invalid Git DDL payload';
    END IF;
    digest := encode(sha256(convert_to(script, 'UTF8')), 'hex');
    IF digest IS DISTINCT FROM source->>'sha256' OR
       (expected_sha256 IS NOT NULL AND digest <> lower(expected_sha256)) THEN
        RAISE EXCEPTION 'Git source SHA-256 mismatch';
    END IF;
    target_schema := coalesce(target_schema, pkg->>'name');
    IF octet_length(target_schema) NOT BETWEEN 1 AND current_setting('max_identifier_length')::int THEN
        RAISE EXCEPTION 'expected a valid new schema name';
    END IF;
    locator := format('git+%s@%s#%s', source->>'repository', source->>'commit',
                      replace(replace(source->>'path', '%', '%25'), '#', '%23'));
    EXECUTE format('CREATE SCHEMA %I', target_schema);
    EXECUTE format('REVOKE ALL ON SCHEMA %I FROM PUBLIC', target_schema);
    PERFORM set_config('search_path', format('pg_catalog, %I, pg_temp', target_schema), true);
    created := vexec_udf_registry.create_ddl(script, target_schema);
    PERFORM pg_catalog.set_config('search_path', 'pg_catalog, pg_temp', true);
    EXECUTE format('REVOKE ALL ON ALL FUNCTIONS IN SCHEMA %I FROM PUBLIC', target_schema);
    INSERT INTO vexec_udf_registry.packages
        (package_name, package_version, target_schema, directory, source, sha256, signatures)
    VALUES (pkg->>'name', pkg->>'version', target_schema, locator, source, digest, created);
    RETURN cardinality(created);
END
$install$;

-- Fetch with the installed Rust CLI. Only hexadecimal user data crosses the
-- shell boundary. Resolve the executable relative to the running server.
CREATE FUNCTION vexec_udf_registry.install_git(link text, target_schema text DEFAULT NULL,
                                                expected_sha256 text DEFAULT NULL)
RETURNS integer LANGUAGE plpgsql SET search_path = pg_catalog, pg_temp AS $git$
DECLARE
    bindir text;
    command text;
    payload text;
BEGIN
    IF NOT current_setting('is_superuser')::boolean THEN
        RAISE EXCEPTION 'registry installation requires superuser' USING ERRCODE = '42501';
    END IF;
    IF link IS NULL OR link NOT LIKE 'git+%' OR octet_length(link) NOT BETWEEN 1 AND 16384 THEN
        RAISE EXCEPTION 'expected a Git DDL link';
    END IF;
    IF expected_sha256 IS NOT NULL AND expected_sha256 !~ '^[a-fA-F0-9]{64}$' THEN
        RAISE EXCEPTION 'expected_sha256 must contain 64 hex digits';
    END IF;
    SELECT setting INTO STRICT bindir FROM pg_catalog.pg_config WHERE name = 'BINDIR';
    command := format($cmd$'%s/vexec-udf-registry' %s fetch-ddl %s$cmd$,
        replace(bindir, chr(39), $quote$'"'"'$quote$),
        CASE WHEN current_setting('vexec_udf_registry.loopback_http', true) = 'on'
             THEN '--loopback-http' ELSE '' END,
        encode(convert_to(link, 'UTF8'), 'hex'));
    CREATE TEMP TABLE vexec_git_input (line text NOT NULL) ON COMMIT DROP;
    EXECUTE format('COPY pg_temp.vexec_git_input FROM PROGRAM %L', command);
    SELECT line INTO STRICT payload FROM pg_temp.vexec_git_input;
    DROP TABLE pg_temp.vexec_git_input;
    RETURN vexec_udf_registry.install_git_data(payload, target_schema, expected_sha256);
END
$git$;

CREATE FUNCTION vexec_udf_registry.install_git(repository text, revision text, path text,
                                                target_schema text, expected_sha256 text DEFAULT NULL)
RETURNS integer LANGUAGE plpgsql SET search_path = pg_catalog, pg_temp AS $git$
BEGIN
    IF repository ~ '[@#?]' THEN
        RAISE EXCEPTION 'use a Git repository URL without credentials, query or fragment';
    END IF;
    RETURN vexec_udf_registry.install_git(
        'git+' || repository || '@' || replace(replace(replace(revision, '%', '%25'), '@', '%40'), '#', '%23')
        || '#' || replace(replace(path, '%', '%25'), '#', '%23'), target_schema, expected_sha256);
END
$git$;

REVOKE ALL ON FUNCTION vexec_udf_registry.install_git_data(text, text, text),
    vexec_udf_registry.install_git(text, text, text),
    vexec_udf_registry.install_git(text, text, text, text, text) FROM PUBLIC;

-- Resolve catalog dependencies at query time so OIDs remain local to each
-- database. References resolved only at execution have no pg_depend entry.
CREATE VIEW vexec_udf_registry.function_dependencies AS
    SELECT p.package_name, p.package_version, p.target_schema,
           s.signature AS caller, d.refobjid::regprocedure AS callee
    FROM vexec_udf_registry.packages p
    CROSS JOIN LATERAL unnest(p.signatures) AS s(signature)
    JOIN pg_catalog.pg_depend d ON d.classid = 'pg_proc'::regclass
        AND d.objid = pg_catalog.to_regprocedure(s.signature)
        AND d.refclassid = 'pg_proc'::regclass AND d.deptype = 'n';
