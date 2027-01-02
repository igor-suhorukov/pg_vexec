-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
--
-- vexec's SQL objects: what a person asks of it.  vexec stores no data, so
-- none of these holds any; each reads the running server.  Calling one where
-- vexec is not preloaded loads the library, which refuses (§1.2).

\echo Use "CREATE EXTENSION vexec" to load this file. \quit

-- The batch sources storage modules registered (vexec_source.h), each with
-- the table access method of this database it serves, and the optional
-- members it has: estimates for the cost model, aggregates answered from
-- its statistics, bounds -- a running sort's keys -- it passes units over by,
-- and dictionaries' identities, by which what vexec computes of a dictionary
-- holds for the batches it comes with.
CREATE FUNCTION sources(OUT source text, OUT access_method text,
                        OUT minor int4, OUT estimates bool, OUT aggregates bool,
                        OUT bounds bool, OUT dictionaries bool)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'vexec_sources'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- The batch sinks storage modules registered (vexec_sink.h), each with the
-- table access method of this database it serves: VecInsert writes a
-- table of one through its sink (§3.16).
CREATE FUNCTION sinks(OUT sink text, OUT access_method text, OUT minor int4)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'vexec_sinks'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- The exchange area (vexec.exchange_memory): its blocks in all, those free
-- now, and a block's bytes.  A parallel aggregation's partitions take blocks
-- of it before segments of their own, and give them back as the query ends
-- (pg_vector_executor.md §3.21, M1).
CREATE FUNCTION exchange_area(OUT blocks int4, OUT free int4, OUT block_bytes int8)
RETURNS record
AS 'MODULE_PATHNAME', 'vexec_exchange_area'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- The pool of long-lived parallel workers (vexec.pool_workers;
-- pg_vector_executor.md §3.28, F3): its workers up now, those idle and those
-- running a job, and the jobs this backend gave it since it started; NULLs
-- but the last where there is no pool.
CREATE FUNCTION pool(OUT workers int4, OUT idle int4, OUT running int4, OUT jobs int8)
RETURNS record
AS 'MODULE_PATHNAME', 'vexec_pool_info'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- The condition cache (pg_vector_executor.md §3.28, F7): its entries now,
-- the granules it kept and handed to sources to pass over since the server
-- started, and how often the full table was emptied; NULLs where none was
-- made (vexec.condition_cache_size 0).
CREATE FUNCTION condition_cache(OUT entries int4, OUT kept int8, OUT passed int8, OUT emptied int8)
RETURNS record
AS 'MODULE_PATHNAME', 'vexec_condition_cache'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- The columns statements have asked the device for (pg_vector_executor.md
-- §3.28, W20), of the session's database: each column's relation and
-- attribute, and its state -- asked, priced as the device keeps it; tried,
-- priced as kept by the statement after; kept, kept by the device since and
-- priced as kept whole.  A column the device keeps not is priced as kept
-- once a statement has asked for it (vexec.gpu_price_asked).
CREATE FUNCTION device_asked(OUT relation regclass, OUT attnum int2, OUT state text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'vexec_device_asked'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- How a batch holds a type: its class, its layout in the PostgreSQL format
-- and in the Arrow format, and every layout it can be held in.  The type is
-- named as SQL names it, typmod and all: 'numeric(10,2)'.
CREATE FUNCTION type_layouts(type text, OUT class text, OUT postgres text,
                             OUT arrow text, OUT layouts text[])
RETURNS record
AS 'MODULE_PATHNAME', 'vexec_type_layouts'
LANGUAGE C STRICT STABLE PARALLEL SAFE;

-- The built-in functions vexec runs as kernels, bound by their OIDs
-- (pg_vector_executor.md §3.7), with each kernel's family and whether it can
-- mark a row PostgreSQL's evaluator must compute.
CREATE FUNCTION kernels(OUT funcid oid, OUT function text, OUT family text,
                        OUT can_fail bool)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'vexec_kernel_list'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- The kernel packs registered in this server (vexec_kernels.h, §3.17): each
-- with the extension it serves, the versions of it its declarations were
-- written for, and how many it declares.
CREATE FUNCTION kernel_packs(OUT pack text, OUT extension text, OUT versions text[],
                             OUT declarations int4, OUT minor int4)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'vexec_kernel_packs'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- The functions of this database a call of which binds to a pack's
-- declaration now: the extension's own C function, of a version the pack
-- names, under its name and signature.
CREATE FUNCTION declared_calls(OUT funcid oid, OUT function text, OUT extension text,
                               OUT version text, OUT pack text, OUT declaration text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'vexec_declared_calls'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

-- A client's stream of Arrow record batches, which vexec's egress API began
-- in this session (§3.16): read once, by INSERT ... SELECT ... FROM
-- vexec.ingest_stream(handle) AS s(...), its column definition list naming
-- each column's type.  A session reads only its own streams.
CREATE FUNCTION ingest_stream(handle bigint) RETURNS SETOF record
	AS 'MODULE_PATHNAME', 'vexec_ingest_stream'
	LANGUAGE C VOLATILE STRICT PARALLEL UNSAFE ROWS 1000000;
GRANT USAGE ON SCHEMA @extschema@ TO PUBLIC;
