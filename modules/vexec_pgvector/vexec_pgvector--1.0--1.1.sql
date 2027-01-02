-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION batch_topk(source regclass, id_column name, embedding_column name,
                           queries @extschema:vector@.vector[], k integer)
RETURNS TABLE(query_index integer, id bigint, distance double precision)
AS 'MODULE_PATHNAME', 'vexec_pgvector_batch_topk' LANGUAGE C STRICT STABLE PARALLEL RESTRICTED;

CREATE FUNCTION batch_topk(source regclass, id_column name, embedding_column name,
                           queries @extschema:vector@.halfvec[], k integer)
RETURNS TABLE(query_index integer, id bigint, distance double precision)
AS 'MODULE_PATHNAME', 'vexec_pgvector_batch_topk' LANGUAGE C STRICT STABLE PARALLEL RESTRICTED;
