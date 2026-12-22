!like|SET vexec.mode=auto|SELECT vexec_parquet.prepare_like('hits','url','%google%')
Q21|SELECT COUNT(*) FROM hits WHERE URL LIKE '%google%'
other|SELECT COUNT(*) FROM hits WHERE URL LIKE '%wikipedia%'
!length|SET vexec.mode=auto|SELECT vexec_parquet.prepare_lengths('hits','url')
sum|SELECT sum(length(url)) FROM hits
avg|SELECT avg(length(url)) FROM hits
