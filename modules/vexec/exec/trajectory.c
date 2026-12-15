/* SPDX-License-Identifier: Apache-2.0 */
/* Retain MobilityDB trajectory projections already evaluated by a nested
 * loop. The native plan still owns qualification, projection and call order. */
#include "postgres.h"

#include "access/detoast.h"
#include "catalog/dependency.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "commands/extension.h"
#include "executor/executor.h"
#include "executor/execExpr.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "varatt.h"

#include "gp_core_api.h"
#include "vexec.h"
#include "exec/exec.h"
#include "motion/motion.h"
#include "plan/plan.h"

typedef struct TrajectoryEntry
{
	varatt_external key;
	Datum		value;
	bool		isnull;
} TrajectoryEntry;

typedef struct TrajectoryState
{
	CustomScanState css;
	MemoryContext storage;
	HTAB	   *values;
	Size		budget;
	Size		used;
	uint64		hits;
	uint64		misses;
} TrajectoryState;

typedef struct TrajectoryCall
{
	TrajectoryState *owner;
	FmgrInfo   *native;
} TrajectoryCall;

static Oid mobilitydb;
static bool checked_extension;
static bool watches_extension;

static void
invalidate_extension(Datum arg, int cacheid, uint32 hashvalue)
{
	checked_extension = false;
}

Oid
vexec_mobility_extension(void)
{
	if (!watches_extension)
	{
		CacheRegisterSyscacheCallback(EXTENSIONOID, invalidate_extension, (Datum) 0);
		watches_extension = true;
	}
	if (!checked_extension)
	{
		mobilitydb = get_extension_oid("mobilitydb", true);
		checked_extension = true;
	}
	return mobilitydb;
}

bool
vexec_mobility_function(Oid fn, const char *name, const char *symbol)
{
	HeapTuple	tuple;
	Form_pg_proc proc;
	bool		isnull;
	bool		match = false;

	if (!OidIsValid(fn) || !OidIsValid(vexec_mobility_extension()))
		return false;
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(fn));
	if (!HeapTupleIsValid(tuple))
		return false;
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	(void) SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_proconfig, &isnull);
	if (proc->prolang == ClanguageId && proc->prokind == PROKIND_FUNCTION &&
		proc->provolatile == PROVOLATILE_IMMUTABLE && proc->proisstrict &&
		!proc->prosecdef && !proc->proretset && isnull &&
		!strcmp(NameStr(proc->proname), name) &&
		getExtensionOfObject(ProcedureRelationId, fn) == mobilitydb)
	{
		Datum library = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_probin, &isnull);
		char *libname = isnull ? NULL : TextDatumGetCString(library);

		if (libname && !strcmp(libname, "$libdir/libMobilityDB-1.4"))
		{
			char *source = TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tuple, Anum_pg_proc_prosrc));

			match = !strcmp(source, symbol);
			pfree(source);
		}
		if (libname)
			pfree(libname);
	}
	ReleaseSysCache(tuple);
	return match;
}

/* Recognize the standard planar trajectory projection with its default
 * FALSE argument. Only the varlena input then varies between calls. */
static bool
trajectory_call(Node *node)
{
	FuncExpr   *func;
	Const	   *merge;

	if (!IsA(node, FuncExpr))
		return false;
	func = (FuncExpr *) node;
	if (func->funcid < FirstNormalObjectId || func->funcretset ||
		list_length(func->args) != 2 || !IsA(linitial(func->args), Var) ||
		!IsA(lsecond(func->args), Const))
		return false;
	merge = lsecond_node(Const, func->args);
	return merge->consttype == BOOLOID && !merge->constisnull &&
		!DatumGetBool(merge->constvalue) &&
		vexec_mobility_function(func->funcid, "trajectory", "Tpoint_trajectory");
}

static bool
has_trajectory(Node *node, void *context)
{
	if (!node)
		return false;
	if (trajectory_call(node))
		return true;
	return expression_tree_walker(node, has_trajectory, context);
}

static bool
rescan_has_trajectory(Plan *plan)
{
	if (!plan)
		return false;
	switch (nodeTag(plan))
	{
		case T_SubqueryScan:
			return rescan_has_trajectory(((SubqueryScan *) plan)->subplan);
		case T_Limit:
		case T_Sort:
		case T_IncrementalSort:
		case T_Material:
			return rescan_has_trajectory(outerPlan(plan));
		case T_SeqScan:
		case T_IndexScan:
			return has_trajectory((Node *) plan->qual, NULL) ||
				has_trajectory((Node *) plan->targetlist, NULL);
		case T_CustomScan:
		{
			const CustomScanMethods *methods = ((CustomScan *) plan)->methods;

			if (methods == vexec_sort_methods())
				return rescan_has_trajectory(outerPlan(plan));
			if (methods == vexec_scan_methods())
				return has_trajectory((Node *) plan->qual, NULL) ||
					has_trajectory((Node *) plan->targetlist, NULL);
			return false;
		}
		default:
			return false;
	}
}

static Plan *
add_trajectory_cache(PlannerGlobal *glob, Plan *plan)
{
	ListCell   *lc;
	CustomScan *cache;

	if (!plan)
		return NULL;
	check_stack_depth();
	plan->lefttree = add_trajectory_cache(glob, plan->lefttree);
	plan->righttree = add_trajectory_cache(glob, plan->righttree);
	if (IsA(plan, SubqueryScan))
	{
		SubqueryScan *scan = (SubqueryScan *) plan;

		scan->subplan = add_trajectory_cache(glob, scan->subplan);
	}
	if (IsA(plan, Append))
		foreach(lc, ((Append *) plan)->appendplans)
			lfirst(lc) = add_trajectory_cache(glob, lfirst(lc));
	if (IsA(plan, CustomScan))
		foreach(lc, ((CustomScan *) plan)->custom_plans)
			lfirst(lc) = add_trajectory_cache(glob, lfirst(lc));

	if (!IsA(plan, NestLoop) || outerPlan(plan)->plan_rows < 8 ||
		!(has_trajectory((Node *) ((NestLoop *) plan)->join.joinqual, NULL) ||
		  rescan_has_trajectory(innerPlan(plan))))
		return plan;

	cache = makeNode(CustomScan);
	cache->methods = vexec_trajectory_methods();
	cache->scan.plan.plan_node_id = glob->lastPlanNodeId++;
	cache->scan.plan.lefttree = plan;
	cache->scan.plan.extParam = bms_copy(plan->extParam);
	cache->scan.plan.allParam = bms_copy(plan->allParam);
	cache->scan.plan.plan_rows = plan->plan_rows;
	cache->scan.plan.plan_width = plan->plan_width;
	cache->scan.plan.startup_cost = plan->startup_cost;
	cache->scan.plan.total_cost = plan->total_cost;
	foreach_node(TargetEntry, tle, plan->targetlist)
	{
		TargetEntry *out = copyObject(tle);

		cache->custom_scan_tlist = lappend(cache->custom_scan_tlist,
				makeTargetEntry((Expr *) makeVarFromTargetEntry(OUTER_VAR, tle),
								tle->resno, NULL, false));
		out->expr = (Expr *) makeVarFromTargetEntry(INDEX_VAR, tle);
		cache->scan.plan.targetlist = lappend(cache->scan.plan.targetlist, out);
	}
	return &cache->scan.plan;
}

void
vexec_trajectory_finish_plan(PlannerGlobal *glob, Query *parse, PlannedStmt *stmt)
{
	const GpCoreApi *core = vexec_gp_core();
	ListCell   *lc;

	if (parse->commandType != CMD_SELECT || parse->hasModifyingCTE || parse->rowMarks ||
		parse->hasRowSecurity || stmt->parallelModeNeeded || needs_fmgr_hook ||
		(core && !core->is_single_node()) || !OidIsValid(vexec_mobility_extension()))
		return;
	stmt->planTree = add_trajectory_cache(glob, stmt->planTree);
	foreach(lc, stmt->subplans)
		lfirst(lc) = add_trajectory_cache(glob, lfirst(lc));
}

static Datum
cached_trajectory(PG_FUNCTION_ARGS)
{
	TrajectoryCall *call = fcinfo->flinfo->fn_extra;
	TrajectoryState *s = call->owner;
	struct varlena *input = DatumGetPointer(fcinfo->args[0].value);
	varatt_external key;
	TrajectoryEntry *entry = NULL;
	LOCAL_FCINFO(native, 2);
	Datum		value;

	if (VARATT_IS_EXTERNAL_ONDISK(input))
	{
		VARATT_EXTERNAL_GET_POINTER(key, input);
		entry = hash_search(s->values, &key, HASH_FIND, NULL);
	}
	if (entry)
	{
		s->hits++;
		fcinfo->isnull = entry->isnull;
		return entry->value;
	}

	s->misses++;
	InitFunctionCallInfoData(*native, call->native, 2, fcinfo->fncollation,
							 fcinfo->context, fcinfo->resultinfo);
	native->args[0] = fcinfo->args[0];
	native->args[1] = fcinfo->args[1];
	value = FunctionCallInvoke(native);
	fcinfo->isnull = native->isnull;
	if (VARATT_IS_EXTERNAL_ONDISK(input) &&
		s->used + 128 + (native->isnull ? 0 : toast_raw_datum_size(value)) <= s->budget)
	{
		MemoryContext old = MemoryContextSwitchTo(s->storage);

		entry = hash_search(s->values, &key, HASH_ENTER, NULL);
		entry->value = native->isnull ? (Datum) 0 : PointerGetDatum(PG_DETOAST_DATUM_COPY(value));
		entry->isnull = native->isnull;
		s->used += 128 + (entry->isnull ? 0 : GetMemoryChunkSpace(DatumGetPointer(entry->value)));
		MemoryContextSwitchTo(old);
	}
	return value;
}

static void
patch_trajectory(TrajectoryState *s, ExprState *state)
{
	if (!state || !(state->flags & EEO_FLAG_INTERPRETER_INITIALIZED))
		return;
	for (int i = 0; i < state->steps_len; i++)
	{
		ExprEvalStep *step = &state->steps[i];
		ExprEvalOp	 op = ExecEvalStepOp(state, step);
		TrajectoryCall *call;
		FmgrInfo   *info;

		if (op != EEOP_FUNCEXPR_STRICT_2 && op != EEOP_FUNCEXPR_STRICT)
			continue;
		if (step->d.func.fn_addr == cached_trajectory ||
			!trajectory_call(step->d.func.finfo->fn_expr))
			continue;
		call = palloc(sizeof(*call));
		call->owner = s;
		call->native = step->d.func.finfo;
		info = palloc(sizeof(*info));
		*info = *call->native;
		info->fn_extra = call;
		info->fn_addr = cached_trajectory;
		step->d.func.finfo = info;
		step->d.func.fcinfo_data->flinfo = info;
		step->d.func.fn_addr = cached_trajectory;
	}
}

static void
patch_vector_expr(TrajectoryState *s, VexecExpr *expr)
{
	if (!expr)
		return;
	if (expr->kind == VE_FALLBACK)
		patch_trajectory(s, expr->state);
	for (int i = 0; i < expr->nargs; i++)
		patch_vector_expr(s, expr->args[i]);
}

static void
patch_vector_top(TrajectoryState *s, VexecTop *top)
{
	patch_trajectory(s, top->state);
	patch_vector_expr(s, top->eager);
}

static void
patch_rescan(TrajectoryState *s, PlanState *state)
{
	if (!state)
		return;
	switch (nodeTag(state))
	{
		case T_SubqueryScanState:
			patch_rescan(s, ((SubqueryScanState *) state)->subplan);
			break;
		case T_LimitState:
		case T_SortState:
		case T_IncrementalSortState:
		case T_MaterialState:
			patch_rescan(s, outerPlanState(state));
			break;
		case T_SeqScanState:
		case T_IndexScanState:
			patch_trajectory(s, state->qual);
			if (state->ps_ProjInfo)
				patch_trajectory(s, &state->ps_ProjInfo->pi_state);
			break;
		case T_CustomScanState:
		{
			const CustomScanMethods *methods = ((CustomScan *) state->plan)->methods;

			if (methods == vexec_sort_methods())
				patch_rescan(s, outerPlanState(state));
			else if (methods == vexec_scan_methods())
			{
				VexecNode *scan = (VexecNode *) state;

				if (state->ps_ProjInfo)
					patch_trajectory(s, &state->ps_ProjInfo->pi_state);
				for (int i = 0; i < scan->nquals; i++)
					patch_vector_top(s, &scan->quals[i]);
				for (int i = 0; i < scan->ntargets; i++)
					patch_vector_top(s, &scan->targets[i]);
			}
			break;
		}
		default:
			break;
	}
}

static void
trajectory_begin(CustomScanState *css, EState *estate, int flags)
{
	TrajectoryState *s = (TrajectoryState *) css;
	PlanState  *child;
	HASHCTL		ctl = {0};

	outerPlanState(css) = child = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
	if (vexec_mode == VEXEC_MODE_OFF || needs_fmgr_hook || (flags & EXEC_FLAG_EXPLAIN_ONLY))
		return;
	s->storage = AllocSetContextCreate(estate->es_query_cxt, "trajectory cache", ALLOCSET_SMALL_SIZES);
	s->budget = Min((Size) work_mem * 512, 32 * 1024 * 1024);
	ctl.keysize = sizeof(varatt_external);
	ctl.entrysize = sizeof(TrajectoryEntry);
	ctl.hcxt = s->storage;
	s->values = hash_create("trajectory cache", 32, &ctl, HASH_BLOBS | HASH_ELEM | HASH_CONTEXT);
	patch_trajectory(s, ((NestLoopState *) child)->js.joinqual);
	patch_rescan(s, innerPlanState(child));
}

static TupleTableSlot *
trajectory_exec(CustomScanState *css)
{
	return ExecProcNode(outerPlanState(css));
}

static void
trajectory_rescan(CustomScanState *css)
{
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static void
trajectory_end(CustomScanState *css)
{
	ExecEndNode(outerPlanState(css));
}

static void
trajectory_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	TrajectoryState *s = (TrajectoryState *) css;

	if (es->analyze)
	{
		ExplainPropertyInteger("Trajectory Cache Hits", NULL, s->hits, es);
		ExplainPropertyInteger("Trajectory Cache Misses", NULL, s->misses, es);
		ExplainPropertyInteger("Trajectory Cache Bytes", NULL, s->used, es);
	}
}

static const CustomExecMethods trajectory_exec_methods = {
	.CustomName = "TrajectoryCache",
	.BeginCustomScan = trajectory_begin,
	.ExecCustomScan = trajectory_exec,
	.ReScanCustomScan = trajectory_rescan,
	.EndCustomScan = trajectory_end,
	.ExplainCustomScan = trajectory_explain
};

static Node *
trajectory_create(CustomScan *scan)
{
	TrajectoryState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &trajectory_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_trajectory_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "TrajectoryCache",
		.CreateCustomScanState = trajectory_create
	};

	return &methods;
}
