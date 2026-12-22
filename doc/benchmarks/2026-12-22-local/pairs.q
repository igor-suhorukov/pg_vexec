direct|SELECT pid, count(distinct userid) n FROM pairs WHERE pid <> 1 GROUP BY pid ORDER BY n DESC LIMIT 10
q14code|SELECT pid, count(distinct userid) n FROM pairs WHERE pid <> 1 GROUP BY pid ORDER BY n DESC,pid LIMIT 10
negative|SELECT k,count(distinct v) n FROM other GROUP BY k ORDER BY n DESC,k LIMIT 20
all|SELECT k,count(distinct v) n FROM other GROUP BY k
low|SELECT lo,count(distinct v) n FROM other GROUP BY lo
!mem|SET work_mem='1MB'|SET work_mem='1MB'
spill|SELECT k,count(distinct v) n FROM other GROUP BY k ORDER BY n DESC,k LIMIT 20
