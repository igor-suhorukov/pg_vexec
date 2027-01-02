-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_python UPDATE" to load this file. \quit

CREATE TYPE raw_batch_view;
CREATE FUNCTION raw_batch_view_in(cstring) RETURNS raw_batch_view
AS 'MODULE_PATHNAME', 'batch_view_in' LANGUAGE C IMMUTABLE STRICT;
CREATE FUNCTION raw_batch_view_out(raw_batch_view) RETURNS cstring
AS 'MODULE_PATHNAME', 'batch_view_out' LANGUAGE C IMMUTABLE STRICT;
CREATE TYPE raw_batch_view (
    INPUT = raw_batch_view_in, OUTPUT = raw_batch_view_out,
    INTERNALLENGTH = 4, ALIGNMENT = int4, PASSEDBYVALUE
);
CREATE FUNCTION raw_batch_view_to_python(internal) RETURNS internal
AS 'MODULE_PATHNAME' LANGUAGE C STABLE STRICT;
CREATE TRANSFORM FOR raw_batch_view LANGUAGE plpython3u (
    FROM SQL WITH FUNCTION raw_batch_view_to_python(internal)
);
COMMENT ON TYPE raw_batch_view IS
'Invocation-scoped vector buffers. Retaining a reference or derived view after return is an error.';
