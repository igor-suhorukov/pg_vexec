-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION vexec_parquet.iceberg_column_list(identifier text)
RETURNS text AS 'MODULE_PATHNAME', 'vexec_parquet_iceberg_column_list'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION vexec_parquet.import_iceberg(identifier text, target_schema name, target_table name)
RETURNS regclass
LANGUAGE plpgsql STRICT VOLATILE PARALLEL UNSAFE SET search_path = pg_catalog
AS $$
DECLARE
    target text := format('%I.%I', target_schema, target_table);
BEGIN
    EXECUTE format('CREATE TABLE %s (%s) USING vexec_parquet WITH (iceberg_table = %L)',
                   target, vexec_parquet.iceberg_column_list(identifier), identifier);
    RETURN target::regclass;
END
$$;

REVOKE ALL ON FUNCTION vexec_parquet.iceberg_column_list(text),
    vexec_parquet.import_iceberg(text, name, name) FROM PUBLIC;
