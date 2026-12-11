/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_PYTHON_BRIDGE_H
#define VEXEC_PYTHON_BRIDGE_H
#include "vexec_vector.h"

typedef struct BorrowedCall
{
	uint32		token;
	MemoryContext memory;
	const VexecVectorBatch *batch;
	VexecVectorOutput *output;
} BorrowedCall;

extern const BorrowedCall *vexec_python_current(uint32 token);
extern int	vexec_python_width(Oid type);
#endif
