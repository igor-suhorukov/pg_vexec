# Reading PostgreSQL CustomScan results as columns

An extension can publish a static `VexecCustomRoutine` from
[vexec_custom.h](../include/vexec_custom.h) with `vexec_custom_publish`.
Its methods pointer identifies the scan. The Arrow receiver checks every
input before reading the first batch. If a scan declines, PostgreSQL
retains its ordinary row interface.

The callback supplies the final projected result in target-list order,
including junk columns. Each request uses a one-based output position
and a mask of supported layouts. Keep any borrowed buffers alive through
`vexec_fdw_borrow`, including when a caller stops at a LIMIT. The scan
retains responsibility for security checks, snapshots and rescan.

When a vector hash join, blocking aggregate or sort consumes a registered
scan, the planner can insert `VecBatchInput`. It passes through a simple
list of columns and leaves the original scan in the plan. It avoids
prefetching on a hash probe under LIMIT or inside another query level.
Disabling `vexec.enable_scan` keeps the ordinary child interface.

In `EXPLAIN (ANALYZE, VERBOSE)`, check `Custom Input` for `columns` or
`slots`. A runtime refusal takes the slot path before consuming any input.
`Input Rows Read` counts physical rows. `Borrowed Batches` counts batches
with a buffer owner, which can also include a loan from a spill file.
