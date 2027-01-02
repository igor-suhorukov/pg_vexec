/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_FDW_H
#define VEXEC_FDW_H

#include "fmgr.h"
#include "foreign/fdwapi.h"

/* Optional FDW interface. Publish a static descriptor from the handler
 * or _PG_init. The FDW retains its own scan state and pushed conditions.
 * BeginForeignScan, ReScanForeignScan and EndForeignScan run as usual.
 * next() replaces IterateForeignScan only for simple projected base scans.
 * Fill each requested attribute in order, including duplicates. Each array
 * has room entries. NULL flags start clear. Return the row count (zero at
 * EOF), even when ncols is zero. By-reference values must survive until
 * the next call. Return -1 on the first call only to use row iteration
 * without advancing the cursor. Callbacks run in a per-batch context. */
typedef struct VexecFdwColumn
{
	AttrNumber	attnum;
	Datum	   *values;
	bool	   *nulls;
} VexecFdwColumn;

typedef struct VexecFdwRoutine
{
	uint32		size;
	IterateForeignScan_function iterate;
	int			(*next) (ForeignScanState *scan, int room, int ncols, VexecFdwColumn *columns);
} VexecFdwRoutine;

/* Key by the loaded function, independent of wrapper names and databases. */
static inline const VexecFdwRoutine **
vexec_fdw_slot(IterateForeignScan_function iterate)
{
	char		slot[64];

	snprintf(slot, sizeof(slot), "vexec/fdw_v1/%p", (void *) iterate);
	return (const VexecFdwRoutine **) find_rendezvous_variable(slot);
}

static inline void
vexec_fdw_publish(const VexecFdwRoutine *routine)
{
	const VexecFdwRoutine **slot = vexec_fdw_slot(routine->iterate);

	if (*slot && *slot != routine)
		elog(ERROR, "duplicate batch reader for foreign scan");
	*slot = routine;
}

static inline const VexecFdwRoutine *
vexec_fdw_lookup(const FdwRoutine *fdw)
{
	const VexecFdwRoutine *r = *vexec_fdw_slot(fdw->IterateForeignScan);

	return r && r->size >= sizeof(*r) && r->iterate == fdw->IterateForeignScan &&
		r->next ? r : NULL;
}
/* Version 2. The executor supplies the column array and the allowed
 * layout mask for each attribute. Fill the array in request order.
 * Return physical rows (selection is optional), 0 for EOF or -1 before
 * consuming any input to decline. Allocate in CurrentMemoryContext.
 * All values, including invisible rows, must be valid for their layout. */
#include "vexec_source.h"

typedef struct VexecFdwRequest
{
	AttrNumber	attnum;
	uint32		layouts;
} VexecFdwRequest;

/* Call in next() before returning externally owned buffers. One loan
 * covers the entire batch. release(owner) runs exactly once, including on
 * ERROR, and must not throw or depend on the lifetime of ForeignScanState.
 * Keep all buffers immutable until release. A batch-local owner token may
 * refer to an external reference count or an Arrow array release handle. */
static inline void
vexec_fdw_borrow(VexecSourceBatch *out, void *owner, void (*release) (void *))
{
	MemoryContextCallback *callback;

	if (out->owner || !owner || !release)
		elog(ERROR, "invalid foreign batch loan");
	callback = palloc(sizeof(*callback));
	callback->func = release;
	callback->arg = owner;
	MemoryContextRegisterResetCallback(CurrentMemoryContext, callback);
	out->owner = owner;
}

typedef struct VexecFdwRoutineV2
{
	uint32		size;
	IterateForeignScan_function iterate;
	int			(*next) (ForeignScanState *, int room, int ncols,
						 const VexecFdwRequest *, VexecSourceBatch *);
	/* Set when decoding a later row can itself raise a data exception.
	 * Pair this with ordered reads for error-prone local expressions. */
	bool		may_raise;
} VexecFdwRoutineV2;

static inline const VexecFdwRoutineV2 **
vexec_fdw_slot_v2(IterateForeignScan_function iterate)
{
	char		slot[64];

	snprintf(slot, sizeof(slot), "vexec/fdw_v2/%p", (void *) iterate);
	return (const VexecFdwRoutineV2 **) find_rendezvous_variable(slot);
}

static inline void
vexec_fdw_publish_v2(const VexecFdwRoutineV2 *routine)
{
	const VexecFdwRoutineV2 **slot = vexec_fdw_slot_v2(routine->iterate);

	if (*slot && *slot != routine)
		elog(ERROR, "duplicate native reader for foreign scan");
	*slot = routine;
}

static inline const VexecFdwRoutineV2 *
vexec_fdw_lookup_v2(const FdwRoutine *fdw)
{
	const VexecFdwRoutineV2 *r = *vexec_fdw_slot_v2(fdw->IterateForeignScan);

	return r && r->size >= sizeof(*r) && r->iterate == fdw->IterateForeignScan &&
		r->next ? r : NULL;
}
/* An independent extension can attach a column reader to an unmodified
 * wrapper. Register against its actual IterateForeignScan address. The
 * wrapper still opens, rescans and closes its own scan. begin() runs after
 * BeginForeignScan and returns private state or NULL to keep row iteration.
 * It must leave the cursor untouched on decline. next() follows the v2
 * column contract. end() runs before rescan and normal shutdown. Allocate
 * persistent state in begin's context and use PG resource owners on error. */
typedef struct VexecFdwAdapter
{
	uint32		size;
	const char *name;
	IterateForeignScan_function iterate;
	void	   *(*begin) (ForeignScanState *, int ncols, const VexecFdwRequest *);
	int			(*next) (void *, int room, VexecSourceBatch *);
	void		(*end) (void *);
	bool		may_raise;
} VexecFdwAdapter;

static inline const VexecFdwAdapter **
vexec_fdw_adapter_slot(IterateForeignScan_function iterate)
{
	char		slot[64];

	snprintf(slot, sizeof(slot), "vexec/fdw_adapter_v1/%p", (void *) iterate);
	return (const VexecFdwAdapter **) find_rendezvous_variable(slot);
}

static inline void
vexec_fdw_publish_adapter(const VexecFdwAdapter *adapter)
{
	const VexecFdwAdapter **slot = vexec_fdw_adapter_slot(adapter->iterate);

	if (*slot && *slot != adapter)
		elog(ERROR, "duplicate adapter for foreign scan");
	*slot = adapter;
}
/* Optional, separately published descriptor. Existing readers keep their
 * binary layout. Capabilities apply only to the registered reader instance,
 * never to the row path after a decline. */
#define VEXEC_FDW_SAFE_READAHEAD (1U << 0) /* no observable read side effects */
#define VEXEC_FDW_DEFERRED_DECODE (1U << 1) /* can hold undecoded input */
#define VEXEC_FDW_ORDERED_ERRORS (1U << 2) /* return a successful prefix before errors */
#define VEXEC_FDW_EXACT_DEMAND (1U << 3) /* respect room at the source cursor */

typedef struct VexecFdwDemand
{
	int			room;		/* maximum physical rows for this call */
	bool		ordered;	/* preserve order with local evaluation */
	bool		defer_decode;	/* leave uncertain input for the next call */
	int64		remaining;	/* local demand, or PG_INT64_MAX when unbounded */
} VexecFdwDemand;

typedef struct VexecFdwCapabilities
{
	uint32		size;
	IterateForeignScan_function iterate;
	const void *reader;
	uint32		flags;
	/* Called before each next(), including on rescan. The demand is
	 * valid only during this call. State is NULL for v1 and v2 readers.
	 * A zero remaining count permits a one-row probe for ties. */
	void		(*set_demand) (ForeignScanState *scan, void *adapter_state,
							   const VexecFdwDemand *demand);
} VexecFdwCapabilities;

static inline const VexecFdwCapabilities **
vexec_fdw_capability_slot(IterateForeignScan_function iterate)
{
	char		slot[64];

	snprintf(slot, sizeof(slot), "vexec/fdw_caps_v1/%p", (void *) iterate);
	return (const VexecFdwCapabilities **) find_rendezvous_variable(slot);
}

static inline void
vexec_fdw_publish_capabilities(const VexecFdwCapabilities *caps)
{
	const VexecFdwCapabilities **slot = vexec_fdw_capability_slot(caps->iterate);

	if (caps->size < sizeof(*caps) || !caps->reader || !caps->iterate ||
		((caps->flags & VEXEC_FDW_DEFERRED_DECODE) && !caps->set_demand) ||
		(*slot && *slot != caps))
		elog(ERROR, "invalid or conflicting foreign reader capabilities");
	*slot = caps;
}

static inline const VexecFdwCapabilities *
vexec_fdw_lookup_capabilities(const FdwRoutine *fdw, const void *reader)
{
	const VexecFdwCapabilities *caps = *vexec_fdw_capability_slot(fdw->IterateForeignScan);

	return caps && caps->size >= sizeof(*caps) && caps->iterate == fdw->IterateForeignScan &&
		caps->reader == reader ? caps : NULL;
}

static inline uint32
vexec_fdw_capabilities(const FdwRoutine *fdw, const void *reader)
{
	const VexecFdwCapabilities *caps = vexec_fdw_lookup_capabilities(fdw, reader);

	return caps ? caps->flags : 0;
}
#endif
