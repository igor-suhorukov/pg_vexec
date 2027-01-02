-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION batch_state(anyelement) RETURNS anyelement
AS 'MODULE_PATHNAME', 'vexec_batch_state'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION batch_aggregate(internal) RETURNS internal
AS 'MODULE_PATHNAME', 'vexec_batch_aggregate'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
