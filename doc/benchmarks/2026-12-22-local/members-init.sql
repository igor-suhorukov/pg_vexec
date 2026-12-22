CREATE TABLE members(category text,skewed text,narrow text,uid bigint,member bigint,repeated bigint)
USING vexec_parquet WITH (location='/study/members.parquet',parallel_workers=16);
ANALYZE members;
