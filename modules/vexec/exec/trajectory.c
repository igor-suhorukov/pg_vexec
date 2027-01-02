/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Reuse MobilityDB trajectory projections, timestamp lookup bounds and
 * repeated temporal predicates during nested loops. The native plan still
 * owns evaluation order. */
#include "postgres.h"

#include "access/detoast.h"
#include "catalog/dependency.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "commands/extension.h"
#include "executor/executor.h"
#include "executor/execExpr.h"
#include "executor/nodeAgg.h"
#include "utils/fmgroids.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "varatt.h"

#include "gp_core_api.h"
#include "vexec.h"
#include "exec/exec.h"
#include "motion/motion.h"
#include "plan/plan.h"

typedef enum MobilityCacheKind
{
	MOBILITY_CACHE_NONE,
	MOBILITY_CACHE_TRAJECTORY,
	MOBILITY_CACHE_CLIP,
	MOBILITY_CACHE_OPERAND,
	MOBILITY_CACHE_TIME_BOUNDS
} MobilityCacheKind;

typedef struct MobilityCacheKey
{
	varatt_external toast;
	uint32		kind;
	/* tstzspan is a fixed-width, pass-by-reference SQL type. Compare the
	 * entire value including inclusivity, without decoding its layout. */
	char		window[24];
} MobilityCacheKey;

typedef struct TrajectoryEntry
{
	MobilityCacheKey key;
	union
	{
		struct
		{
			Datum		value;
			bool		isnull;
			bool		prepared;
			VexecRouteTree *tree;
		} trajectory;
		struct
		{
			TimestampTz start;
			TimestampTz end;
		} period;
	} data;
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
	uint64		clips;
	uint64		operands;
	uint64		periods;
	uint64		outside_period;
	uint64		filter_reuses;
	uint64		distance_skips;
	uint64		tree_builds;
	uint64		tree_reuses;
	VexecRouteStats route_stats;
	uint64		full_distances;
	uint64		metrics;
	VexecGeographyDistance *distance;
} TrajectoryState;

typedef struct TrajectoryCall
{
	TrajectoryState *owner;
	FmgrInfo   *native;
	MobilityCacheKind kind;
	FmgrInfo   *start;
	FmgrInfo   *end;
	TrajectoryEntry *projection;
} TrajectoryCall;

typedef struct MobilityJoinQual
{
	ExprState	state;
	ExprState  *native;
	TrajectoryState *owner;
	uint64		generation;
} MobilityJoinQual;

typedef struct MobilityJoinCall
{
	MobilityJoinQual *qual;
	FmgrInfo   *native;
	uint64		generation;
	Datum		value;
	bool		isnull;
} MobilityJoinCall;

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

static bool
extension_function(Oid fn, const char *name, const char *symbol, Oid ext,
				   const char *library_name, bool strict)
{
	HeapTuple	tuple;
	Form_pg_proc proc;
	bool		isnull;
	bool		match = false;

	if (!OidIsValid(fn) || !OidIsValid(ext))
		return false;
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(fn));
	if (!HeapTupleIsValid(tuple))
		return false;
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	(void) SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_proconfig, &isnull);
	if (proc->prolang == ClanguageId && proc->prokind == PROKIND_FUNCTION &&
		proc->provolatile == PROVOLATILE_IMMUTABLE && proc->proisstrict == strict &&
		!proc->prosecdef && !proc->proretset && isnull &&
		!strcmp(NameStr(proc->proname), name) &&
		getExtensionOfObject(ProcedureRelationId, fn) == ext)
	{
		Datum library = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_probin, &isnull);
		char *libname = isnull ? NULL : TextDatumGetCString(library);

		/* Both MobilityDB series expose these immutable C
		 * entry points. Keep checking the actual symbol and SQL properties
		 * (in particular, some 1.3 overloads are not strict). */
		if (libname && (library_name ? !strcmp(libname, library_name) :
						(!strcmp(libname, "$libdir/libMobilityDB-1.4") ||
						 !strcmp(libname, "$libdir/libMobilityDB-1.3"))))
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

bool
vexec_mobility_function(Oid fn, const char *name, const char *symbol)
{
	return extension_function(fn, name, symbol, vexec_mobility_extension(), NULL, true);
}

/* Each argument is fixed for a single evaluation of a join filter. The
 * temporal result is materialized by the native function in that context. */
static bool
join_temporal_predicate(Node *node)
{
	static const struct
	{
		const char *name;
		const char *symbols[3];
	} temporal_relations[] = {
		{"tcontains", {"Tcontains_geo_tgeo", "Tcontains_tgeo_geo", "Tcontains_tgeo_tgeo"}},
		{"tdisjoint", {"Tdisjoint_geo_tgeo", "Tdisjoint_tgeo_geo", "Tdisjoint_tgeo_tgeo"}},
		{"tintersects", {"Tintersects_geo_tgeo", "Tintersects_tgeo_geo", "Tintersects_tgeo_tgeo"}}
	};
	FuncExpr   *func;
	int			nargs;
	ListCell   *lc;
	char	   *name;
	bool		matches = false;

	if (!IsA(node, FuncExpr))
		return false;
	func = (FuncExpr *) node;
	nargs = list_length(func->args);
	if (func->funcid < FirstNormalObjectId || func->funcretset ||
		nargs < 2 || nargs > 4 || !IsA(linitial(func->args), Var) ||
		!IsA(lsecond(func->args), Var))
		return false;
	if (nargs == 2)
	{
		name = get_func_name(func->funcid);
		if (!name)
			return false;
		for (int i = 0; i < lengthof(temporal_relations); i++)
		{
			if (strcmp(name, temporal_relations[i].name) != 0)
				continue;
			for (int j = 0; j < lengthof(temporal_relations[i].symbols); j++)
				if (vexec_mobility_function(func->funcid, name, temporal_relations[i].symbols[j]))
				{
					matches = true;
					break;
				}
			break;
		}
		pfree(name);
		return matches;
	}
	foreach(lc, func->args)
	{
		Node	   *arg = lfirst(lc);

		if (!IsA(arg, Var) && !IsA(arg, Const))
			return false;
	}
	return vexec_mobility_function(func->funcid, "tdwithin", "Tdwithin_geo_tgeo") ||
		vexec_mobility_function(func->funcid, "tdwithin", "Tdwithin_tgeo_geo") ||
		vexec_mobility_function(func->funcid, "tdwithin", "Tdwithin_tgeo_tgeo");
}

static bool
repeated_join_temporal_predicate(Node *node, List **seen)
{
	if (!node)
		return false;
	if (join_temporal_predicate(node))
	{
		if (list_member(*seen, node))
			return true;
		*seen = lappend(*seen, node);
		return false;
	}
	return expression_tree_walker(node, repeated_join_temporal_predicate, seen);
}

/* Cache trajectory with its default FALSE argument, or the time bounds of
 * the temporal input to a timestamp lookup in a join filter. */
/* Only substitute the two temporal operands. Leave the radius, optional
 * restriction and the exact spatial and temporal tests to MobilityDB. */
static bool
temporal_pair(FuncExpr *func)
{
	int			nargs = list_length(func->args);

	if (nargs < 2 || nargs > 4 || !IsA(lsecond(func->args), Var) ||
		exprType(linitial(func->args)) != exprType(lsecond(func->args)))
		return false;
	if (nargs == 2)
		return vexec_mobility_function(func->funcid, "eintersects", "Eintersects_tgeo_tgeo");
	if (nargs == 3)
		return vexec_mobility_function(func->funcid, "edwithin", "Edwithin_tgeo_tgeo") ||
			vexec_mobility_function(func->funcid, "tdwithin", "Tdwithin_tgeo_tgeo");
	/* The 1.3 C function accepts NULL as its optional fourth argument. */
	return extension_function(func->funcid, "tdwithin", "Tdwithin_tgeo_tgeo",
							  vexec_mobility_extension(), NULL, false);
}

static MobilityCacheKind
mobility_cache_kind(Node *node, bool cache_temporal_input)
{
	FuncExpr   *func;
	Const	   *merge;

	if (!IsA(node, FuncExpr))
		return MOBILITY_CACHE_NONE;
	func = (FuncExpr *) node;
	if (func->funcid < FirstNormalObjectId || func->funcretset ||
		func->args == NIL || !IsA(linitial(func->args), Var))
		return MOBILITY_CACHE_NONE;
	if (cache_temporal_input && vexec_enable_shared_exprs && temporal_pair(func))
		return MOBILITY_CACHE_OPERAND;
	if (list_length(func->args) != 2)
		return MOBILITY_CACHE_NONE;
	if (cache_temporal_input && IsA(lsecond(func->args), Var) &&
		lsecond_node(Var, func->args)->vartype == TIMESTAMPTZOID &&
		vexec_mobility_function(func->funcid, "valueattimestamp", "Temporal_value_at_timestamptz"))
		return MOBILITY_CACHE_TIME_BOUNDS;
	if (cache_temporal_input && vexec_enable_shared_exprs &&
		(IsA(lsecond(func->args), Var) || IsA(lsecond(func->args), Const)) &&
		vexec_mobility_function(func->funcid, "attime", "Temporal_at_tstzspan"))
	{
		Oid			type = exprType(lsecond(func->args));

		if (!get_typbyval(type) && get_typlen(type) == sizeof(((MobilityCacheKey *) 0)->window))
			return MOBILITY_CACHE_CLIP;
	}
	if (!IsA(lsecond(func->args), Const))
		return MOBILITY_CACHE_NONE;
	merge = lsecond_node(Const, func->args);
	if (merge->consttype == BOOLOID && !merge->constisnull &&
		!DatumGetBool(merge->constvalue) &&
		vexec_mobility_function(func->funcid, "trajectory", "Tpoint_trajectory"))
		return MOBILITY_CACHE_TRAJECTORY;
	return MOBILITY_CACHE_NONE;
}

static bool
has_cacheable_mobility_call(Node *node, bool *cache_temporal_input)
{
	if (!node)
		return false;
	if (mobility_cache_kind(node, *cache_temporal_input) != MOBILITY_CACHE_NONE)
		return true;
	return expression_tree_walker(node, has_cacheable_mobility_call, cache_temporal_input);
}

static bool
rescan_has_trajectory(Plan *plan)
{
	bool cache_temporal_input = false;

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
			return has_cacheable_mobility_call((Node *) plan->qual, &cache_temporal_input) ||
				has_cacheable_mobility_call((Node *) plan->targetlist, &cache_temporal_input);
		case T_CustomScan:
		{
			const CustomScanMethods *methods = ((CustomScan *) plan)->methods;

			if (methods == vexec_sort_methods())
				return rescan_has_trajectory(outerPlan(plan));
			if (methods == vexec_scan_methods())
				return has_cacheable_mobility_call((Node *) plan->qual, &cache_temporal_input) ||
					has_cacheable_mobility_call((Node *) plan->targetlist, &cache_temporal_input);
			return false;
		}
		default:
			return false;
	}
}

/* Only the direct input of a built-in, unordered MIN may be replaced by
 * its current transition value. In particular, never patch another consumer
 * of the same distance expression or a DISTINCT comparison. */
static bool
route_min(Aggref *ref)
{
	FuncExpr   *fn;
	Node	   *arg;

	if (ref->aggfnoid != F_MIN_FLOAT8 || ref->aggdistinct || ref->aggorder ||
		list_length(ref->args) != 1)
		return false;
	arg = (Node *) linitial_node(TargetEntry, ref->args)->expr;
	if (!IsA(arg, FuncExpr))
		return false;
	fn = (FuncExpr *) arg;
	return list_length(fn->args) == 2 &&
		mobility_cache_kind(linitial(fn->args), false) == MOBILITY_CACHE_TRAJECTORY &&
		mobility_cache_kind(lsecond(fn->args), false) == MOBILITY_CACHE_TRAJECTORY &&
		extension_function(fn->funcid, "st_distance", "ST_Distance",
						   get_extension_oid("postgis", true), "$libdir/postgis-3", true);
}

static bool
route_aggregate(Agg *agg)
{
	if (!vexec_enable_shared_exprs || agg->groupingSets || agg->chain ||
		agg->aggsplit != AGGSPLIT_SIMPLE || agg->aggstrategy == AGG_MIXED)
		return false;
	foreach_node(TargetEntry, tle, agg->plan.targetlist)
		if (IsA(tle->expr, Aggref) && route_min((Aggref *) tle->expr))
			return true;
	return vexec_repeated_motion_metric(agg->plan.targetlist);
}

static Plan *
wrap_trajectory_cache(PlannerGlobal *glob, Plan *plan)
{
	CustomScan *cache = makeNode(CustomScan);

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

static Plan *
add_trajectory_cache(PlannerGlobal *glob, Plan *plan)
{
	ListCell   *lc;
	Node	   *joinqual;
	List	   *seen = NIL;
	bool		cache_temporal_input = true;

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

	if (IsA(plan, Agg) && route_aggregate((Agg *) plan))
		return wrap_trajectory_cache(glob, plan);
	if (!IsA(plan, NestLoop))
		return plan;
	joinqual = (Node *) ((NestLoop *) plan)->join.joinqual;
	if (!(outerPlan(plan)->plan_rows >= 8 &&
		  (has_cacheable_mobility_call(joinqual, &cache_temporal_input) ||
		   rescan_has_trajectory(innerPlan(plan)) ||
		   vexec_geography_distance_plan(innerPlan(plan)))) &&
		!(vexec_enable_shared_exprs && repeated_join_temporal_predicate(joinqual, &seen)))
		return plan;
	return wrap_trajectory_cache(glob, plan);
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
	{
		Plan	   *subplan = add_trajectory_cache(glob, lfirst(lc));

		lfirst(lc) = vexec_geography_distance_plan(subplan) ?
			wrap_trajectory_cache(glob, subplan) : subplan;
	}
}

/* Use MobilityDB's public accessors so the cache does not depend on its
 * serialized temporal types. Check EXECUTE at executor startup, including
 * when a prepared plan is reused under another role. */
static FmgrInfo *
time_accessor(Oid type, const char *name, const char *symbol)
{
	Oid			schema = get_extension_schema(vexec_mobility_extension());
	oidvector  *args = buildoidvector(&type, 1);
	Oid			fn = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid,
									 CStringGetDatum(name), PointerGetDatum(args),
									 ObjectIdGetDatum(schema));
	FmgrInfo   *info;

	pfree(args);
	if (!vexec_mobility_function(fn, name, symbol) || get_func_rettype(fn) != TIMESTAMPTZOID ||
		object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return NULL;
	info = palloc(sizeof(*info));
	fmgr_info(fn, info);
	return info;
}

static TrajectoryEntry *
cache_mobility_datum(TrajectoryCall *call, MobilityCacheKey *key,
					 Datum input, Datum value, bool isnull)
{
	TrajectoryState *s = call->owner;
	TrajectoryEntry *entry;
	Size		result_size = 0;

	if (call->kind != MOBILITY_CACHE_TIME_BOUNDS && !isnull)
		result_size = toast_raw_datum_size(value);
	if (s->used + 128 + result_size > s->budget)
		return NULL;
	entry = hash_search(s->values, key, HASH_ENTER, NULL);
	s->used += 128;
	if (call->kind == MOBILITY_CACHE_TIME_BOUNDS)
	{
		struct varlena *trip = PG_DETOAST_DATUM(input);
		Datum		datum = PointerGetDatum(trip);

		entry->data.period.start = DatumGetTimestampTz(FunctionCall1(call->start, datum));
		entry->data.period.end = DatumGetTimestampTz(FunctionCall1(call->end, datum));
		pfree(trip);
		s->periods++;
	}
	else
	{
		entry->data.trajectory.isnull = isnull;
		entry->data.trajectory.value = (Datum) 0;
		entry->data.trajectory.prepared = false;
		entry->data.trajectory.tree = NULL;
		if (!isnull)
		{
			MemoryContext old = MemoryContextSwitchTo(s->storage);
			struct varlena *copy = PG_DETOAST_DATUM_COPY(value);

			entry->data.trajectory.value = PointerGetDatum(copy);
			s->used += GetMemoryChunkSpace(copy);
			MemoryContextSwitchTo(old);
		}
	}
	return entry;
}

static Datum
temporal_operand(TrajectoryState *s, Datum datum)
{
	struct varlena *input = DatumGetPointer(datum);
	MobilityCacheKey key = {0};
	TrajectoryEntry *entry;
	MemoryContext old;
	struct varlena *copy;

	if (!VARATT_IS_EXTERNAL_ONDISK(input))
		return datum;
	VARATT_EXTERNAL_GET_POINTER(key.toast, input);
	key.kind = MOBILITY_CACHE_OPERAND;
	entry = hash_search(s->values, &key, HASH_FIND, NULL);
	if (entry)
	{
		s->operands++;
		return entry->data.trajectory.value;
	}
	if (s->used + 128 + toast_raw_datum_size(datum) > s->budget)
		return datum;
	old = MemoryContextSwitchTo(s->storage);
	copy = PG_DETOAST_DATUM(datum);
	MemoryContextSwitchTo(old);
	entry = hash_search(s->values, &key, HASH_ENTER, NULL);
	s->used += 128 + GetMemoryChunkSpace(copy);
	entry->data.trajectory.value = PointerGetDatum(copy);
	return entry->data.trajectory.value;
}

static Datum
cached_temporal_pair(PG_FUNCTION_ARGS)
{
	TrajectoryCall *call = fcinfo->flinfo->fn_extra;
	LOCAL_FCINFO(native, 4);
	Datum		value;

	InitFunctionCallInfoData(*native, call->native, fcinfo->nargs, fcinfo->fncollation,
							 fcinfo->context, fcinfo->resultinfo);
	for (int i = 0; i < fcinfo->nargs; i++)
		native->args[i] = fcinfo->args[i];
	if (!PG_ARGISNULL(0) && !PG_ARGISNULL(1) && (fcinfo->nargs == 2 || !PG_ARGISNULL(2)))
		for (int i = 0; i < 2; i++)
			native->args[i].value = temporal_operand(call->owner, fcinfo->args[i].value);
	value = FunctionCallInvoke(native);
	fcinfo->isnull = native->isnull;
	return value;
}

static Datum
cached_mobility_call(PG_FUNCTION_ARGS)
{
	TrajectoryCall *call = fcinfo->flinfo->fn_extra;
	TrajectoryState *s = call->owner;
	struct varlena *input = DatumGetPointer(fcinfo->args[0].value);
	MobilityCacheKey key = {0};
	TrajectoryEntry *entry = NULL;
	LOCAL_FCINFO(native, 2);
	Datum		value;
	bool		external = VARATT_IS_EXTERNAL_ONDISK(input);

	call->projection = NULL;
	if (external)
	{
		VARATT_EXTERNAL_GET_POINTER(key.toast, input);
		key.kind = call->kind;
		if (call->kind == MOBILITY_CACHE_CLIP)
			memcpy(key.window, PG_GETARG_POINTER(1), sizeof(key.window));
		entry = hash_search(s->values, &key, HASH_FIND, NULL);
	}
	if (entry && call->kind != MOBILITY_CACHE_TIME_BOUNDS)
	{
		if (call->kind == MOBILITY_CACHE_CLIP)
			s->clips++;
		else
		{
			s->hits++;
			call->projection = entry;
		}
		fcinfo->isnull = entry->data.trajectory.isnull;
		return entry->data.trajectory.value;
	}
	if (entry)
	{
		TimestampTz instant = DatumGetTimestampTz(fcinfo->args[1].value);

		/* The bounds are inclusive here. Keep the native call for all
		 * boundary timestamps and gaps between sequences. */
		if (instant < entry->data.period.start || instant > entry->data.period.end)
		{
			s->outside_period++;
			PG_RETURN_NULL();
		}
	}

	if (call->kind == MOBILITY_CACHE_TRAJECTORY)
		s->misses++;
	InitFunctionCallInfoData(*native, call->native, 2, fcinfo->fncollation,
							 fcinfo->context, fcinfo->resultinfo);
	native->args[0] = fcinfo->args[0];
	native->args[1] = fcinfo->args[1];
	value = FunctionCallInvoke(native);
	fcinfo->isnull = native->isnull;
	if (!entry && external)
	{
		entry = cache_mobility_datum(call, &key, native->args[0].value, value, native->isnull);
		if (entry && call->kind == MOBILITY_CACHE_TRAJECTORY)
		{
			call->projection = entry;
			return entry->data.trajectory.value;
		}
	}
	return value;
}

static void
patch_mobility_expr(TrajectoryState *s, ExprState *state, bool cache_temporal_input)
{
	if (!state || !(state->flags & EEO_FLAG_INTERPRETER_INITIALIZED))
		return;
	for (int i = 0; i < state->steps_len; i++)
	{
		ExprEvalStep *step = &state->steps[i];
		ExprEvalOp	 op = ExecEvalStepOp(state, step);
		TrajectoryCall *call;
		FmgrInfo   *info;
		MobilityCacheKind kind;
		FmgrInfo   *start = NULL;
		FmgrInfo   *end = NULL;

		if (op != EEOP_FUNCEXPR_STRICT_2 && op != EEOP_FUNCEXPR_STRICT && op != EEOP_FUNCEXPR)
			continue;
		if (step->d.func.fn_addr == cached_mobility_call || step->d.func.fn_addr == cached_temporal_pair)
			continue;
		kind = mobility_cache_kind(step->d.func.finfo->fn_expr, cache_temporal_input);
		if (kind == MOBILITY_CACHE_NONE)
			continue;
		if (kind == MOBILITY_CACHE_TIME_BOUNDS)
		{
			FuncExpr   *func = castNode(FuncExpr, step->d.func.finfo->fn_expr);
			Oid			type = exprType(linitial(func->args));

			start = time_accessor(type, "starttimestamp", "Temporal_start_timestamptz");
			end = time_accessor(type, "endtimestamp", "Temporal_end_timestamptz");
			if (!start || !end)
				continue;
		}
		call = palloc(sizeof(*call));
		call->owner = s;
		call->native = step->d.func.finfo;
		call->kind = kind;
		call->projection = NULL;
		call->start = start;
		call->end = end;
		info = palloc(sizeof(*info));
		*info = *call->native;
		info->fn_extra = call;
		info->fn_addr = kind == MOBILITY_CACHE_OPERAND ? cached_temporal_pair : cached_mobility_call;
		step->d.func.finfo = info;
		step->d.func.fcinfo_data->flinfo = info;
		step->d.func.fn_addr = info->fn_addr;
	}
}

static void
patch_vector_expr(TrajectoryState *s, VexecExpr *expr)
{
	if (!expr)
		return;
	if (expr->kind == VE_FALLBACK)
		patch_mobility_expr(s, expr->state, false);
	for (int i = 0; i < expr->nargs; i++)
		patch_vector_expr(s, expr->args[i]);
}

static void
patch_vector_top(TrajectoryState *s, VexecTop *top)
{
	patch_mobility_expr(s, top->state, false);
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
			patch_mobility_expr(s, state->qual, false);
			if (state->ps_ProjInfo)
				patch_mobility_expr(s, &state->ps_ProjInfo->pi_state, false);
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
					patch_mobility_expr(s, &state->ps_ProjInfo->pi_state, false);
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

static Datum
shared_join_temporal_call(PG_FUNCTION_ARGS)
{
	MobilityJoinCall *call = fcinfo->flinfo->fn_extra;
	MobilityJoinQual *qual = call->qual;

	if (call->generation != qual->generation)
	{
		LOCAL_FCINFO(native, 4);

		InitFunctionCallInfoData(*native, call->native, fcinfo->nargs,
								 fcinfo->fncollation, fcinfo->context, fcinfo->resultinfo);
		for (int i = 0; i < fcinfo->nargs; i++)
			native->args[i] = fcinfo->args[i];
		call->value = FunctionCallInvoke(native);
		call->isnull = native->isnull;
		call->generation = qual->generation;
	}
	else
		qual->owner->filter_reuses++;
	fcinfo->isnull = call->isnull;
	return call->value;
}

static Datum
mobility_join_qual(ExprState *state, ExprContext *econtext, bool *isnull)
{
	MobilityJoinQual *qual = (MobilityJoinQual *) state;

	qual->generation++;
	return ExecEvalExpr(qual->native, econtext, isnull);
}

static void
share_join_temporal_calls(TrajectoryState *s, NestLoopState *loop)
{
	ExprState  *state = loop->js.joinqual;
	MobilityJoinQual *qual = NULL;
	ListCell   *lc;
	List	   *calls = NIL;

	if (!vexec_enable_shared_exprs || !state || !(state->flags & EEO_FLAG_INTERPRETER_INITIALIZED))
		return;
	for (int i = 0; i < state->steps_len; i++)
	{
		ExprEvalStep *step = &state->steps[i];
		ExprEvalOp	 op = ExecEvalStepOp(state, step);

		if ((op == EEOP_FUNCEXPR_STRICT || op == EEOP_FUNCEXPR_STRICT_2) &&
			join_temporal_predicate(step->d.func.finfo->fn_expr))
			calls = lappend(calls, step);
	}
	foreach(lc, calls)
	{
		ExprEvalStep *first = lfirst(lc);
		FmgrInfo   *info = NULL;
		Node	   *expr = first->d.func.finfo->fn_expr;
		ListCell   *other;

		if (first->d.func.fn_addr == shared_join_temporal_call)
			continue;
		for_each_cell(other, calls, lnext(calls, lc))
		{
			ExprEvalStep *step = lfirst(other);

			if (!equal(step->d.func.finfo->fn_expr, expr))
				continue;
			if (!info)
			{
				MobilityJoinCall *call = palloc0(sizeof(*call));

				if (!qual)
				{
					qual = palloc0(sizeof(*qual));
					NodeSetTag(&qual->state, T_ExprState);
					qual->state.flags = EEO_FLAG_IS_QUAL;
					qual->state.evalfunc = mobility_join_qual;
					qual->state.expr = state->expr;
					qual->state.parent = state->parent;
					qual->native = state;
					qual->owner = s;
					loop->js.joinqual = &qual->state;
				}
				call->qual = qual;
				call->native = first->d.func.finfo;
				info = palloc(sizeof(*info));
				*info = *call->native;
				info->fn_extra = call;
				info->fn_addr = shared_join_temporal_call;
				first->d.func.finfo = info;
				first->d.func.fcinfo_data->flinfo = info;
				first->d.func.fn_addr = shared_join_temporal_call;
			}
			step->d.func.finfo = info;
			step->d.func.fcinfo_data->flinfo = info;
			step->d.func.fn_addr = shared_join_temporal_call;
		}
	}
	list_free(calls);
}

typedef struct RouteMinimum
{
	TrajectoryState *owner;
	AggState   *agg;
	int			transno;
	FmgrInfo   *native;
	TrajectoryCall *inputs[2];
	bool		probe_fragments;
} RouteMinimum;

/* The fragment checks rely on the point/segment implementation in this
 * release. Other versions still benefit from the box-only search. */
static bool
route_probe_supported(void)
{
	Oid			ext = get_extension_oid("postgis", true);
	HeapTuple	tuple = SearchSysCache1(EXTENSIONOID, ObjectIdGetDatum(ext));
	char	   *version;
	bool		ok;

	if (!HeapTupleIsValid(tuple))
		return false;
	version = TextDatumGetCString(SysCacheGetAttrNotNull(EXTENSIONOID, tuple,
													   Anum_pg_extension_extversion));
	ok = strcmp(version, "3.7.0") == 0;
	pfree(version);
	ReleaseSysCache(tuple);
	return ok;
}

/* Only cache trees over the query-owned geometry. A tuple-context address
 * can be reused on the very next row, including during hash spill replay. */
static VexecRouteTree *
prepared_route(TrajectoryCall *input, Datum value)
{
	TrajectoryEntry *entry = input ? input->projection : NULL;
	TrajectoryState *s;

	if (!entry || entry->data.trajectory.value != value)
		return NULL;
	s = input->owner;
	if (!entry->data.trajectory.prepared)
	{
		MemoryContext old = MemoryContextSwitchTo(s->storage);
		VexecRouteTree *tree = vexec_route_tree(value, s->budget - Min(s->used, s->budget));

		MemoryContextSwitchTo(old);
		entry->data.trajectory.prepared = true;
		entry->data.trajectory.tree = tree;
		if (tree)
		{
			s->used += GetMemoryChunkSpace(tree);
			s->tree_builds++;
		}
	}
	else if (entry->data.trajectory.tree)
		s->tree_reuses++;
	return entry->data.trajectory.tree;
}

static Datum
route_distance(PG_FUNCTION_ARGS)
{
	RouteMinimum *call = fcinfo->flinfo->fn_extra;
	AggStatePerGroup groups = call->agg->all_pergroups[0];
	LOCAL_FCINFO(native, 2);
	Datum		value;

	InitFunctionCallInfoData(*native, call->native, 2, fcinfo->fncollation,
							 fcinfo->context, fcinfo->resultinfo);
	/* PostgreSQL selects a fresh group before evaluating the arguments.
	 * Never retain a group pointer across tuples, spill or rescan. */
	if (groups)
	{
		AggStatePerGroup group = &groups[call->transno];
		bool		has_minimum = !group->noTransValue && !group->transValueIsNull;
		Datum		left = PG_GETARG_DATUM(0);
		Datum		right = PG_GETARG_DATUM(1);
		VexecRouteTree *a = prepared_route(call->inputs[0], left);
		VexecRouteTree *b = prepared_route(call->inputs[1], right);
		VexecRouteStats *stats = &call->owner->route_stats;
		FunctionCallInfo probe = call->probe_fragments ? native : NULL;

		if (has_minimum)
		{
			double		best = DatumGetFloat8(group->transValue);

			if (a && b ? vexec_route_tree_excluded(a, b, best, probe, stats) :
				vexec_route_min_excluded(left, right, best))
			{
				call->owner->distance_skips++;
				return group->transValue;
			}
		}
		if (probe && a && b && vexec_route_crosses(a, b, probe, stats))
			PG_RETURN_FLOAT8(0.0);
	}
	call->owner->full_distances++;
	native->isnull = false;
	native->args[0] = fcinfo->args[0];
	native->args[1] = fcinfo->args[1];
	value = FunctionCallInvoke(native);
	fcinfo->isnull = native->isnull;
	return value;
}

static void
patch_route_aggregate(TrajectoryState *s, AggState *agg)
{
	ExprState  *state = agg->phase->evaltrans;

	if (!state || !(state->flags & EEO_FLAG_INTERPRETER_INITIALIZED))
		return;
	patch_mobility_expr(s, state, false);
	vexec_share_motion_metrics(state, &s->metrics);
	for (int t = 0; t < agg->numtrans; t++)
	{
		AggStatePerTrans trans = &agg->pertrans[t];

		if (!route_min(trans->aggref))
			continue;
		for (int i = 0; i < state->steps_len; i++)
		{
			ExprEvalStep *step = &state->steps[i];
			RouteMinimum *call;
			FmgrInfo   *info;

			if (ExecEvalStepOp(state, step) != EEOP_FUNCEXPR_STRICT_2 ||
				step->resvalue != &trans->transfn_fcinfo->args[1].value ||
				!equal(step->d.func.finfo->fn_expr,
					   linitial_node(TargetEntry, trans->aggref->args)->expr))
				continue;
			call = palloc0(sizeof(*call));
			call->owner = s;
			call->agg = agg;
			call->transno = t;
			call->probe_fragments = route_probe_supported();
			call->native = step->d.func.finfo;
			/* Link only the two steps writing this exact call's arguments. */
			for (int j = 0; j < i; j++)
			{
				ExprEvalStep *arg = &state->steps[j];

				if (ExecEvalStepOp(state, arg) != EEOP_FUNCEXPR_STRICT_2 ||
					arg->d.func.fn_addr != cached_mobility_call)
					continue;
				for (int k = 0; k < 2; k++)
					if (arg->resvalue == &step->d.func.fcinfo_data->args[k].value)
						call->inputs[k] = arg->d.func.finfo->fn_extra;
			}
			info = palloc(sizeof(*info));
			*info = *call->native;
			info->fn_extra = call;
			info->fn_addr = route_distance;
			step->d.func.finfo = info;
			step->d.func.fcinfo_data->flinfo = info;
			step->d.func.fn_addr = route_distance;
		}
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
	if (!IsA(child, NestLoopState) &&
		!(IsA(child, AggState) && route_aggregate((Agg *) child->plan)))
	{
		s->distance = vexec_geography_distance_begin(child);
		return;
	}
	if (IsA(child, NestLoopState))
		s->distance = vexec_geography_distance_begin(innerPlanState(child));
	s->storage = AllocSetContextCreate(estate->es_query_cxt, "trajectory cache", ALLOCSET_SMALL_SIZES);
	s->budget = Min((Size) work_mem * 512, 32 * 1024 * 1024);
	ctl.keysize = sizeof(MobilityCacheKey);
	ctl.entrysize = sizeof(TrajectoryEntry);
	ctl.hcxt = s->storage;
	s->values = hash_create("trajectory cache", 32, &ctl, HASH_BLOBS | HASH_ELEM | HASH_CONTEXT);
	if (IsA(child, AggState))
	{
		patch_route_aggregate(s, (AggState *) child);
		return;
	}
	patch_mobility_expr(s, ((NestLoopState *) child)->js.joinqual, true);
	share_join_temporal_calls(s, (NestLoopState *) child);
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
		if (s->clips)
			ExplainPropertyUInteger("Temporal Clip Reuses", NULL, s->clips, es);
		if (s->operands)
			ExplainPropertyUInteger("Temporal Operand Reuses", NULL, s->operands, es);
		if (s->periods)
		{
			ExplainPropertyInteger("Temporal Bounds Cached", NULL, s->periods, es);
			ExplainPropertyInteger("Lookups Outside Temporal Bounds", NULL, s->outside_period, es);
		}
		if (s->distance_skips)
			ExplainPropertyUInteger("Route Distances Pruned", NULL, s->distance_skips, es);
		if (s->tree_builds)
		{
			ExplainPropertyUInteger("Route Trees Built", NULL, s->tree_builds, es);
			ExplainPropertyUInteger("Route Tree Reuses", NULL, s->tree_reuses, es);
		}
		if (s->route_stats.leaf_tests)
			ExplainPropertyUInteger("Route Leaf Tests", NULL, s->route_stats.leaf_tests, es);
		if (s->route_stats.ties)
			ExplainPropertyUInteger("Route Ties Excluded", NULL, s->route_stats.ties, es);
		if (s->route_stats.crossings)
			ExplainPropertyUInteger("Route Crossings", NULL, s->route_stats.crossings, es);
		if (s->full_distances)
			ExplainPropertyUInteger("Route Full Distances", NULL, s->full_distances, es);
		if (s->metrics)
			ExplainPropertyUInteger("Motion Metric Reuses", NULL, s->metrics, es);
		if (s->filter_reuses)
			ExplainPropertyInteger("Temporal Join Filter Reuses", NULL, s->filter_reuses, es);
		ExplainPropertyInteger("Trajectory Cache Bytes", NULL, s->used, es);
		vexec_geography_distance_explain(s->distance, es);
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
