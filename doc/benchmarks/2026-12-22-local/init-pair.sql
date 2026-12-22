CREATE TABLE pairs(pid integer NOT NULL, UserID bigint NOT NULL) USING vexec_parquet WITH (location='/study/pairs.parquet',parallel_workers=16);
CREATE TABLE other(k integer,v bigint, lo integer) USING vexec_parquet WITH (location='/study/other.parquet',parallel_workers=4);
ANALYZE pairs;
ANALYZE other;
