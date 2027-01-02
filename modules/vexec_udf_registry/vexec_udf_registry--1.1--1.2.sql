-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_udf_registry UPDATE TO '1.2'" to load this file. \quit

-- The original ordinal identifies the worker even in a mixed package.
-- Keep only declarations that could not be accelerated at install time.
ALTER TABLE vexec_udf_registry.packages
    ADD COLUMN pending_vexec jsonb NOT NULL DEFAULT '{}';

-- Match the one-row contract of vexec.batch_value, including non-1 bounds.
CREATE FUNCTION vexec_udf_registry.batch_value(anyarray) RETURNS anyelement
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE SET search_path = pg_catalog, pg_temp AS $$
BEGIN
    IF array_ndims($1) IS DISTINCT FROM 1 OR cardinality($1) <> 1 THEN
        RAISE EXCEPTION 'batch UDF must return a one-dimensional array of 1 element(s)'
            USING ERRCODE = '2202E';
    END IF;
    RETURN $1[array_lower($1, 1)];
END
$$;
GRANT EXECUTE ON FUNCTION vexec_udf_registry.batch_value(anyarray) TO PUBLIC;

-- Bind only the exact helper owned by the extension. A schema or function
-- named vexec can exist in a database that has never installed pg_vexec.
CREATE FUNCTION vexec_udf_registry.bind_vexec(schema_name text, ordinal integer,
                                              decl jsonb, retry boolean)
RETURNS boolean LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    mode text := decl->>'mode';
    sql_name text := format('%I.%I', schema_name, decl->>'name');
    arg_types text;
    array_args text;
    available boolean;
BEGIN
    SELECT EXISTS (
        SELECT FROM pg_extension e JOIN pg_depend d ON d.refobjid = e.oid
        WHERE e.extname = 'vexec' AND d.refclassid = 'pg_extension'::regclass
          AND d.classid = 'pg_proc'::regclass AND d.deptype = 'e'
          AND d.objid = to_regprocedure(CASE mode
              WHEN 'vector' THEN 'vexec.vector_function(internal)'
              WHEN 'batch' THEN 'vexec.batch_value(anyarray)' END)
    ) INTO available;
    IF NOT available AND (retry OR mode = 'vector') THEN
        RETURN false;
    END IF;

    SELECT string_agg(vexec_udf_registry.scalar_type(value), ', ' ORDER BY i),
           string_agg(format('ARRAY[$%s]', i), ', ' ORDER BY i)
    INTO arg_types, array_args
    FROM jsonb_array_elements_text(decl->'arguments') WITH ORDINALITY a(value, i);

    IF mode = 'vector' THEN
        EXECUTE format('ALTER FUNCTION %s(%s) SUPPORT vexec.vector_function', sql_name, arg_types);
    ELSIF mode = 'batch' THEN
        IF retry AND to_regprocedure(format('%s(%s)', sql_name, arg_types)) IS NULL THEN
            RAISE EXCEPTION 'missing registered function %', sql_name;
        END IF;
        EXECUTE format('CREATE %s FUNCTION %s(%s) RETURNS %s LANGUAGE SQL
                        STABLE PARALLEL RESTRICTED RETURN %I.batch_value(%I.%I(%s))',
                       CASE WHEN retry THEN 'OR REPLACE' ELSE '' END,
                       sql_name, arg_types, vexec_udf_registry.scalar_type(decl->>'returns'),
                       CASE WHEN available THEN 'vexec' ELSE 'vexec_udf_registry' END,
                       schema_name, '__batch_' || ordinal, array_args);
    ELSE
        RAISE EXCEPTION 'invalid acceleration mode';
    END IF;
    RETURN available;
END
$$;

-- Rebind in place after CREATE EXTENSION vexec or an upgrade of vexec.
-- Preserve function OIDs, grants and views. No staged files are reread.
CREATE FUNCTION vexec_udf_registry.enable_vexec(schema_name text)
RETURNS integer LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    pending jsonb;
    item record;
    enabled integer := 0;
BEGIN
    IF NOT current_setting('is_superuser')::boolean THEN
        RAISE EXCEPTION 'enabling vexec requires superuser' USING ERRCODE = '42501';
    END IF;
    SELECT pending_vexec INTO STRICT pending FROM vexec_udf_registry.packages
    WHERE target_schema = schema_name FOR UPDATE;
    FOR item IN SELECT * FROM jsonb_each(pending) LOOP
        IF vexec_udf_registry.bind_vexec(schema_name, item.key::integer, item.value, true) THEN
            pending := pending - item.key;
            enabled := enabled + 1;
        END IF;
    END LOOP;
    IF enabled > 0 THEN
        UPDATE vexec_udf_registry.packages SET pending_vexec = pending
        WHERE target_schema = schema_name;
    END IF;
    RETURN enabled;
END
$$;
REVOKE ALL ON FUNCTION vexec_udf_registry.bind_vexec(text, integer, jsonb, boolean),
    vexec_udf_registry.enable_vexec(text) FROM PUBLIC;

CREATE OR REPLACE FUNCTION vexec_udf_registry.install(directory text, target_schema text)
RETURNS integer LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $install$
DECLARE
    receipt jsonb;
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
    source := pkg->'source';
    provider := source->>'type';
    IF (receipt->>'format' = '1' AND provider IN ('oci', 'nexus_raw', 'pip', 'git')
        AND jsonb_array_length(pkg->'functions') > 0) IS NOT TRUE THEN
        RAISE EXCEPTION 'invalid registry receipt';
    END IF;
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
                            LANGUAGE C STABLE STRICT PARALLEL RESTRICTED',
                sql_name, arg_types, result_type, artifact, entry);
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
                                STABLE STRICT PARALLEL RESTRICTED AS %L',
                               sql_name, arg_types, result_type, language_name, body);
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
    EXECUTE format('REVOKE ALL ON ALL FUNCTIONS IN SCHEMA %I FROM PUBLIC', target_schema);
    INSERT INTO vexec_udf_registry.packages
        (package_name, package_version, target_schema, directory, source, sha256, signatures, pending_vexec)
    VALUES (pkg->>'name', pkg->>'version', target_schema, directory, pkg->'source', digest, created, pending);
    RETURN n;
END
$install$;
