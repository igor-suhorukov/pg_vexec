-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "CREATE EXTENSION vexec_udf_registry" to load this file. \quit

-- Each version owns a new schema. Keep SQL signatures, not database-local
-- OIDs, so pg_dump can restore the inventory along with the functions.
CREATE TABLE vexec_udf_registry.packages (
    package_name text NOT NULL,
    package_version text NOT NULL,
    target_schema text UNIQUE NOT NULL,
    directory text NOT NULL,
    source jsonb NOT NULL,
    sha256 text NOT NULL,
    signatures text[] NOT NULL,
    installed_at timestamptz NOT NULL DEFAULT now(),
    PRIMARY KEY (package_name, package_version)
);
SELECT pg_catalog.pg_extension_config_dump('vexec_udf_registry.packages', '');

-- Use PostgreSQL's own canonical, quoted spelling in dynamic DDL. Reject
-- pseudotypes, arrays and user-defined types including types in pg_temp.
CREATE FUNCTION vexec_udf_registry.scalar_type(spelling text)
RETURNS text LANGUAGE plpgsql STABLE SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    result text;
BEGIN
    SELECT format_type(oid, NULL) INTO result FROM pg_type
    WHERE oid = spelling::regtype AND typnamespace = 'pg_catalog'::regnamespace
      AND typtype = 'b' AND typcategory <> 'A' AND typisdefined;
    IF result IS NULL THEN
        RAISE EXCEPTION 'unsupported registry type %', spelling;
    END IF;
    RETURN result;
END
$$;

CREATE FUNCTION vexec_udf_registry.install(directory text, target_schema text)
RETURNS integer LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $install$
DECLARE
    receipt jsonb;
    pkg jsonb;
    provider text;
    artifact text;
    digest text;
    f jsonb;
    entry text;
    mode text;
    sql_name text;
    worker text;
    body text;
    arg_types text;
    array_types text;
    array_args text;
    result_type text;
    created text[] := '{}';
    n integer := 0;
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
    provider := pkg->'source'->>'type';
    IF (receipt->>'format' = '1' AND provider IN ('oci', 'nexus_raw', 'pip')
        AND jsonb_array_length(pkg->'functions') > 0) IS NOT TRUE THEN
        RAISE EXCEPTION 'invalid registry receipt';
    END IF;
    IF provider = 'pip' THEN
        IF NOT EXISTS (SELECT FROM pg_language WHERE lanname = 'plpython3u') THEN
            RAISE EXCEPTION 'Python packages require CREATE EXTENSION plpython3u';
        END IF;
        IF NOT (pg_stat_file(directory || '/site')).isdir THEN
            RAISE EXCEPTION 'missing Python site directory';
        END IF;
        artifact := directory || '/requirements.txt';
    ELSE
        artifact := directory || '/udf.so';
    END IF;
    IF (pg_stat_file(artifact)).size NOT BETWEEN 1 AND 134217728 THEN
        RAISE EXCEPTION 'invalid artifact size';
    END IF;
    digest := encode(sha256(pg_read_binary_file(artifact)), 'hex');
    IF digest IS DISTINCT FROM receipt->>'sha256' OR
       (provider <> 'pip' AND digest IS DISTINCT FROM pkg->'source'->>'sha256') THEN
        RAISE EXCEPTION 'staged artifact SHA-256 mismatch';
    END IF;

    EXECUTE format('CREATE SCHEMA %I', target_schema);
    EXECUTE format('REVOKE ALL ON SCHEMA %I FROM PUBLIC', target_schema);
    FOR f IN SELECT value FROM jsonb_array_elements(pkg->'functions') LOOP
        n := n + 1;
        entry := f->>'entry';
        mode := f->>'mode';
        IF (octet_length(f->>'name') BETWEEN 1 AND current_setting('max_identifier_length')::int
            AND jsonb_array_length(f->'arguments') BETWEEN 1 AND 100) IS NOT TRUE THEN
            RAISE EXCEPTION 'invalid function declaration %', n;
        END IF;
        sql_name := format('%I.%I', target_schema, f->>'name');
        SELECT string_agg(t, ', ' ORDER BY i),
               string_agg(t || '[]', ', ' ORDER BY i),
               string_agg(format('ARRAY[$%s]', i), ', ' ORDER BY i)
        INTO arg_types, array_types, array_args
        FROM (SELECT vexec_udf_registry.scalar_type(value) t, i
              FROM jsonb_array_elements_text(f->'arguments') WITH ORDINALITY a(value, i)) types;
        result_type := vexec_udf_registry.scalar_type(f->>'returns');

        IF provider IN ('oci', 'nexus_raw') THEN
            IF (mode IN ('scalar', 'vector') AND entry ~ '^[A-Za-z_][A-Za-z_0-9]*$') IS NOT TRUE THEN
                RAISE EXCEPTION 'expected a scalar or vector C entry point';
            END IF;
            EXECUTE format('CREATE FUNCTION %s(%s) RETURNS %s AS %L, %L
                            LANGUAGE C STABLE STRICT PARALLEL RESTRICTED %s',
                sql_name, arg_types, result_type, artifact, entry,
                CASE WHEN mode = 'vector' THEN 'SUPPORT vexec.vector_function' ELSE '' END);
        ELSE
            IF (mode IN ('scalar', 'batch') AND entry ~ '^[A-Za-z_][A-Za-z_0-9.]*:[A-Za-z_][A-Za-z_0-9]*$') IS NOT TRUE THEN
                RAISE EXCEPTION 'expected a scalar or batch module:callable';
            END IF;
            -- JSON strings are valid Python literals. Only this invocation
            -- sees the staged search path. Python still caches imports.
            body := format($py$
import importlib, importlib.machinery, os, sys
site = %s
previous = sys.path[:]
try:
    sys.path.insert(0, site)
    if 'function' not in SD:
        # sys.modules wins over sys.path. Fail before importing a different
        # copy of an already loaded dependency into this backend.
        for filename in os.listdir(site):
            name = filename.partition('.')[0]
            loaded = sys.modules.get(name)
            origin = getattr(loaded, '__file__', None)
            if origin and importlib.machinery.PathFinder.find_spec(name, [site]):
                if not os.path.realpath(origin).startswith(os.path.realpath(site) + os.sep):
                    plpy.error("Conflicting Python module: " + name, hint="Use a fresh connection.")
        module = importlib.import_module(%s)
        origin = os.path.realpath(module.__file__)
        if not origin.startswith(os.path.realpath(site) + os.sep):
            plpy.error("UDF module loaded from another package or environment", hint="Use a fresh connection.")
        SD['function'] = getattr(module, %s)
    return SD['function'](*args)
finally:
    sys.path[:] = previous
$py$, to_json(directory || '/site'), to_json(split_part(entry, ':', 1)), to_json(split_part(entry, ':', 2)));
            IF mode = 'scalar' THEN
                EXECUTE format('CREATE FUNCTION %s(%s) RETURNS %s LANGUAGE plpython3u
                                STABLE STRICT PARALLEL RESTRICTED AS %L',
                               sql_name, arg_types, result_type, body);
            ELSE
                worker := format('%I.%I', target_schema, '__batch_' || n);
                EXECUTE format('CREATE FUNCTION %s(%s) RETURNS %s[] LANGUAGE plpython3u
                                STABLE PARALLEL RESTRICTED AS %L',
                               worker, array_types, result_type, body);
                created := array_append(created, format('%s(%s)', worker, array_types));
                EXECUTE format('CREATE FUNCTION %s(%s) RETURNS %s LANGUAGE SQL
                                STABLE PARALLEL RESTRICTED RETURN vexec.batch_value(%s(%s))',
                               sql_name, arg_types, result_type, worker, array_args);
            END IF;
        END IF;
        created := array_append(created, format('%s(%s)', sql_name, arg_types));
    END LOOP;
    EXECUTE format('REVOKE ALL ON ALL FUNCTIONS IN SCHEMA %I FROM PUBLIC', target_schema);
    INSERT INTO vexec_udf_registry.packages
        (package_name, package_version, target_schema, directory, source, sha256, signatures)
    VALUES (pkg->>'name', pkg->>'version', target_schema, directory, pkg->'source', digest, created);
    RETURN n;
END
$install$;

-- Remove wrappers before workers. RESTRICT preserves dependents and
-- unrelated objects added to the schema. Staged files may serve other DBs.
CREATE FUNCTION vexec_udf_registry.uninstall(schema_name text)
RETURNS void LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    signatures text[];
BEGIN
    IF NOT current_setting('is_superuser')::boolean THEN
        RAISE EXCEPTION 'registry removal requires superuser' USING ERRCODE = '42501';
    END IF;
    DELETE FROM vexec_udf_registry.packages p WHERE p.target_schema = schema_name
        RETURNING p.signatures INTO STRICT signatures;
    FOR i IN REVERSE cardinality(signatures)..1 LOOP
        EXECUTE format('DROP FUNCTION %s RESTRICT', signatures[i]::regprocedure);
    END LOOP;
    EXECUTE format('DROP SCHEMA %I RESTRICT', schema_name);
END
$$;

REVOKE ALL ON FUNCTION vexec_udf_registry.scalar_type(text),
    vexec_udf_registry.install(text, text), vexec_udf_registry.uninstall(text) FROM PUBLIC;
