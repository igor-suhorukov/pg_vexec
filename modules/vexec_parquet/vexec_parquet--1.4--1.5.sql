-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION vexec_parquet.prepare_codes(regclass, name)
RETURNS bigint AS 'MODULE_PATHNAME', 'vpq_prepare_codes'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION vexec_parquet.clear_projection()
RETURNS void AS 'MODULE_PATHNAME', 'vpq_clear_projection'
LANGUAGE C VOLATILE PARALLEL UNSAFE;

REVOKE ALL ON FUNCTION vexec_parquet.prepare_codes(regclass, name) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.prepare_like(regclass, name, text)
RETURNS bigint AS 'MODULE_PATHNAME', 'vpq_prepare_like'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION vexec_parquet.prepare_lengths(regclass, name)
RETURNS bigint AS 'MODULE_PATHNAME', 'vpq_prepare_lengths'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

REVOKE ALL ON FUNCTION vexec_parquet.prepare_like(regclass, name, text),
    vexec_parquet.prepare_lengths(regclass, name) FROM PUBLIC;

CREATE FUNCTION vexec_parquet.verify_unique(regclass, name)
RETURNS bigint AS 'MODULE_PATHNAME', 'vpq_verify_unique'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

REVOKE ALL ON FUNCTION vexec_parquet.verify_unique(regclass, name) FROM PUBLIC;
