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
