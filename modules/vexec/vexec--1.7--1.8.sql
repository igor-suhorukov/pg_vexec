-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Inspect EXPLAIN JSON offline. Never execute SQL from the plan.
CREATE FUNCTION join_advice(document jsonb)
RETURNS TABLE (node_path int[], index_name text, estimated_rows numeric,
               observed_rows numeric, index_probes numeric, advice text)
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE
BEGIN ATOMIC
    WITH RECURSIVE nodes(path, node) AS (
        SELECT ARRAY[]::int[], COALESCE(document->0->'Plan', document->'Plan', document)
        UNION ALL
        SELECT path || c.n::int, c.child
        FROM nodes CROSS JOIN LATERAL
             jsonb_array_elements(node->'Plans') WITH ORDINALITY c(child,n)
    ), probes AS (
        SELECT path, node, node->'Plans'->1->>'Index Name' AS idx,
               (node->'Plans'->0->>'Plan Rows')::numeric AS expected,
               (node->'Plans'->0->>'Actual Rows')::numeric AS observed,
               COALESCE(node->>'Index Probes', node->'Plans'->1->>'Actual Loops')::numeric AS searches
        FROM nodes
        WHERE (node->'Plans'->0->>'Actual Loops')::numeric = 1
          AND (node->>'Custom Plan Provider' = 'VecAdaptiveJoin'
               OR (node->>'Node Type' = 'Nested Loop' AND node->>'Join Type' = 'Inner'
                   AND node->'Plans'->1->>'Node Type' IN ('Index Scan','Index Only Scan')))
          AND NOT EXISTS (SELECT FROM nodes n WHERE n.node->>'Node Type' IN ('Gather','Gather Merge'))
    )
    SELECT path, idx, expected, observed, searches,
           CASE WHEN node->>'Build Abandoned' = 'true'
                  THEN 'Check inner width, work_mem and vexec.adaptive_join_memory before retrying the build.'
                WHEN node->>'Strategy' = 'Hash'
                  THEN 'Compare the adaptive switch with an up-front hash join and check outer statistics.'
                WHEN node->>'Custom Plan Provider' = 'VecAdaptiveJoin'
                  THEN 'Check batch reuses and the index probe threshold before changing memory.'
                WHEN node->'Plans'->1->>'Node Type' = 'Index Scan'
                  THEN 'Check outer statistics. For a unique int4 lookup test vexec.enable_adaptive_join in AUTO.'
                ELSE 'Check outer statistics and test vexec.join_feedback on repeated statements.'
           END
    FROM probes
    WHERE node->>'Build Abandoned' = 'true'
       OR observed >= greatest(65536, 32 * expected)
    ORDER BY searches DESC, path;
END;
