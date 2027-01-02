-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Optional local search for DBHub. Install as the owner of a trusted schema.
-- Keep installation independent of vexec_dist and of the pgvector extension.
BEGIN;
CREATE SCHEMA IF NOT EXISTS vexec_mcp;

CREATE OR REPLACE FUNCTION vexec_mcp.l2(a float8[], b float8[])
RETURNS float8 LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE
SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    total float8 := 0;
BEGIN
    IF array_ndims(a) IS DISTINCT FROM 1 OR array_dims(a) IS DISTINCT FROM array_dims(b)
       OR array_lower(a,1) <> 1 OR array_position(a,NULL) IS NOT NULL
       OR array_position(b,NULL) IS NOT NULL THEN
        RAISE EXCEPTION 'invalid vector dimensions or null coordinate';
    END IF;
    FOR i IN 1..cardinality(a) LOOP
        total := total + (a[i]-b[i]) * (a[i]-b[i]);
    END LOOP;
    IF total >= 'Infinity'::float8 THEN RAISE EXCEPTION 'nonfinite distance'; END IF;
    RETURN sqrt(total);
END $$;

CREATE OR REPLACE FUNCTION vexec_mcp.hybrid_search(
    src regclass, query_vector float8[], query_text text,
    k integer DEFAULT 10, candidates integer DEFAULT 100, rrf_k integer DEFAULT 60,
    tenants integer[] DEFAULT NULL, vector_column name DEFAULT 'embedding',
    text_column name DEFAULT 'body', metric text DEFAULT 'l2',
    config regconfig DEFAULT 'pg_catalog.simple')
RETURNS TABLE(tenant integer, id bigint, score float8, vector_rank bigint, text_rank bigint)
LANGUAGE plpgsql STABLE SECURITY INVOKER SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    relation_sql text;
    tenant_type oid;
    text_type oid;
    kind name;
    vector_schema name;
    op text;
    distance_sql text;
    document_sql text;
    tenant_sql text;
    scope_sql text;
BEGIN
    IF k IS NULL OR candidates IS NULL OR rrf_k IS NULL OR k < 1
       OR candidates NOT BETWEEN k AND 100000 OR rrf_k < 0 THEN
        RAISE EXCEPTION 'require 1 <= k <= candidates <= 100000 and rrf_k >= 0';
    END IF;
    IF array_ndims(query_vector) IS DISTINCT FROM 1 OR array_lower(query_vector,1) <> 1
       OR array_position(query_vector,NULL) IS NOT NULL OR query_text IS NULL OR config IS NULL THEN
        RAISE EXCEPTION 'invalid hybrid search query';
    END IF;

    SELECT format('%I.%I',n.nspname,c.relname) INTO relation_sql
      FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace
      JOIN pg_attribute a ON a.attrelid=c.oid AND a.attname='id' AND NOT a.attisdropped
     WHERE c.oid=src AND c.relkind IN ('r','p','m','v')
       AND a.atttypid IN ('int4'::regtype,'int8'::regtype);
    IF relation_sql IS NULL THEN
        RAISE EXCEPTION 'expected a local table or view with an integer id';
    END IF;
    SELECT atttypid INTO tenant_type FROM pg_attribute
     WHERE attrelid=src AND attname='tenant' AND NOT attisdropped;
    IF (tenants IS NOT NULL OR tenant_type IS NOT NULL)
       AND tenant_type IS DISTINCT FROM 'int4'::regtype THEN
        RAISE EXCEPTION 'expected an integer tenant';
    END IF;
    tenant_sql := CASE WHEN tenant_type IS NULL THEN 'NULL::integer' ELSE 'tenant' END;
    scope_sql := CASE WHEN tenants IS NULL THEN '' ELSE ' AND tenant=ANY($2)' END;

    SELECT atttypid INTO text_type FROM pg_attribute
     WHERE attrelid=src AND attname=text_column AND NOT attisdropped;
    IF text_type='tsvector'::regtype THEN
        document_sql := format('%I',text_column);
    ELSIF text_type='text'::regtype THEN
        document_sql := format('to_tsvector($4,%I)',text_column);
    ELSE
        RAISE EXCEPTION 'expected text or tsvector';
    END IF;

    -- Only operator names from the fixed list and types owned by pgvector
    -- may form a distance expression. Bind vectors and queries as values.
    SELECT t.typname,n.nspname INTO kind,vector_schema
      FROM pg_attribute a JOIN pg_type t ON t.oid=a.atttypid
      JOIN pg_namespace n ON n.oid=t.typnamespace
     WHERE a.attrelid=src AND a.attname=vector_column AND NOT a.attisdropped AND
           (t.oid IN ('float8[]'::regtype,'real[]'::regtype) OR
            (t.typname IN ('vector','halfvec') AND EXISTS (
                SELECT FROM pg_depend d JOIN pg_extension x ON x.oid=d.refobjid
                 WHERE d.classid='pg_type'::regclass AND d.objid=t.oid AND d.deptype='e'
                   AND d.refclassid='pg_extension'::regclass AND x.extname='vector'
                   AND x.extnamespace=t.typnamespace)));
    op := CASE metric WHEN 'l2' THEN '<->' WHEN 'cosine' THEN '<=>' WHEN 'inner' THEN '<#>' END;
    IF kind IS NULL OR op IS NULL OR (kind IN ('_float4','_float8') AND metric <> 'l2') THEN
        RAISE EXCEPTION 'unsupported embedding or hybrid search metric';
    END IF;
    distance_sql := CASE WHEN kind IN ('_float4','_float8')
        THEN format('vexec_mcp.l2(%I::float8[],$1)',vector_column)
        ELSE format('%I OPERATOR(%I.%s) $1::%I.%I',vector_column,vector_schema,op,vector_schema,kind) END;

    -- Bound each branch independently. Keep @@ visible to the planner
    -- for GIN-backed text search. A missing branch contributes zero.
    RETURN QUERY EXECUTE format($query$
        WITH v AS MATERIALIZED (
            SELECT %1$s AS tenant,id,%2$s AS d FROM %3$s
            WHERE id IS NOT NULL %4$s ORDER BY d,tenant,id LIMIT $5
        ), t AS MATERIALIZED (
            SELECT %1$s AS tenant,id,ts_rank(%5$s,$3) AS relevance FROM %3$s
            WHERE id IS NOT NULL AND %5$s @@ $3 %4$s ORDER BY relevance DESC,tenant,id LIMIT $5
        ), ranked AS (
            SELECT tenant,id,row_number() OVER (ORDER BY d,tenant,id) AS vr,NULL::bigint AS tr
              FROM v WHERE d IS NOT NULL
            UNION ALL
            SELECT tenant,id,NULL::bigint,row_number() OVER (ORDER BY relevance DESC,tenant,id)
              FROM t
        )
        SELECT tenant,id::bigint,coalesce(1::float8/($6+min(vr)),0) +
               coalesce(1::float8/($6+min(tr)),0) AS score,min(vr),min(tr)
          FROM ranked GROUP BY tenant,id ORDER BY score DESC,tenant,id LIMIT $7
    $query$,tenant_sql,distance_sql,relation_sql,scope_sql,document_sql)
    USING query_vector,tenants,websearch_to_tsquery(config,query_text),config,candidates,rrf_k,k;
END $$;
COMMIT;
