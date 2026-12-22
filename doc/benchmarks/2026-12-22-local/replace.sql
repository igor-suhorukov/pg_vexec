\! cp /study/older.parquet /study/switch.parquet
CREATE TABLE source_swap(segment text) USING vexec_parquet WITH(location='/study/switch.parquet');
SET vexec.mode=auto;
SELECT vexec_parquet.prepare_codes('source_swap','segment');
PREPARE distinguish AS SELECT COUNT(DISTINCT segment) FROM source_swap;
EXECUTE distinguish;
EXPLAIN (ANALYZE,TIMING OFF) EXECUTE distinguish;
\! cp /study/newer.parquet /study/temp-swap.parquet && mv /study/temp-swap.parquet /study/switch.parquet
EXPLAIN (ANALYZE,TIMING OFF) EXECUTE distinguish;
EXECUTE distinguish;
DEALLOCATE distinguish;
DROP TABLE source_swap;
