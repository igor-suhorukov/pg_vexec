\timing
SET maintenance_work_mem='1GB';
SELECT vexec_parquet.prepare_like('hits','url','%google%');
SELECT vexec_parquet.prepare_lengths('hits','url');
SELECT vexec_parquet.prepare_codes('hits','searchphrase');
