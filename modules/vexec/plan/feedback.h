/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VEXEC_FEEDBACK_H
#define VEXEC_FEEDBACK_H
#include "executor/execdesc.h"
#include "plan/plan.h"
extern void vexec_feedback_plan(Query *q, VexecPlanState *ps);
extern void vexec_feedback_sample(QueryDesc *query, bool start);
#endif
