!key|SET vexec.mode=auto|SET maintenance_work_mem='1GB'; SELECT vexec_parquet.verify_unique('hits','watchid')
Q33ordered|SELECT WatchID, ClientIP, COUNT(*) AS c, SUM(IsRefresh), AVG(ResolutionWidth) FROM hits GROUP BY WatchID, ClientIP ORDER BY c DESC,1,2 LIMIT 10;
