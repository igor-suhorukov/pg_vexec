-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Both inputs are trusted SQL supplied by the caller, executed with
-- the caller's privileges. Reserve the stage name only during the call.
CREATE FUNCTION query_split(prefix_query text, remaining_query text)
RETURNS SETOF record
LANGUAGE plpgsql VOLATILE STRICT PARALLEL UNSAFE SECURITY INVOKER
AS $$
BEGIN
    IF pg_catalog.current_setting('transaction_isolation') NOT IN ('repeatable read', 'serializable') THEN
        RAISE EXCEPTION 'query_split requires repeatable read or serializable isolation'
            USING ERRCODE = '25000';
    END IF;
    -- Do not replace or drop an existing relation of the same name.
    EXECUTE 'CREATE TEMP TABLE vexec_stage ON COMMIT DROP AS ' || prefix_query;
    ANALYZE pg_temp.vexec_stage;
    -- Dynamic planning sees both the actual cardinality and fresh column statistics.
    RETURN QUERY EXECUTE remaining_query;
    DROP TABLE pg_temp.vexec_stage;
END
$$;

COMMENT ON FUNCTION query_split(text, text) IS
'Execute two trusted SQL statements as the caller. The second reads pg_temp.vexec_stage after ANALYZE.';
