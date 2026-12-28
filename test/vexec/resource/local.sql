-- SPDX-License-Identifier: Apache-2.0
CREATE EXTENSION vexec;
CREATE FUNCTION public.resource_probe(integer) RETURNS integer
    AS :'library','resource_probe' LANGUAGE C STRICT VOLATILE;
SET vexec.mode=off;
CREATE TABLE sales AS SELECT i, md5(i::text) AS val FROM generate_series(1,40000) i;
ANALYZE sales;
CREATE VIEW totals AS SELECT sum(i) AS n, sum(length(val)) AS size FROM sales;
SET vexec.mode=force;
\if :no_provider
DO $$
BEGIN
    ASSERT (SELECT n=800020000 AND size=1280000 FROM totals);
    ASSERT resource_probe(1024)=1024;
END $$;
\echo 'PASS single node without a provider'
CREATE FUNCTION public.install_probe() RETURNS void
    AS :'library','resource_probe_install' LANGUAGE C VOLATILE;
SELECT install_probe();
DO $$
BEGIN
    BEGIN
        PERFORM * FROM totals;
        RAISE EXCEPTION 'replacement provider did not see the batch';
    EXCEPTION WHEN configuration_limit_exceeded THEN
        ASSERT SQLERRM='probe buffer too large';
    END;
    ASSERT resource_probe(1024)=1024;
END $$;
\echo 'PASS replacement local provider'
\quit
\endif

CREATE EXTENSION vexec_resource VERSION '0.1';
ALTER EXTENSION vexec_resource UPDATE;
DO $$ BEGIN
    ASSERT (SELECT count(*)=3 AND bool_and(controllers='' AND cpu_throttled IS NULL
            AND memory_current IS NULL) FROM vexec_resource.cgroups());
END $$;
SET vexec_resource.pool=batch;
CREATE FUNCTION pg_temp.idle() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
    ASSERT NOT EXISTS (SELECT FROM vexec_resource.status() WHERE active<>0 OR waiting<>0);
    ASSERT NOT EXISTS (SELECT FROM vexec_resource.memory() WHERE reserved_bytes<>0 OR live_bytes<>0);
END $$;
CREATE FUNCTION pg_temp.expect_limit(query text, reason text) RETURNS void LANGUAGE plpgsql AS $$
BEGIN
    BEGIN
        EXECUTE query;
    EXCEPTION WHEN configuration_limit_exceeded OR insufficient_resources THEN
        IF position(reason IN SQLERRM)=0 THEN RAISE; END IF;
        RETURN;
    END;
    RAISE EXCEPTION 'expected %', reason;
END $$;

-- Exclude ordinary plans and plain EXPLAIN. Count one slot for all
-- operators of a query. Repeated resets must return buffer capacity.
EXPLAIN (COSTS OFF) TABLE totals;
SELECT 1;
SET vexec.mode=off;
TABLE totals;
DO $$ BEGIN ASSERT (SELECT completed=0 FROM vexec_resource.status() WHERE pool='batch'); END $$;
SET vexec.mode=force;
TABLE totals;
DO $$
BEGIN
    ASSERT (SELECT completed=1 FROM vexec_resource.status() WHERE pool='batch');
    ASSERT (SELECT batch_bytes>peak_bytes AND arena_bytes>0 AND peak_bytes>0
            FROM vexec_resource.memory() WHERE pool='batch');
END $$;
SET vexec.batch_format=arrow;
DO $$ BEGIN ASSERT (SELECT n=800020000 AND size=1280000 FROM totals); END $$;
SELECT pg_temp.idle();
SET vexec_resource.max_memory_kb=1;
SELECT resource_probe(1024);
SELECT pg_temp.expect_limit('SELECT resource_probe(1025)', 'query memory limit');
SELECT pg_temp.expect_limit('TABLE totals','query memory limit');
SELECT pg_temp.idle();
RESET vexec_resource.max_memory_kb;
DO $$
BEGIN
    BEGIN
        PERFORM resource_probe(-1);
        RAISE EXCEPTION 'invalid request succeeded';
    EXCEPTION WHEN internal_error THEN
        ASSERT position('invalid memory alloc request size' IN SQLERRM)>0;
    END;
END $$;
SELECT pg_temp.idle();
SET vexec_resource.pool=interactive;
SELECT resource_probe(65536);
SELECT pg_temp.expect_limit('SELECT resource_probe(65537)', 'pool memory limit');
DO $$
BEGIN
    ASSERT (SELECT peak_bytes=65536 AND denied=1 FROM vexec_resource.memory() WHERE pool='interactive');
END $$;
SELECT pg_temp.idle();

-- A portal owns one slot across fetches. Its policy survives a pool change.
SET vexec_resource.pool=batch;
BEGIN;
DECLARE held NO SCROLL CURSOR FOR SELECT resource_probe(1024) FROM generate_series(1,3);
FETCH 1 FROM held;
DO $$
BEGIN
    ASSERT (SELECT active=1 FROM vexec_resource.status() WHERE pool='batch');
    ASSERT (SELECT live_bytes=1024 FROM vexec_resource.memory() WHERE pool='batch');
END $$;
SELECT pg_temp.expect_limit('SELECT resource_probe(1)', 'no free slot');
SET LOCAL vexec_resource.pool=interactive;
FETCH 1 FROM held;
DO $$ BEGIN ASSERT (SELECT live_bytes=2048 FROM vexec_resource.memory() WHERE pool='batch'); END $$;
CLOSE held;
COMMIT;
SELECT pg_temp.idle();

-- A suspended exchange cannot lend its admission to a different EState.
CREATE FUNCTION public.resource_ticket() RETURNS integer
    AS :'library','resource_ticket' LANGUAGE C VOLATILE;
BEGIN;
DECLARE exchanged NO SCROLL CURSOR FOR
    SELECT resource_probe(32),resource_ticket() FROM generate_series(1,3);
FETCH 1 FROM exchanged;
SELECT pg_temp.expect_limit('SELECT resource_probe(1)', 'no free slot');
FETCH 1 FROM exchanged;
CLOSE exchanged;
COMMIT;
SELECT pg_temp.idle();

-- The nested executor shares its caller's memory limit and admission.
CREATE FUNCTION pg_temp.nested() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
    RETURN resource_probe(512);
END $$;
SET vexec_resource.max_memory_kb=1;
SELECT resource_probe(512), pg_temp.nested();
SELECT pg_temp.expect_limit('SELECT resource_probe(513),pg_temp.nested()', 'query memory limit');
RESET vexec_resource.max_memory_kb;
SELECT pg_temp.idle();
CREATE ROLE limited;
DO $$ BEGIN
    ASSERT NOT has_function_privilege('limited','vexec_resource.cgroups()', 'execute');
    ASSERT has_function_privilege('pg_monitor','vexec_resource.cgroups()', 'execute');
END $$;
SET ROLE limited;
DO $$
BEGIN
    BEGIN
        SET vexec_resource.pool=batch;
        RAISE EXCEPTION 'unprivileged user changed the pool';
    EXCEPTION WHEN insufficient_privilege THEN NULL;
    END;
    BEGIN
        SET vexec_resource.max_memory_kb=0;
        RAISE EXCEPTION 'unprivileged user changed the budget';
    EXCEPTION WHEN insufficient_privilege THEN NULL;
    END;
END $$;
RESET ROLE;
\ir concurrent.sql
\ir spill.sql

-- A parallel worker does not need a second admission slot.
ALTER TABLE sales SET (parallel_workers=2);
SET min_parallel_table_scan_size=0;
SET parallel_setup_cost=0;
SET parallel_tuple_cost=0;
SET max_parallel_workers_per_gather=2;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) TABLE totals;
DO $$ BEGIN ASSERT (SELECT n=800020000 AND size=1280000 FROM totals); END $$;
SET max_parallel_workers_per_gather=0;
SELECT pg_temp.idle();
\ir adapters.sql
SELECT pg_temp.idle();
SELECT * FROM vexec_resource.memory();
\echo 'PASS single-node vexec_resource'
