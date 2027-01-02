/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Share the expensive input of multiple motion aggregates. Neither the
 * transition functions nor the order in which FILTERs run changes. */
#include "postgres.h"

#include "access/detoast.h"
#include "executor/execExpr.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "utils/memutils.h"
#include "varatt.h"

#include "gp_core_api.h"
#include "vexec.h"
#include "exec/exec.h"
#include "motion/motion.h"
#include "plan/plan.h"

typedef struct MotionMetric
{
	MemoryContextCallback reset;
	MemoryContext context;
	FmgrInfo   *native;
	varatt_external toast;
	NullableDatum result;
	uint64		*hits;
} MotionMetric;

static bool
motion_metric(Node *node)
{
	FuncExpr   *fn;

	if (!IsA(node, FuncExpr))
		return false;
	fn = (FuncExpr *) node;
	if (fn->funcid < FirstNormalObjectId || list_length(fn->args) != 1 ||
		!IsA(linitial(fn->args), Var))
		return false;
	return vexec_mobility_function(fn->funcid, "length", "Tpoint_length") ||
		vexec_mobility_function(fn->funcid, "speed", "Tpoint_speed") ||
		vexec_mobility_function(fn->funcid, "speed", "Temporal_derivative");
}

static bool
repeated_motion_metric(Node *node, List **seen)
{
	if (!node)
		return false;
	if (motion_metric(node))
	{
		if (list_member(*seen, node))
			return true;
		*seen = lappend(*seen, node);
		return false;
	}
	return expression_tree_walker(node, repeated_motion_metric, seen);
}

bool
vexec_repeated_motion_metric(List *targets)
{
	List	   *seen = NIL;
	bool		found = repeated_motion_metric((Node *) targets, &seen);

	list_free(seen);
	return found;
}

static void
forget_motion_metric(void *arg)
{
	MotionMetric *metric = arg;

	metric->context = NULL;
}

/* Native and vector aggregate inputs can be evaluated lazily in different
 * contexts. Borrow the original result only until its owning context resets.
 * Match the actual external value too, even during spill and replay. */
static Datum
motion_value(PG_FUNCTION_ARGS)
{
	MotionMetric *metric = fcinfo->flinfo->fn_extra;
	struct varlena *input = PG_GETARG_POINTER(0);
	varatt_external toast;
	bool		external = VARATT_IS_EXTERNAL_ONDISK(input);
	LOCAL_FCINFO(native, 1);
	Datum		value;

	if (external)
	{
		VARATT_EXTERNAL_GET_POINTER(toast, input);
		if (metric->context == CurrentMemoryContext &&
			memcmp(&metric->toast, &toast, sizeof(toast)) == 0)
		{
			if (metric->hits)
				(*metric->hits)++;
			fcinfo->isnull = metric->result.isnull;
			return metric->result.value;
		}
	}
	InitFunctionCallInfoData(*native, metric->native, 1, fcinfo->fncollation,
							 fcinfo->context, fcinfo->resultinfo);
	native->args[0] = fcinfo->args[0];
	value = FunctionCallInvoke(native);
	fcinfo->isnull = native->isnull;
	if (external && (!metric->context || metric->context == CurrentMemoryContext))
	{
		if (!metric->context)
		{
			metric->context = CurrentMemoryContext;
			MemoryContextRegisterResetCallback(metric->context, &metric->reset);
		}
		metric->toast = toast;
		metric->result.value = value;
		metric->result.isnull = native->isnull;
	}
	return value;
}

static void
collect_metrics(ExprState *state, List **calls)
{
	if (!state || !(state->flags & EEO_FLAG_INTERPRETER_INITIALIZED))
		return;
	for (int i = 0; i < state->steps_len; i++)
	{
		ExprEvalStep *step = &state->steps[i];

		if (ExecEvalStepOp(state, step) == EEOP_FUNCEXPR_STRICT_1 &&
			motion_metric(step->d.func.finfo->fn_expr))
			*calls = list_append_unique_ptr(*calls, step);
	}
}

static void
share_metrics(List *calls, uint64 *hits)
{
	ListCell   *lc;

	foreach(lc, calls)
	{
		ExprEvalStep *first = lfirst(lc);
		FmgrInfo   *info = NULL;
		ListCell   *other;

		if (first->d.func.fn_addr == motion_value)
			continue;
		for_each_cell(other, calls, lnext(calls, lc))
		{
			ExprEvalStep *step = lfirst(other);

			if (!equal(first->d.func.finfo->fn_expr, step->d.func.finfo->fn_expr))
				continue;
			if (!info)
			{
				MotionMetric *metric = palloc0(sizeof(*metric));

				metric->native = first->d.func.finfo;
				metric->hits = hits;
				metric->reset.func = forget_motion_metric;
				metric->reset.arg = metric;
				info = palloc(sizeof(*info));
				*info = *metric->native;
				info->fn_addr = motion_value;
				info->fn_extra = metric;
				first->d.func.finfo = first->d.func.fcinfo_data->flinfo = info;
				first->d.func.fn_addr = motion_value;
			}
			step->d.func.finfo = step->d.func.fcinfo_data->flinfo = info;
			step->d.func.fn_addr = motion_value;
		}
	}
	list_free(calls);
}

void
vexec_share_motion_metrics(ExprState *state, uint64 *hits)
{
	List	   *calls = NIL;

	collect_metrics(state, &calls);
	share_metrics(calls, hits);
}

void
vexec_share_batch_metrics(VexecNode *node)
{
	const GpCoreApi *core;
	List	   *calls = NIL;

	if (!vexec_enable_shared_exprs || vexec_mode == VEXEC_MODE_OFF || needs_fmgr_hook ||
		!OidIsValid(vexec_mobility_extension()))
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	for (int i = 0; i < node->ntargets; i++)
	{
		VexecTop   *top = &node->targets[i];

		collect_metrics(top->state, &calls);
		if (top->eager && top->eager->kind == VE_FALLBACK)
			collect_metrics(top->eager->state, &calls);
	}
	share_metrics(calls, NULL);
}
