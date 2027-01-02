# Profiling pg_vexec batch execution

Set `vexec.profile_work = on` in the benchmark session before starting the
statement. Keep the SQL and data unchanged. Enable per-node reporting and
`pg_otel_probe.plan_worker_spans` when recording a parallel plan. The setting
defaults to off and is sampled when a vector node starts. It adds CPU clock
reads per batch and bookkeeping inside the executor. Repeat the timing run
with profiling and telemetry disabled before accepting a performance change.

These integer attributes use the `vexec.` prefix. They are local to the
participant. Sum the leader's and each worker's counters once. PostgreSQL
node row counts already include worker contributions.

| Attribute | What it measures |
|---|---|
| `heap_examined` | Visible tuples considered by the direct heap reader, including those rejected before materialization. |
| `columns_deformed` | Projected attribute positions on accepted heap rows, including nulls. This excludes the tuple header, extra attributes walked and synthetic TIDs. |
| `reject_*` | Rows removed by the first failing heap check of each kind. The suffixes are `int`, `bytes`, `param_bytes`, `like`, `null`, `int_set`, `bytes_set`, `int_like` and `mod`. Only positive counts are emitted. |
| `batch_reuses`, `heap_rows_avoided` | Replays of a retained scan batch and the input rows plus prefilter rejections those replays avoided visiting again. |
| `copy_bytes` | Bytes copied in `vexec_varlena_copy`, including cstrings and external pointers. For a short value expanded to a four-byte header, this counts just the copied payload. |
| `short_expanded` | Short headers expanded during those copies. |
| `toast_fetches`, `toast_decompressions` | On-disk values fetched and compressed values decompressed in batch conversion, export and numeric decoding. A compressed external value can count in both. |
| `hash_probes`, `hash_collisions` | Bucket probes and rejected chain entries from hash mismatches or failed simple key comparisons, including the text slot path. Direct and dense lookups bypass these counters. |
| `join_rejected` | The hash join's join-filter rejection count. |
| `sort_rows` | Input rows in each VecSort build and each actual window sort, including the final tuplesort after spilling. Rewinding retained results does not sort them again. |
| `partition_probes`, `partition_cache_hits` | Window partition table lookups and lookups avoided by the batch cache. Rebuilding spilled partitions can revisit rows. Rows routed directly to a file bypass the table. |
| `batch_to_slot_rows`, `slot_to_batch_rows` | Explicit conversions in VecSort, VecWindowHashAgg and VecAgg, in either direction. Includes spill processing and output conversions. Direct vector transfers, zero-column counts and plain slot copies do not count. |
| `agg_scalar_calls` | Calls through VecAgg's scalar transition or combine path after strictness and initialization checks. Several aggregates can contribute calls on one row. Specialized batch paths and expression fallback are separate. |
| `cpu_us` | Backend user and system CPU microseconds inside batch production. Nested profiled batches are subtracted. Native descendants and other work inside the scope are included. |
| `allocated_bytes` | Cumulative requested batch vector and buffer bytes and arena backing chunks. This does not track peak memory or every backend allocation. |

Some paths bypass the batch scopes or heap reader. Treat absent attributes as
unknown. Check `pg_otel_probe.report_incomplete` for truncated reports and
watch for missing worker spans. Use a probe revision with additive worker
merging for these counters if a worker index is reused across launches.

For selective scans compare cost per `heap_examined` and per `rows_in`
separately. An early check can greatly reduce materialized rows while
leaving the number examined unchanged. PostgreSQL's `nfiltered1` already
includes heap prefilter rejections. Adding them again would double count.
