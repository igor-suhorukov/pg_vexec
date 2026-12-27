-- SPDX-License-Identifier: Apache-2.0
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_resource;
CREATE EXTENSION dblink;
CREATE FUNCTION public.resource_probe(integer) RETURNS integer
    AS :'library','resource_probe' LANGUAGE C STRICT VOLATILE;
CREATE FUNCTION pg_temp.check_leaf(leaf text, pid int DEFAULT pg_backend_pid())
RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE path text := pg_read_file('/proc/' || pid || '/cgroup', 0, 4096);
BEGIN
    ASSERT position('/' || leaf || chr(10) IN path)>0, path;
    RETURN true;
END $$;

-- Only the executor running the instrumented work should be moved.
SET vexec_resource.pool=batch;
SELECT pg_temp.check_leaf('baseline');
CREATE FUNCTION pg_temp.work() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
    PERFORM resource_probe(64);
    PERFORM pg_temp.check_leaf('batch');
    FOR i IN 1..20 LOOP
        PERFORM sum(sin(n)) FROM generate_series(1,200000) n;
        EXIT WHEN (SELECT cpu_throttled>0 FROM vexec_resource.cgroups() WHERE pool='batch');
    END LOOP;
END $$;
SELECT pg_temp.work();
SELECT pg_temp.check_leaf('baseline');
SELECT * FROM vexec_resource.cgroups();
DO $$ BEGIN
    ASSERT (SELECT cpu_throttled>0 AND memory_current>=0 AND oom_kills=0
            FROM vexec_resource.cgroups() WHERE pool='batch');
END $$;

-- FETCH must rejoin the pinned leaf even if the second row allocates nothing.
BEGIN;
DECLARE held NO SCROLL CURSOR FOR
    SELECT CASE WHEN i=1 THEN resource_probe(1) ELSE 0 END, pg_temp.check_leaf('batch')
    FROM generate_series(1,3) i;
FETCH 1 FROM held;
SELECT pg_temp.check_leaf('baseline');
SET LOCAL vexec_resource.pool=interactive;
FETCH 1 FROM held;
CLOSE held;
COMMIT;
SELECT pg_temp.check_leaf('baseline');

-- Force the scan into a worker and verify its own membership after admission.
SET vexec.mode=off;
CREATE TABLE inputs AS SELECT i FROM generate_series(1,20000) i;
ALTER TABLE inputs SET (parallel_workers=2);
ALTER FUNCTION resource_probe(integer) PARALLEL SAFE;
CREATE FUNCTION worker_check(leader int) RETURNS integer LANGUAGE plpgsql
VOLATILE PARALLEL SAFE AS $$
BEGIN
    PERFORM resource_probe(64);
    ASSERT pg_backend_pid()<>leader;
    ASSERT position('/batch' || chr(10) IN pg_read_file('/proc/self/cgroup',0,4096))>0;
    RETURN 1;
END $$;
SET max_parallel_workers_per_gather=2;
SET min_parallel_table_scan_size=0;
SET parallel_setup_cost=0;
SET parallel_tuple_cost=0;
SET parallel_leader_participation=off;
SELECT pg_backend_pid() AS leader \gset
SELECT sum(CASE WHEN i%100=0 THEN worker_check(:leader) ELSE 0 END) FROM inputs;
RESET max_parallel_workers_per_gather;
RESET vexec.mode;
SELECT pg_temp.check_leaf('baseline');

-- Fail closed when the administrator has not configured the required quota.
SET vexec_resource.pool=interactive;
DO $$ BEGIN
    BEGIN
        PERFORM resource_probe(1);
        RAISE EXCEPTION 'unlimited CPU accepted';
    EXCEPTION WHEN object_not_in_prerequisite_state THEN
        ASSERT position('cpu.max' IN SQLERRM)>0;
    END;
END $$;
SELECT pg_temp.check_leaf('baseline');
RESET vexec_resource.pool;
SELECT resource_probe(1), pg_temp.check_leaf('baseline');

-- Observe the process from a second connection before and after cancellation.
SELECT dblink_connect('busy', format('host=%s port=%s dbname=postgres user=postgres',
    current_setting('unix_socket_directories'), current_setting('port')));
SELECT pid FROM dblink('busy','SELECT pg_backend_pid()') AS s(pid int) \gset
SELECT dblink_exec('busy','SET vexec_resource.pool=batch');
SELECT dblink_send_query('busy','SELECT resource_probe(4096), pg_sleep(20)');
DO $$ BEGIN
    FOR i IN 1..500 LOOP
        EXIT WHEN (SELECT live_bytes=4096 FROM vexec_resource.memory() WHERE pool='batch');
        PERFORM pg_sleep(0.01);
    END LOOP;
END $$;
SELECT pg_temp.check_leaf('batch', :pid);
SELECT pg_cancel_backend(:pid);
SELECT * FROM dblink_get_result('busy',false) AS s(n int, slept text);
SELECT * FROM dblink_get_result('busy',false) AS s(n int, slept text);
SELECT pg_temp.check_leaf('baseline', :pid);
SELECT dblink_disconnect('busy');
DO $$ BEGIN
    ASSERT NOT EXISTS (SELECT FROM vexec_resource.status() WHERE active<>0 OR waiting<>0);
    ASSERT NOT EXISTS (SELECT FROM vexec_resource.memory() WHERE reserved_bytes<>0 OR live_bytes<>0);
END $$;
\echo 'PASS cgroup v2 placement, CPU throttling, cursor reentry, parallel workers, missing quota and cancellation'
