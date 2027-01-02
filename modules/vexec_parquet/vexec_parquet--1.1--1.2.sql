-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION vexec_parquet.compaction_stats(regclass,
    OUT files bigint, OUT file_bytes bigint, OUT live_rows bigint, OUT dead_rows bigint)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'vexec_parquet_compaction_stats'
LANGUAGE C STRICT VOLATILE ROWS 1;

CREATE FUNCTION vexec_parquet.compact_leaf(regclass, double precision)
RETURNS boolean AS 'MODULE_PATHNAME', 'vexec_parquet_compact_leaf'
LANGUAGE C STRICT VOLATILE;

CREATE FUNCTION vexec_parquet.compact(target regclass, min_dead_fraction double precision DEFAULT 0.2,
                                     max_partitions integer DEFAULT 1)
RETURNS SETOF regclass LANGUAGE plpgsql VOLATILE SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    leaf regclass;
    done integer := 0;
BEGIN
    IF target IS NULL OR min_dead_fraction IS NULL OR NOT (min_dead_fraction > 0 AND min_dead_fraction <= 1)
       OR max_partitions IS NULL OR max_partitions < 1 THEN
        RAISE EXCEPTION 'expected a target, dead fraction in (0,1], and a positive partition limit'
            USING ERRCODE = '22023';
    END IF;
    FOR leaf IN
        WITH leaves AS (
            SELECT relid FROM pg_partition_tree(target) WHERE isleaf
            UNION SELECT target WHERE EXISTS (SELECT FROM pg_class WHERE oid = target AND relkind = 'r')
        )
        SELECT l.relid FROM leaves l CROSS JOIN LATERAL vexec_parquet.compaction_stats(l.relid) s
        WHERE s.dead_rows > 0 AND s.dead_rows::float8 / NULLIF(s.live_rows + s.dead_rows, 0) >= min_dead_fraction
        ORDER BY s.file_bytes * (s.dead_rows::float8 / NULLIF(s.live_rows + s.dead_rows, 0)) DESC, l.relid::oid
    LOOP
        IF vexec_parquet.compact_leaf(leaf, min_dead_fraction) THEN
            RETURN NEXT leaf;
            done := done + 1;
            EXIT WHEN done >= max_partitions;
        END IF;
    END LOOP;
END
$$;
