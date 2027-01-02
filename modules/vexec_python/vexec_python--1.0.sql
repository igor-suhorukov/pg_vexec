-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "CREATE EXTENSION vexec_python" to load this file. \quit

CREATE TYPE batch_view;
CREATE FUNCTION batch_view_in(cstring) RETURNS batch_view
AS 'MODULE_PATHNAME' LANGUAGE C IMMUTABLE STRICT;
CREATE FUNCTION batch_view_out(batch_view) RETURNS cstring
AS 'MODULE_PATHNAME' LANGUAGE C IMMUTABLE STRICT;
CREATE TYPE batch_view (
    INPUT = batch_view_in, OUTPUT = batch_view_out,
    INTERNALLENGTH = 4, ALIGNMENT = int4, PASSEDBYVALUE
);
CREATE FUNCTION batch_view_to_python(internal) RETURNS internal
AS 'MODULE_PATHNAME' LANGUAGE C STABLE STRICT;
CREATE TRANSFORM FOR batch_view LANGUAGE plpython3u (
    FROM SQL WITH FUNCTION batch_view_to_python(internal)
);
COMMENT ON TYPE batch_view IS
'Invocation-scoped vector buffers. Retaining a reference or derived view after return is an error.';
