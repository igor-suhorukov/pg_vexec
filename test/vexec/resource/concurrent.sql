-- SPDX-License-Identifier: Apache-2.0
-- dblink is only a test client. Keep a real backend in a slot while
-- another tries to enter. Test cancellation and FATAL cleanup separately.
CREATE EXTENSION dblink;
SELECT format('host=%s port=%s dbname=postgres user=postgres',
              current_setting('unix_socket_directories'), current_setting('port')) AS conn \gset
SELECT dblink_connect('busy', :'conn');
SELECT pid AS busy_pid FROM dblink('busy','SELECT pg_backend_pid()') AS s(pid int) \gset
CREATE FUNCTION pg_temp.wait_live(target text, n bigint) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
    FOR i IN 1..500 LOOP
        IF EXISTS (SELECT FROM vexec_resource.memory() WHERE pool=target AND live_bytes=n) THEN
            RETURN;
        END IF;
        PERFORM pg_sleep(0.01);
    END LOOP;
    RAISE EXCEPTION 'pool % failed to reach % bytes', target, n;
END $$;
SELECT dblink_exec('busy','SET vexec_resource.pool=batch');
SELECT dblink_send_query('busy','SELECT resource_probe(4096), pg_sleep(20)');
SELECT pg_temp.wait_live('batch',4096);
SET vexec_resource.queue_timeout_ms=50;
SELECT pg_temp.expect_limit('TABLE totals','no free slot');
RESET vexec_resource.queue_timeout_ms;
SELECT pg_cancel_backend(:busy_pid);
SELECT * FROM dblink_get_result('busy',false) AS s(n int, slept text);
SELECT * FROM dblink_get_result('busy',false) AS s(n int, slept text);
SELECT pg_temp.idle();
SELECT dblink_exec('busy','SET vexec_resource.pool=interactive');
SELECT dblink_send_query('busy','SELECT resource_probe(65536), pg_sleep(20)');
SELECT pg_temp.wait_live('interactive',65536);
TABLE totals;
SET vexec_resource.pool=interactive;
SELECT pg_temp.expect_limit('SELECT resource_probe(1)','pool memory limit');
SELECT pg_terminate_backend(:busy_pid,5000);
SELECT dblink_disconnect('busy');
SELECT pg_temp.idle();
SELECT resource_probe(65536);
SET vexec_resource.pool=batch;
