-- SPDX-License-Identifier: Apache-2.0
CREATE FUNCTION vector_function(internal) RETURNS internal
AS 'MODULE_PATHNAME', 'vexec_vector_function'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
