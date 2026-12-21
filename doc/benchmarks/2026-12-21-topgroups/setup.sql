SET vexec.mode=off;
CREATE UNLOGGED TABLE count_input WITH(parallel_workers=7) AS
SELECT i,CASE WHEN i%100=0 THEN NULL ELSE ((i::bigint*7919)%150000-75000)::int END k,
       CASE WHEN i%8=0 THEN 'hot-' || (i%80)::text ELSE 'row-' || md5(i::text) END t
FROM generate_series(1,3000000) i;
ALTER TABLE count_input ALTER i SET (n_distinct=100000), ALTER t SET (n_distinct=100000);
VACUUM ANALYZE count_input;
