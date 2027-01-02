/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_VECTOR_UDF_H
#define VEXEC_VECTOR_UDF_H

#include "batch/batch.h"
#include "vexec_vector.h"
#include "vexec_table.h"
#include "vexec_window.h"

extern struct WindowAggState *vexec_window_owner(FunctionCallInfo fcinfo);
extern void vexec_visit_window_args(FunctionCallInfo, int first, int filter, const VexecWindowSpec *, VexecWindowConsume, void *);

extern const VexecWindowStreamOps *vexec_window_stream_bind(Oid fn);
extern VexecFinalKernel vexec_state_output_bind(Oid fn, bool arrow, bool serialize);
extern const VexecVectorKernels *vexec_combine_bind(Oid fn, bool arrow);
extern const VexecVectorKernels *vexec_deserial_bind(Oid fn, bool arrow);
extern const VexecTableOps *vexec_table_bind(Oid fn);
extern void vexec_table_install(void);

extern void vexec_window_install(void);
extern struct PlanState *vexec_running_plan(void);
extern const VexecVectorKernels *vexec_vector_bind(Oid fn, bool arrow, bool scalar_expr);
extern VexecVectorInput *vexec_vector_inputs(VexecBatch *work, VexecVec **args, int n);
extern void vexec_vector_output(VexecBatch *work, VexecVec *vec, VexecVectorOutput *out);
extern void vexec_vector_selection(VexecVectorBatch *batch, int *rows, int count);
#endif
