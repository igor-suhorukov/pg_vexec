-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
\echo Use "ALTER EXTENSION vexec_matview UPDATE TO '1.9'" to load this file. \quit

CREATE TYPE vexec_matview.int_totals AS (n bigint, total numeric);

CREATE FUNCTION vexec_matview.signed_step(internal,bigint,integer) RETURNS internal
AS 'MODULE_PATHNAME','vexec_matview_signed_step' LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE FUNCTION vexec_matview.signed_combine(internal,internal) RETURNS internal
AS 'MODULE_PATHNAME','vexec_matview_signed_combine' LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE FUNCTION vexec_matview.signed_serialize(internal) RETURNS bytea
AS 'MODULE_PATHNAME','vexec_matview_signed_serialize' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION vexec_matview.signed_deserialize(bytea,internal) RETURNS internal
AS 'MODULE_PATHNAME','vexec_matview_signed_deserialize' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
CREATE FUNCTION vexec_matview.signed_final(internal) RETURNS vexec_matview.int_totals
AS 'MODULE_PATHNAME','vexec_matview_signed_final' LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE vexec_matview.signed_totals(bigint,integer) (
    STYPE = internal,
    SFUNC = vexec_matview.signed_step,
    COMBINEFUNC = vexec_matview.signed_combine,
    SERIALFUNC = vexec_matview.signed_serialize,
    DESERIALFUNC = vexec_matview.signed_deserialize,
    FINALFUNC = vexec_matview.signed_final,
    PARALLEL = SAFE
);

CREATE FUNCTION vexec_matview.merge_totals(vexec_matview.int_totals, vexec_matview.int_totals)
RETURNS vexec_matview.int_totals LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE
RETURN ROW(($1).n+($2).n,($1).total+($2).total)::vexec_matview.int_totals;
