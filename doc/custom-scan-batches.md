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
The reader copies the optional visibility bitmap before it trims a
batch for a limit. The producer can share that bitmap with other
readers and keep it read-only.

For a top-level `FETCH FIRST ... WITH TIES` on a registered scan,
a vector sort or a streaming window with a simple column projection,
the Arrow receiver keeps the boundary row's sort keys across batches.
PostgreSQL's equality program for the limit compares the next keys,
including hidden sort
columns and NULL groups. Bind-time bounds and nested limits with ties
use PostgreSQL's regular tuple interface.

When a vector hash join, blocking aggregate or sort consumes a registered
scan, the planner can insert `VecBatchInput`. It passes through a simple
list of columns and leaves the original scan in the plan. It avoids
prefetching on a hash probe under LIMIT or inside another query level.
Disabling `vexec.enable_scan` keeps the ordinary child interface.

An ordered subquery can feed `StreamingWindow` through the same reader.
Only plain references can cross a subquery or result projection. The
planner checks their positions, types and collations after PostgreSQL
has pruned unused columns. It retains filters, computed targets and
security barriers on their normal paths. In auto mode the window's own
CPU cost bounds the estimated saving. Look for `VecBatchInput` with
target `window input` in `EXPLAIN (VEXEC, FORMAT JSON)`.

An outer LIMIT can bound the reader's requests, including the offset.
The window carries peer keys, text for lag and frame state across
successive batches. A `VecWindowHashAgg` below the window consumes the
complete input and can spill. `Window Input` and `Window Batches` report
the window's own input, which may differ from the scan's batch count
after partitioning.

A reader may set `VexecCustomRoutine.whole_frames` when each call can
return the rest of the first frame without fetching a second frame or
evaluating more expressions. The adapter still respects the initial
request for OFFSET and LIMIT. If the parent asks for more peers, the
adapter can take all remaining lanes of a frame up to the batch size.
`Peer frame reads` in verbose execution plans counts these extra
requests, including a possible final end-of-stream check. Older readers
and readers without that guarantee continue one row at a time.

In `EXPLAIN (ANALYZE, VERBOSE)`, check `Custom Input` for `columns` or
`slots`. A runtime refusal takes the slot path before consuming any input.
`Input Rows Read` counts physical rows. `Borrowed Batches` counts batches
with a buffer owner, which can also include a loan from a spill file.

## Estimating a column input

Publish an optional `VexecCustomPathRoutine` with
`vexec_custom_path_publish` for the corresponding path methods. Return
true from `columns` for paths whose result the scan normally exposes in
batches. Keep the transport and decoding charges in the path's cost. On
an eligible input, the parent omits the cost of packing PostgreSQL slots.
It gives no credit for emitting rows unless the child is a vector path
that explicitly charged for that work. Inspect `Rows In Cost` in
`EXPLAIN (VEXEC, FORMAT JSON)` to see the sum for all inputs.

The planner checks query shape, parameters, projection and early stopping.
A missing estimator leaves the full packing cost in place. Execution
checks the scan methods and actual column layouts independently.

## Pricing a remote vector hash join

An extension planning SQL for another PostgreSQL backend can look up
`vexec_hash_model()` in [vexec_hashjoin.h](../include/vexec_hashjoin.h).
Pass the join type, every strict hash equality operator and the actual
comparison collations to `rates`. Use OIDs from the planning server.
When either lookup or pricing fails, retain the ordinary cost estimate.

For one worker, charge setup once, the hash rate on both inputs and
the tuple rate on the build and result rows. Only operators with a
bound kernel get the vector operator factor. `build_bytes` uses the
same chunk sizes, keys and bucket array as the executor. Compare the
estimate with that worker's memory budget and account for spill I/O.
Transport, additional predicates and conversions are separate charges.
The worker still chooses its own physical plan and checks eligibility.

## Checking local inputs in a mixed plan

A snapshot coordinator can call `vexec_inspect_local_plan(scan, &extra)`
from [vexec_custom.h](../include/vexec_custom.h) after planning. A positive
answer identifies the node's inputs by its scan relation and ordinary
left and right children. Walk all of them and check the target list,
qualifications, custom scan target list, custom expressions and the
additional borrowed expressions returned through `extra`. The latter
include aggregate arguments and filters stored in private plan data.

The check uses registered method pointers and reads no rows. It declines
nodes with hidden fallback plans, late heap fetches or unsupported
operators. Callers still validate the snapshot, relation types, permissions
and expression semantics themselves. A missing provider returns false.
