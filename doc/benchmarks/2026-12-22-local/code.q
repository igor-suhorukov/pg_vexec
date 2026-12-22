!prep|SET maintenance_work_mem='1GB'|SET maintenance_work_mem='1GB'; SELECT vexec_parquet.prepare_codes('hits','url')
Q34|SELECT URL, COUNT(*) AS c FROM hits GROUP BY URL ORDER BY c DESC LIMIT 10
Q35|SELECT 1, URL, COUNT(*) AS c FROM hits GROUP BY 1, URL ORDER BY c DESC LIMIT 10
!phrase|SET vexec.mode=auto|SELECT vexec_parquet.prepare_codes('hits','searchphrase')
Q06|SELECT COUNT(DISTINCT SearchPhrase) FROM hits
