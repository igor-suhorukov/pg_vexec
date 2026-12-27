/* SPDX-License-Identifier: Apache-2.0 */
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
#endif
