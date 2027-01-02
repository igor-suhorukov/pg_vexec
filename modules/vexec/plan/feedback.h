/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_FEEDBACK_H
#define VEXEC_FEEDBACK_H
#include "executor/execdesc.h"
#include "plan/plan.h"
extern void vexec_feedback_plan(Query *q, VexecPlanState *ps);
extern void vexec_feedback_sample(QueryDesc *query, bool start);
typedef struct VexecBridgeSample VexecBridgeSample;
extern bool vexec_bridge_plan(Query *q, List *bindings, VexecPlanState *ps, Index leaf);
extern void vexec_bridge_finish_plan(PlannedStmt *stmt, VexecPlanState *ps);
extern VexecBridgeSample *vexec_bridge_begin(QueryDesc *query);
extern void vexec_bridge_end(VexecBridgeSample *sample);
#endif
