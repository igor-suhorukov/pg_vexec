/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_PYTHON_BRIDGE_H
#define VEXEC_PYTHON_BRIDGE_H
#include "vexec_window.h"
#include "utils/memutils.h"

typedef enum PythonRole
{
	PY_SCALAR, PY_TRANSITION, PY_GROUPED, PY_FINAL, PY_WINDOW, PY_TABLE
} PythonRole;

/* Lazily initialized by the PL/Python transform with the GIL held. */
typedef struct PythonState
{
	MemoryContext owner;
	MemoryContextCallback cleanup;
	void *dict;
} PythonState;

typedef struct BorrowedCall
{
	uint64		token;
	const VexecVectorBatch *batch;
	VexecVectorOutput *output;			/* scalar, final or window destination */
	VexecVectorOutput *outputs;			/* table destinations in SQL order */
	int noutputs, capacity;
	const VexecFinalBatch *final;
	const VexecVectorGroups *groups;
	const VexecWindowFrame *frames;
	struct varlena **varlena_states;
	PythonState *state;
	const char *mode;
	int64 position;
	int preceding;
	bool exclude_current;
} BorrowedCall;

/* Number of physical entries in vexec_vector_values(arg). */
static inline int
vexec_python_value_count(const VexecVectorInput *arg)
{
	if (arg->column.encoding == VEXEC_DICT)
		return arg->column.ndictionary;
	return arg->column.encoding == VEXEC_CONST ? 1 : arg->length;
}

extern const BorrowedCall *vexec_python_current(uint32 token);
extern const BorrowedCall *vexec_python_active(uint64 token);
extern int	vexec_python_width(Oid type);
extern void vexec_python_bind(Oid wrapper, PythonRole role, FmgrInfo *info);
extern NullableDatum vexec_python_invoke(FmgrInfo *worker, BorrowedCall *active,
										 const NullableDatum *prefix, int nargs);
extern bool vexec_python_inputs(const VexecVectorBatch *batch);
extern void vexec_python_check_output(const VexecVectorOutput *out);
extern void vexec_python_one_output(Oid type, VexecVectorOutput *out, uint64 *value, uint64 *valid);
extern Datum vexec_python_result(FunctionCallInfo fcinfo, const VexecVectorOutput *out);
#endif
