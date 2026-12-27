# Single-node resource management for pg_vexec

`vexec_resource` 0.2 lets an administrator limit concurrent work and
instrumented buffer memory on vanilla PostgreSQL 19. A dashboard can keep
its own capacity while clustering jobs run in a separate pool. The provider
uses PostgreSQL dynamic shared memory, condition variables and memory
context callbacks. It runs without a distributed engine, an external
scheduler, etcd, cgroups or changes to PostgreSQL.

## Install

Build from the checkout root with the server's PGXS and a C compiler.

```sh
export PG_CONFIG=/usr/local/pgsql/bin/pg_config
make -j8 PG_CONFIG="$PG_CONFIG" EXTENSIONS="vexec vexec_resource"
make PG_CONFIG="$PG_CONFIG" EXTENSIONS="vexec vexec_resource" install
```

Rebuild any optional adapters you use from the same checkout to include
their new allocation sites. Preserve other preloads and restart PostgreSQL
after installing the libraries. For example, a reporting server might use
these values in `postgresql.conf`.

```ini
shared_preload_libraries = 'vexec,vexec_resource'
vexec.mode = 'auto'
vexec_resource.interactive_slots = 8
vexec_resource.interactive_memory_kb = '1GB'
vexec_resource.batch_slots = 2
vexec_resource.batch_memory_kb = '4GB'
```

Start with unlimited settings to observe peaks before choosing caps.
Install the SQL functions in each database where monitoring is needed.
For an existing 0.1 installation use `ALTER EXTENSION vexec_resource UPDATE`
after the restart. Preloading activates the policy across databases even
where the SQL functions have yet to be installed.

```sql
CREATE EXTENSION IF NOT EXISTS vexec;
CREATE EXTENSION vexec_resource;

-- Examples for existing login roles. Reconnect to apply defaults.
ALTER ROLE dashboard SET vexec_resource.pool = 'interactive';
ALTER ROLE dashboard SET vexec_resource.max_memory_kb = '128MB';
ALTER ROLE dashboard SET vexec_resource.queue_timeout_ms = '250ms';
ALTER ROLE training SET vexec_resource.pool = 'batch';
ALTER ROLE training SET vexec_resource.max_memory_kb = '2GB';
ALTER ROLE training SET vexec_resource.queue_timeout_ms = '5s';

SELECT * FROM vexec_resource.status();
SELECT * FROM vexec_resource.memory();
SELECT pid, usename FROM pg_stat_activity WHERE wait_event = 'VexecResourceSlot';
```

## Policy and lifetime

All numeric defaults are zero. This permits unlimited slots or bytes and
selects immediate rejection for a busy pool. The three pools are
`default`, `interactive` and `batch`. Each has independent capacity across
all databases of the same PostgreSQL instance.

| Setting under `vexec_resource.` | Effect |
| --- | --- |
| `<pool>_slots` | Simultaneous admissions. Reloadable by the server administrator. |
| `<pool>_memory_kb` | Shared limit on live and pending bytes for that pool, including parallel workers. Reloadable. Existing buffers survive a decrease. New reservations must fit. |
| `pool` | Select a pool, initially `default`. Login defaults apply on connection. `SET ROLE` leaves them unchanged. |
| `max_memory_kb` | Live byte limit per executor. Each PostgreSQL parallel worker has its own executor allowance. Use the shared pool limit to bound their combined instrumented memory. |
| `queue_timeout_ms` | Cancellable wait for admission, at most 60 seconds. A backend already holding a slot in the pool cannot wait for itself. |
| `max_shards`, `max_exchange_kb` | Optional IPC callers only. Limit fan-out and cumulative message payload per call. |

Session settings require administrator privileges unless explicitly
delegated. Keep waits short because SQL may already hold locks. A busy
pool raises `insufficient_resources` after the configured wait. A memory
denial raises `configuration_limit_exceeded` before allocating that buffer.

The [executor hooks](../vexec/egress/run.c) establish the outer SQL
statement during start, run and finish. The first instrumented allocation
takes a slot and pins its pool and executor allowance. Subsequent operators,
nested SPI and repeated fetches share the admission. A suspended cursor
retains it until executor teardown. Plain EXPLAIN and statements using
only ordinary PostgreSQL allocations take no slots. Instrumented ML
functions can consume memory even with `vexec.mode = off`.

The provider reserves capacity under a pool lock, drops the lock before
calling PostgreSQL's allocator, and confirms or cancels the reservation.
A context reset or deletion returns the charge. A retained buffer keeps
its charge even if its executor has already finished. The backend exit
callback reclaims any remaining slots and bytes on a fatal disconnect.

## What is measured

| Cumulative allocation counter | Covered paths |
| --- | --- |
| `batch_bytes` | [Batch columns and aligned buffers](../vexec/batch/batch.c), including copies made by vector operators in native and Arrow layouts |
| `arena_bytes` | Variable-length arena chunk capacity, including unused space within a chunk |
| `parquet_bytes` | [Parquet and Iceberg batch output](../vexec_parquet/src/vexec.c), including copied values, offsets, validity masks, dictionary codes and row IDs |
| `duckdb_bytes` | [DuckDB output batches](../vexec_duckdb/scan.c), including converted values, visibility masks and row IDs |
| `ml_bytes` | [K-means and HDBSCAN table input matrices](../vexec_cluster/src/fit.c), [K-means centers and accumulators](../vexec_cluster/src/kmeans.c) and [pgvector batch top-k heaps](../vexec_pgvector/src/batch_topk.c) |

Borrowed views add no second charge. When a tracked clustering matrix
grows, the old and new copies count together until the copy completes.
The counters exclude PostgreSQL executor overhead, uninstrumented operator
state, tuplestores, external Arrow and DuckDB engine allocations, ML
library internals and GPU memory. Leave headroom for them. These controls
cannot cap total backend RSS or enforce CPU or I/O quotas. A budget denial
does not automatically spill a query.

`memory()` reports each pool's configured byte limit, outstanding
reservations, live bytes, peak simultaneous live bytes, denied allocations
and the cumulative counters above. Ten independent 1 MiB allocations
freed in sequence add 10 MiB to a cumulative counter with a 1 MiB peak.
`status()` reports active and waiting admissions, rejections, completions,
failures and cumulative IPC payload. Both functions are available to
the owner and `pg_monitor`. Counters reset when PostgreSQL restarts.

## Write a replacement plugin

Use [vexec_resource.h](../../include/vexec_resource.h), installed under
`$(pg_config --includedir-server)/extension/vexec`. Publish a static
`VexecLocalResources` with `vexec_local_resource_publish` in `_PG_init`.
The rendezvous name is `vexec/local_resource_v1`. Preload one local policy
per server. The [test provider](../../test/vexec/resource/probe.c) shows
the complete interface without a distributed engine.

- `enter` receives the executing query. Returning true requests a matching
  `leave`, including on errors. The reference provider returns false for
  nested work and keeps the outer query active.
- `leave` clears the current execution scope. The executor may resume on a
  subsequent fetch. This callback must be safe during error unwinding.
- `allocate` returns memory in the requested PostgreSQL context with the
  given size, alignment and flags. A zero alignment requests ordinary
  PostgreSQL alignment. Preserve error handling and release any reservations
  on failure. Consumers use `vexec_buffer_alloc` only for buffers released
  by context reset or deletion. Individual `pfree` and `repalloc` need a
  separate lifetime protocol.

The original `vexec/resource_v1` call interface remains independent. Its
`acquire`, `charge` and `release` callbacks admit calls, count IPC metadata
and body bytes, then release the ticket on success or error. Senders never
queue. A local policy can omit this interface entirely.

## Verification

Run as a non-root user with the extensions installed. The disposable
server uses the PostgreSQL `dblink` contrib extension for concurrent test
sessions. The probe compiles against the installed header.

```sh
export PG_BINDIR="$("$PG_CONFIG" --bindir)"
test/vexec/resource/run.sh
WITHOUT_PROVIDER=1 test/vexec/resource/run.sh
```

The first run checks upgrade, exact limits, allocator errors, nested SQL,
cursor lifetime, role restrictions, concurrent pool capacity, cancellation,
backend termination and parallel execution. The second checks ordinary
operation and a local-only replacement provider. Enable any installed
adapters independently. The Parquet case uses PyArrow to create a local
Iceberg snapshot.

```sh
WITH_PARQUET=1 VPQ_PYTHON=/opt/arrow/bin/python WITH_DUCKDB=1 \
  WITH_CLUSTER=1 WITH_PGVECTOR=1 test/vexec/resource/run.sh
```
