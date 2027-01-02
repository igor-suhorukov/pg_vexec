-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_udf_registry UPDATE TO '1.3'" to load this file. \quit

-- Validate each attribute again on the server. Only constant SQL tokens
-- can reach the generated CREATE FUNCTION statement.
CREATE FUNCTION vexec_udf_registry.scalar_attributes(f jsonb)
RETURNS text LANGUAGE plpgsql IMMUTABLE STRICT SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    result text;
BEGIN
    IF (f ? 'strict' AND jsonb_typeof(f->'strict') <> 'boolean') OR
       (f ? 'volatility' AND jsonb_typeof(f->'volatility') <> 'string') OR
       (f ? 'parallel' AND jsonb_typeof(f->'parallel') <> 'string') THEN
        RAISE EXCEPTION 'invalid scalar function attribute type';
    END IF;
    result := CASE coalesce(f->>'volatility', 'stable')
                  WHEN 'immutable' THEN 'IMMUTABLE'
                  WHEN 'stable' THEN 'STABLE'
                  WHEN 'volatile' THEN 'VOLATILE'
              END ||
              CASE WHEN f->'strict' = 'false'::jsonb THEN ' CALLED ON NULL INPUT' ELSE ' STRICT' END ||
              CASE coalesce(f->>'parallel', 'restricted')
                  WHEN 'safe' THEN ' PARALLEL SAFE'
                  WHEN 'restricted' THEN ' PARALLEL RESTRICTED'
                  WHEN 'unsafe' THEN ' PARALLEL UNSAFE'
              END;
    IF result IS NULL THEN
        RAISE EXCEPTION 'invalid volatility or parallel safety';
    END IF;
    RETURN result;
END
$$;

CREATE FUNCTION vexec_udf_registry.create_functions(directory text, target_schema text, receipt jsonb,
                                                     OUT signatures text[], OUT pending_vexec jsonb)
LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $create$
DECLARE
    pkg jsonb;
    provider text;
    artifact text;
    source jsonb;
    filename text;
    language_name text;
    contents bytea;
    lock_file text;
    digest text;
    f jsonb;
    entry text;
    mode text;
    sql_name text;
    worker text;
    body text;
    arg_types text;
    array_types text;
    pending jsonb := '{}';
    result_type text;
    attributes text;
    created text[] := '{}';
    n integer := 0;
BEGIN
    IF NOT current_setting('is_superuser')::boolean THEN
        RAISE EXCEPTION 'registry installation requires superuser' USING ERRCODE = '42501';
    END IF;
    pkg := receipt->'package';
    source := pkg->'source';
    provider := source->>'type';
    IF provider = 'git' THEN
        filename := split_part(source->>'path', '/', -1);
        IF (source->>'commit' ~ '^([a-f0-9]{40}|[a-f0-9]{64})$') IS NOT TRUE THEN
            RAISE EXCEPTION 'missing Git commit pin';
        END IF;
        IF filename ~ '^[A-Za-z_][A-Za-z_0-9]*[.]py$' THEN
            artifact := directory || '/site/' || filename;
            language_name := 'plpython3u';
            IF source ? 'requirements' THEN
                lock_file := directory || '/requirements.txt';
                IF (pg_stat_file(lock_file)).size NOT BETWEEN 1 AND 134217728 OR
                   encode(sha256(pg_read_binary_file(lock_file)), 'hex') IS DISTINCT FROM source->>'lock_sha256' THEN
                    RAISE EXCEPTION 'Git wheel lock SHA-256 mismatch';
                END IF;
            END IF;
        ELSIF (filename ~ '[.](sql|plpgsql)$' AND jsonb_array_length(pkg->'functions') = 1) THEN
            artifact := directory || '/body.sql';
            language_name := CASE WHEN filename LIKE '%.sql' THEN 'sql' ELSE 'plpgsql' END;
        ELSE
            RAISE EXCEPTION 'invalid Git UDF source';
        END IF;
    ELSIF provider = 'pip' THEN
        language_name := 'plpython3u';
        artifact := directory || '/requirements.txt';
    ELSE
        artifact := directory || '/udf.so';
    END IF;
    IF language_name = 'plpython3u' THEN
        IF NOT EXISTS (SELECT FROM pg_language WHERE lanname = 'plpython3u') THEN
            RAISE EXCEPTION 'Python packages require CREATE EXTENSION plpython3u';
        END IF;
        IF NOT (pg_stat_file(directory || '/site')).isdir THEN
            RAISE EXCEPTION 'missing Python site directory';
        END IF;
    END IF;
    IF (pg_stat_file(artifact)).size NOT BETWEEN 1 AND 134217728 THEN
        RAISE EXCEPTION 'invalid artifact size';
    END IF;
    contents := pg_read_binary_file(artifact);
    digest := encode(sha256(contents), 'hex');
    IF digest IS DISTINCT FROM receipt->>'sha256' OR
       (provider <> 'pip' AND digest IS DISTINCT FROM pkg->'source'->>'sha256') THEN
        RAISE EXCEPTION 'staged artifact SHA-256 mismatch';
    END IF;

    FOR f IN SELECT value FROM jsonb_array_elements(pkg->'functions') LOOP
        n := n + 1;
        entry := f->>'entry';
        mode := f->>'mode';
        IF (octet_length(f->>'name') BETWEEN 1 AND current_setting('max_identifier_length')::int
            AND jsonb_array_length(f->'arguments') BETWEEN 1 AND 100) IS NOT TRUE THEN
            RAISE EXCEPTION 'invalid function declaration %', n;
        END IF;
        IF mode <> 'scalar' AND f ?| ARRAY['volatility', 'strict', 'parallel'] THEN
            RAISE EXCEPTION 'volatility, strict and parallel require scalar mode';
        END IF;
        attributes := vexec_udf_registry.scalar_attributes(f);
        sql_name := format('%I.%I', target_schema, f->>'name');
        SELECT string_agg(t, ', ' ORDER BY i),
               string_agg(t || '[]', ', ' ORDER BY i)
        INTO arg_types, array_types
        FROM (SELECT vexec_udf_registry.scalar_type(value) t, i
              FROM jsonb_array_elements_text(f->'arguments') WITH ORDINALITY a(value, i)) types;
        result_type := vexec_udf_registry.scalar_type(f->>'returns');

        IF provider IN ('oci', 'nexus_raw') THEN
            IF (mode IN ('scalar', 'vector') AND entry ~ '^[A-Za-z_][A-Za-z_0-9]*$') IS NOT TRUE THEN
                RAISE EXCEPTION 'expected a scalar or vector C entry point';
            END IF;
            EXECUTE format('CREATE FUNCTION %s(%s) RETURNS %s AS %L, %L
                            LANGUAGE C %s',
                sql_name, arg_types, result_type, artifact, entry, attributes);
        ELSIF language_name = 'plpython3u' THEN
            IF provider = 'git' AND split_part(entry, ':', 1) || '.py' IS DISTINCT FROM filename THEN
                RAISE EXCEPTION 'Git entry must match the verified module';
            END IF;
            IF (mode IN ('scalar', 'batch') AND entry ~ '^[A-Za-z_][A-Za-z_0-9.]*:[A-Za-z_][A-Za-z_0-9]*$') IS NOT TRUE THEN
                RAISE EXCEPTION 'expected a scalar or batch module:callable';
            END IF;
            -- JSON strings are valid Python literals. Only this invocation
            -- sees the staged search path. Python still caches imports.
            body := format($py$
import importlib, importlib.machinery, importlib.util, os, sys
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
        module_name = %s
        if %s:
            spec = importlib.util.find_spec(module_name)
            if spec is None or spec.origin != os.path.join(site, module_name + '.py'):
                plpy.error("Expected the verified Git module")
        module = importlib.import_module(module_name)
        origin = os.path.realpath(module.__file__)
        if not origin.startswith(os.path.realpath(site) + os.sep):
            plpy.error("UDF module loaded from another package or environment", hint="Use a fresh connection.")
        SD['function'] = getattr(module, %s)
    return SD['function'](*args)
finally:
    sys.path[:] = previous
$py$, to_json(directory || '/site'), to_json(split_part(entry, ':', 1)),
      CASE WHEN provider = 'git' THEN 'True' ELSE 'False' END, to_json(split_part(entry, ':', 2)));
        ELSE
            -- A reviewed function body, never a script of top-level commands.
            IF (mode IN ('scalar', 'batch') AND entry IS NULL) IS NOT TRUE THEN
                RAISE EXCEPTION 'invalid Git function body declaration';
            END IF;
            body := convert_from(contents, 'UTF8');
        END IF;
        IF language_name IS NOT NULL THEN
            IF mode = 'scalar' THEN
                EXECUTE format('CREATE FUNCTION %s(%s) RETURNS %s LANGUAGE %I
                                %s AS %L',
                               sql_name, arg_types, result_type, language_name, attributes, body);
            ELSE
                worker := format('%I.%I', target_schema, '__batch_' || n);
                EXECUTE format('CREATE FUNCTION %s(%s) RETURNS %s[] LANGUAGE %I
                                STABLE PARALLEL RESTRICTED AS %L',
                               worker, array_types, result_type, language_name, body);
                created := array_append(created, format('%s(%s)', worker, array_types));
            END IF;
        END IF;
        IF mode IN ('batch', 'vector') THEN
            IF NOT vexec_udf_registry.bind_vexec(target_schema, n, f, false) THEN
                pending := pending || jsonb_build_object(n::text, f);
            END IF;
        END IF;
        created := array_append(created, format('%s(%s)', sql_name, arg_types));
    END LOOP;
    signatures := created;
    pending_vexec := pending;
END
$create$;
REVOKE ALL ON FUNCTION vexec_udf_registry.scalar_attributes(jsonb),
    vexec_udf_registry.create_functions(text, text, jsonb) FROM PUBLIC;

CREATE OR REPLACE FUNCTION vexec_udf_registry.install(directory text, target_schema text)
RETURNS integer LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $install$
DECLARE
    receipt jsonb;
    pkg jsonb;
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
    IF (receipt->>'format' IN ('1', '2')
        AND pkg->'source'->>'type' IN ('oci', 'nexus_raw', 'pip', 'git')
        AND jsonb_array_length(pkg->'functions') > 0) IS NOT TRUE THEN
        RAISE EXCEPTION 'invalid registry receipt';
    END IF;
    EXECUTE format('CREATE SCHEMA %I', target_schema);
    EXECUTE format('REVOKE ALL ON SCHEMA %I FROM PUBLIC', target_schema);
    SELECT signatures, pending_vexec INTO STRICT created, pending
    FROM vexec_udf_registry.create_functions(directory, target_schema, receipt);
    EXECUTE format('REVOKE ALL ON ALL FUNCTIONS IN SCHEMA %I FROM PUBLIC', target_schema);
    INSERT INTO vexec_udf_registry.packages
        (package_name, package_version, target_schema, directory, source, sha256, signatures, pending_vexec)
    VALUES (pkg->>'name', pkg->>'version', target_schema, directory, pkg->'source', receipt->>'sha256', created, pending);
    RETURN jsonb_array_length(pkg->'functions');
END
$install$;
