/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_TABLE_H
#define VEXEC_TABLE_H
#include "vexec_vector.h"
#include "access/tupdesc.h"

/* One invocation (also one outer row in LATERAL). begin runs in a context
 * that lasts until end of scan or rescan. Register cleanup callbacks there
 * for non-PostgreSQL resources. next writes at most capacity rows and returns
 * zero at EOF. Output buffers only live for the current batch. */
typedef struct VexecTableOps
{
	void *(*begin)(FunctionCallInfo fcinfo, TupleDesc result);
	int (*next)(void *state, VexecVectorOutput *columns, int ncols, int capacity);
} VexecTableOps;

typedef Datum (*VexecTableMaterialize)(FunctionCallInfo, const VexecTableOps *);

static inline Datum
vexec_table_return(FunctionCallInfo fcinfo, const VexecTableOps *ops)
{
	VexecTableMaterialize run = *(VexecTableMaterialize *) find_rendezvous_variable("vexec/table_v1");

	if (!run)
		elog(ERROR, "vexec table interface is unavailable");
	return run(fcinfo, ops);
}

#define VEXEC_TABLE_FUNCTION(symbol, ops) \
	VEXEC_VECTOR_LINKAGE PGDLLEXPORT const VexecTableOps *symbol##_vexec_table_v1(void); \
	const VexecTableOps *symbol##_vexec_table_v1(void) { return &(ops); }
#endif
