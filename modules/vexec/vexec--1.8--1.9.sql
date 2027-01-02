-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Explicit approximate aggregates. Exact SQL plans never use a sketch.
CREATE FUNCTION frequent_step(internal, text, integer) RETURNS internal
AS 'MODULE_PATHNAME', 'vexec_frequent_step'
LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE FUNCTION frequent_combine(internal, internal) RETURNS internal
AS 'MODULE_PATHNAME', 'vexec_frequent_combine'
LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE FUNCTION frequent_serialize(internal) RETURNS bytea
AS 'MODULE_PATHNAME', 'vexec_frequent_serialize'
LANGUAGE C IMMUTABLE PARALLEL SAFE STRICT;
CREATE FUNCTION frequent_deserialize(bytea, internal) RETURNS internal
AS 'MODULE_PATHNAME', 'vexec_frequent_deserialize'
LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE FUNCTION frequent_merge(internal, bytea) RETURNS internal
AS 'MODULE_PATHNAME', 'vexec_frequent_merge'
LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE FUNCTION frequent_final(internal) RETURNS text[]
AS 'MODULE_PATHNAME', 'vexec_frequent_final'
LANGUAGE C IMMUTABLE PARALLEL SAFE STRICT;
CREATE FUNCTION frequent_top_k(bytea) RETURNS text[]
AS 'MODULE_PATHNAME', 'vexec_frequent_top_k'
LANGUAGE C IMMUTABLE PARALLEL SAFE STRICT;

CREATE AGGREGATE approx_top_k(text, integer) (
    STYPE = internal, SFUNC = frequent_step, FINALFUNC = frequent_final,
    COMBINEFUNC = frequent_combine, SERIALFUNC = frequent_serialize,
    DESERIALFUNC = frequent_deserialize, PARALLEL = SAFE
);
CREATE AGGREGATE frequent_items(text, integer) (
    STYPE = internal, SFUNC = frequent_step, FINALFUNC = frequent_serialize,
    COMBINEFUNC = frequent_combine, SERIALFUNC = frequent_serialize,
    DESERIALFUNC = frequent_deserialize, PARALLEL = SAFE
);
CREATE AGGREGATE merge_frequent_items(bytea) (
    STYPE = internal, SFUNC = frequent_merge, FINALFUNC = frequent_serialize,
    COMBINEFUNC = frequent_combine, SERIALFUNC = frequent_serialize,
    DESERIALFUNC = frequent_deserialize, PARALLEL = SAFE
);
