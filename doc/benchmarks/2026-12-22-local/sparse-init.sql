CREATE TABLE categories(category text,skewed text,narrow text,uid bigint,repeated bigint)
USING vexec_parquet WITH (location='/study/categories.parquet',parallel_workers=16);
ANALYZE categories;
