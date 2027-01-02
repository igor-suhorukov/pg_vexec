/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_CUSTOM_H
#define VEXEC_CUSTOM_H

#include "nodes/extensible.h"
#include "vexec_fdw.h"

/* A CustomScan may expose its *result*, including its projection, as
 * columns. PostgreSQL still owns its plan, Begin, ReScan and End. Register
 * the static methods object, never a name supplied by the query.
 *
 * eligible() inspects a plan, possibly before setrefs. available() sees
 * an initialized node and the supported layouts for each output position
 * (attnum is 1-based and includes junk). Both are side-effect-free. A
 * refusal leaves the scan untouched for ordinary ExecProcNode calls.
 *
 * After acceptance, next() is the sole consumer until ReScan or End.
 * Return 1..room physical rows, or 0 at EOF. Supply every requested
 * column and an optional selection bitmap using the FDW v2 convention.
 * Allocate in CurrentMemoryContext or register an immutable buffer loan
 * with vexec_fdw_borrow(). A partial read must be safe to abandon.
 */
#define VEXEC_CUSTOM_BATCH_API 1
#define VEXEC_CUSTOM_FRAME_API 1

typedef struct VexecCustomRoutine
{
	uint32		size;
	const CustomScanMethods *methods;
	bool		(*eligible) (const CustomScan *);
	bool		(*available) (CustomScanState *, int ncols, const VexecFdwRequest *);
	int			(*next) (CustomScanState *, int room, int ncols,
						 const VexecFdwRequest *, VexecSourceBatch *);
	/* Optional. A call requesting one lane already obtains a complete
	 * frame. A larger request can expose the rest of that frame without
	 * advancing any source, evaluating more expressions or polling for
	 * another frame. Safe when LIMIT asks for the next possible peer. */
	bool		whole_frames;
} VexecCustomRoutine;

/* Readers compiled before whole_frames stop immediately after next. */
#define VEXEC_CUSTOM_REQUIRED_SIZE offsetof(VexecCustomRoutine, whole_frames)

static inline bool
vexec_custom_whole_frames(const VexecCustomRoutine *r)
{
	return r->size >= offsetof(VexecCustomRoutine, whole_frames) + sizeof(r->whole_frames) &&
		r->whole_frames;
}

static inline const VexecCustomRoutine **
vexec_custom_slot(const CustomScanMethods *methods)
{
	char		name[64];

	snprintf(name, sizeof(name), "vexec/custom_v1/%p", (const void *) methods);
	return (const VexecCustomRoutine **) find_rendezvous_variable(name);
}

static inline void
vexec_custom_publish(const VexecCustomRoutine *routine)
{
	const VexecCustomRoutine **slot;

	if (!routine || routine->size < VEXEC_CUSTOM_REQUIRED_SIZE || !routine->methods ||
		!routine->eligible || !routine->available || !routine->next)
		elog(ERROR, "invalid custom scan batch reader");
	slot = vexec_custom_slot(routine->methods);
	if (*slot && *slot != routine)
		elog(ERROR, "duplicate custom scan batch reader");
	*slot = routine;
}

static inline const VexecCustomRoutine *
vexec_custom_lookup(const Plan *plan)
{
	const CustomScan *scan;
	const VexecCustomRoutine *r;

	if (!plan || !IsA(plan, CustomScan))
		return NULL;
	scan = (const CustomScan *) plan;
	r = *vexec_custom_slot(scan->methods);
	return r && r->size >= VEXEC_CUSTOM_REQUIRED_SIZE && r->methods == scan->methods &&
		r->eligible(scan) ? r : NULL;
}

/* Optional costing companion. A positive estimate means the associated
 * scan reader can normally hand this target to a batch parent without
 * transposing slots. The path still owns its complete transport cost.
 * Registering a path never licenses bypassing either execution check. */
#define VEXEC_CUSTOM_PATH_API 1

typedef struct VexecCustomPathRoutine
{
	uint32		size;
	const CustomPathMethods *methods;
	bool		(*columns) (const CustomPath *);
} VexecCustomPathRoutine;

static inline const VexecCustomPathRoutine **
vexec_custom_path_slot(const CustomPathMethods *methods)
{
	char		name[64];

	snprintf(name, sizeof(name), "vexec/custom_path_v1/%p", (const void *) methods);
	return (const VexecCustomPathRoutine **) find_rendezvous_variable(name);
}

static inline void
vexec_custom_path_publish(const VexecCustomPathRoutine *routine)
{
	const VexecCustomPathRoutine **slot;

	if (!routine || routine->size < sizeof(*routine) || !routine->methods || !routine->columns)
		elog(ERROR, "invalid custom path batch estimator");
	slot = vexec_custom_path_slot(routine->methods);
	if (*slot && *slot != routine)
		elog(ERROR, "duplicate custom path batch estimator");
	*slot = routine;
}

static inline bool
vexec_custom_path_columns(const CustomPath *path)
{
	const VexecCustomPathRoutine *r = *vexec_custom_path_slot(path->methods);

	return r && r->size >= sizeof(*r) && r->methods == path->methods && r->columns(path);
}

/* Optional executor-time plan inspection. On success the node's only
 * relation inputs are scanrelid and the ordinary left/right plans.
 * The caller must check those inputs, the standard expressions, the
 * custom scan tlist and custom_exprs, and any extra private expressions
 * reported here. All returned nodes are borrowed and read-only. */
#define VEXEC_LOCAL_PLAN_API 1

typedef struct VexecLocalPlan
{
	uint32		size;
	bool		(*inspect) (CustomScan *scan, List **extra);
} VexecLocalPlan;

static inline const VexecLocalPlan **
vexec_local_plan_slot(void)
{
	return (const VexecLocalPlan **) find_rendezvous_variable("vexec/local_plan_v1");
}

static inline bool
vexec_inspect_local_plan(CustomScan *scan, List **extra)
{
	const VexecLocalPlan *r = *vexec_local_plan_slot();

	*extra = NIL;
	return r && r->size >= sizeof(*r) && r->inspect && r->inspect(scan, extra);
}
#endif
