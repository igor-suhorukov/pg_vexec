/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_WINDOW_H
#define VEXEC_WINDOW_H

#include "vexec_vector.h"

/* Declare the calling function LANGUAGE C WINDOW. The first nvalues SQL
 * arguments are the reducer's inputs. Remaining arguments can be sort keys.
 * With DISTINCT, sort keys must refer to value arguments. Indices start at 0. */
typedef struct VexecWindowOrder
{
	int			argument;
	bool		descending;
	bool		nulls_first;
} VexecWindowOrder;

typedef struct VexecWindowSpec
{
	int			nvalues;
	bool		distinct;
	int			norder;
	const VexecWindowOrder *order;
} VexecWindowSpec;

typedef struct VexecWindowBatch
{
	VexecVectorBatch input;
	Datum		(*datum) (const struct VexecWindowBatch *batch, int arg, int row, bool *isnull);
	void	   *private_data;
} VexecWindowBatch;

/* Synchronous batches from the current row's frame in aggregate input order.
 * Each column lives until consume returns. Empty frames produce no calls.
 * The caller owns its accumulator and returns one SQL result for this frame. */
typedef void (*VexecWindowConsume) (const VexecWindowBatch *batch, void *state);

/* Half-open ranges into one borrowed input batch. Exclusions may split a
 * frame into three spans. row identifies the current row in that batch. */
typedef struct VexecWindowSpan
{
	int			start,
				end;
} VexecWindowSpan;
typedef struct VexecWindowFrame
{
	int			row,
				nspans;
	VexecWindowSpan spans[3];
} VexecWindowFrame;
typedef void (*VexecWindowEvaluate) (const VexecVectorBatch *input,
									 const VexecWindowFrame *frames, int count,
									 VexecVectorOutput *out);
/* Direct causal ROWS windows. Return SIZE_MAX from state_size to use the
 * standard WINDOW function for this frame. preceding=-1 denotes unbounded.
 * The executor zeroes state for a new partition and retains it across calls.
 * GetMemoryChunkContext(state) owns partition-lifetime allocations and reset
 * callbacks. step receives rows from one partition in order, and writes at logical row
 * indices. Both layout callbacks must be pure, total and synchronous.
 * Saving any borrowed buffer or derived view after return is an error. */
typedef void (*VexecWindowStep)(const VexecVectorBatch *, int frame_options,
								int preceding, void *state, VexecVectorOutput *);
typedef struct VexecWindowStreamOps
{
	Size (*state_size)(int frame_options, int preceding);
	VexecWindowStep postgres, arrow;
} VexecWindowStreamOps;

#define VEXEC_WINDOW_STREAM_FUNCTION(symbol, descriptor) \
	VEXEC_VECTOR_LINKAGE PGDLLEXPORT const VexecWindowStreamOps *symbol##_vexec_window_v1(void); \
	PGDLLEXPORT const VexecWindowStreamOps *symbol##_vexec_window_v1(void) { return &(descriptor); }

typedef struct VexecWindowAPI
{
	void		(*visit) (FunctionCallInfo fcinfo, const VexecWindowSpec *spec,
						  VexecWindowConsume consume, void *state);
	bool		(*evaluate) (FunctionCallInfo fcinfo, VexecWindowEvaluate evaluate, Datum *result);
} VexecWindowAPI;

#define VEXEC_WINDOW_RENDEZVOUS "vexec/window_v1"

static inline void
vexec_window_visit(FunctionCallInfo fcinfo, const VexecWindowSpec *spec,
				   VexecWindowConsume consume, void *state)
{
	const VexecWindowAPI *api = *(const VexecWindowAPI **) find_rendezvous_variable(VEXEC_WINDOW_RENDEZVOUS);

	if (!api)
		elog(ERROR, "vexec window interface is unavailable");
	api->visit(fcinfo, spec, consume, state);
}

/* A pure, total handler writes one result per frame at output ordinal i.
 * False requests the regular WINDOW entry point's frame-at-a-time path.
 * This helper owns the function's WinGetPartitionLocalMemory block. */
static inline bool
vexec_window_evaluate(FunctionCallInfo fcinfo, VexecWindowEvaluate evaluate, Datum *result)
{
	const VexecWindowAPI *api = *(const VexecWindowAPI **) find_rendezvous_variable(VEXEC_WINDOW_RENDEZVOUS);

	return api && api->evaluate(fcinfo, evaluate, result);
}
#endif
