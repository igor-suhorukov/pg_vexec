/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Cache MobilityDB's trajectory projection across correlated geography probes. */
#include "postgres.h"

#include "access/detoast.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/explain_format.h"
#include "commands/extension.h"
#include "executor/execExpr.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "varatt.h"

#include "exec/exec.h"
#include "plan/plan.h"

typedef struct GeographySignature
{
	int32		srid;
	bool		has_z;
} GeographySignature;

typedef struct TrajectoryKey
{
	struct varlena *raw;
	Size		size;
} TrajectoryKey;

typedef struct TrajectoryDistanceEntry
{
	TrajectoryKey key;
	Datum		path;
	GeographySignature signature;
	Size		charge;
	struct TrajectoryDistanceEntry *previous_inline;
} TrajectoryDistanceEntry;

struct VexecGeographyDistance
{
	MemoryContext storage;
	HTAB	   *paths;
	TrajectoryDistanceEntry *inline_paths;
	TrajectoryKey probe;
	GeographySignature signature;
	bool		probe_valid;
	bool		repeated_probe;
	Size		used;
	Size		budget;
	uint64		hits;
	FmgrInfo	trajectory;
	FmgrInfo	distance;
	FmgrInfo	box;
	FmgrInfo	srid;
	FmgrInfo	has_z;
	FmgrInfo	is_geodetic;
};

typedef struct GeographyDistanceCall
{
	VexecGeographyDistance *memo;
	FmgrInfo   *native;
	int			trip_arg;
} GeographyDistanceCall;

/* Match the exact operator overload used by MobilityDB's GiST and SP-GiST
 * classes. The trip belongs to the scan and the geography is supplied by
 * the outer query. */
static int
distance_args(Node *node)
{
	OpExpr	   *op;
	Oid			fn;
	Oid			type;
	Oid			schema;
	Var		   *trip;
	Param	   *probe;
	int			trip_arg;

	if (!IsA(node, OpExpr))
		return -1;
	op = castNode(OpExpr, node);
	if (op->opretset || op->opresulttype != FLOAT8OID ||
		list_length(op->args) != 2)
		return -1;
	if (IsA(linitial(op->args), Var) && IsA(lsecond(op->args), Param))
		trip_arg = 0;
	else if (IsA(linitial(op->args), Param) && IsA(lsecond(op->args), Var))
		trip_arg = 1;
	else
		return -1;
	trip = list_nth_node(Var, op->args, trip_arg);
	probe = list_nth_node(Param, op->args, 1 - trip_arg);
	if (probe->paramkind != PARAM_EXEC || trip->varattno <= 0)
		return -1;
	fn = get_opcode(op->opno);
	if (!vexec_mobility_function(fn, "nearestapproachdistanceopr",
								trip_arg == 0 ? "NAD_tgeo_geo_opr" : "NAD_geo_tgeo_opr"))
		return -1;
	schema = get_extension_schema(vexec_mobility_extension());
	type = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
						   CStringGetDatum("tgeogpoint"), ObjectIdGetDatum(schema));
	return trip->vartype == type ? trip_arg : -1;
}

static bool
distance_leaf(Plan *plan)
{
	return IsA(plan, SeqScan) || IsA(plan, IndexScan) || (IsA(plan, CustomScan) &&
		((CustomScan *) plan)->methods == vexec_scan_methods());
}

static bool
distance_input(Plan *plan)
{
	return IsA(plan, Agg) || IsA(plan, Result) || IsA(plan, Limit) ||
		IsA(plan, Sort) || IsA(plan, IncrementalSort) || IsA(plan, Material) ||
		(IsA(plan, CustomScan) && ((CustomScan *) plan)->methods == vexec_sort_methods());
}

bool
vexec_geography_distance_plan(Plan *plan)
{
	if (!vexec_enable_shared_exprs)
		return false;
	while (plan && distance_input(plan))
		plan = outerPlan(plan);
	if (!plan || !distance_leaf(plan) || plan->parallel_aware)
		return false;
	if (IsA(plan, IndexScan))
	{
		ListCell   *lc;

		/* The access method still owns lower bounds and reordering. Only
		 * share the projection in PostgreSQL's exact ordering recheck. */
		foreach(lc, ((IndexScan *) plan)->indexorderbyorig)
			if (distance_args(lfirst(lc)) >= 0)
				return true;
	}
	else
		foreach_node(TargetEntry, target, plan->targetlist)
			if (distance_args((Node *) target->expr) >= 0)
				return true;
	return false;
}

static bool
distance_helper(FmgrInfo *info, const char *name, const char *symbol,
				int nargs, const Oid *types)
{
	Oid			schema = get_extension_schema(vexec_mobility_extension());
	oidvector  *args = buildoidvector(types, nargs);
	Oid			fn = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid,
									 CStringGetDatum(name), PointerGetDatum(args),
									 ObjectIdGetDatum(schema));

	pfree(args);
	if (!vexec_mobility_function(fn, name, symbol) ||
		object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return false;
	fmgr_info(fn, info);
	return true;
}

static uint32
trajectory_key_hash(const void *value, Size size)
{
	const TrajectoryKey *key = value;

	return hash_combine((uint32) key->size,
						hash_bytes((const unsigned char *) key->raw, Min(key->size, 96)));
}

static int
trajectory_key_cmp(const void *a, const void *b, Size size)
{
	const TrajectoryKey *first = a;
	const TrajectoryKey *second = b;

	return first->size == second->size ? memcmp(first->raw, second->raw, first->size) : 1;
}

/* Read the SRID and Z flag in the four-byte GSERIALIZED v2 prefix. Unknown
 * versions use the original expression. The format is documented by
 * PostGIS in liblwgeom/gserialized.txt. */
static bool
geography_signature(Datum value, GeographySignature *signature)
{
	struct varlena *raw = DatumGetPointer(value);
	struct varlena *head = raw;
	bool		valid = false;

	if (VARATT_IS_EXTERNAL(raw) || VARATT_IS_COMPRESSED(raw))
		head = PG_DETOAST_DATUM_SLICE(value, 0, 4);
	if (VARSIZE_ANY_EXHDR(head) >= 4)
	{
		const unsigned char *bytes = (const unsigned char *) VARDATA_ANY(head);
		unsigned char flags = bytes[3];

		/* Version 2, geodetic, with the reserved bit clear. */
		if ((flags & 0xd8) == 0x48)
		{
			int32		srid = ((bytes[0] & 0x1f) << 16) | (bytes[1] << 8) | bytes[2];

			signature->srid = srid >= 0x100000 ? srid - 0x200000 : srid;
			signature->has_z = (flags & 0x01) != 0;
			valid = true;
		}
	}
	if (head != raw)
		pfree(head);
	return valid;
}

static bool
select_probe(VexecGeographyDistance *s, Datum value)
{
	struct varlena *raw = DatumGetPointer(value);
	TrajectoryKey key = {raw, VARSIZE_ANY(raw)};

	if (key.size > s->budget / 16 ||
		(VARATT_IS_EXTERNAL(raw) && !VARATT_IS_EXTERNAL_ONDISK(raw)))
		return false;
	if (!s->probe.raw || trajectory_key_cmp(&key, &s->probe, 0) != 0)
	{
		if (s->probe.raw)
		{
			pfree(s->probe.raw);
			s->repeated_probe = true;
		}
		s->probe.raw = MemoryContextAlloc(s->storage, key.size);
		s->probe.size = key.size;
		memcpy(s->probe.raw, raw, key.size);
		s->probe_valid = geography_signature(value, &s->signature);
	}
	/* A single probe has no later scan in which to reuse a path. */
	return s->repeated_probe && s->probe_valid;
}

static void
remember_trajectory(VexecGeographyDistance *s, TrajectoryKey *key, Datum trip)
{
	TrajectoryDistanceEntry *entry;
	GeographySignature signature;
	Datum		box;
	Datum		path;
	Datum		copy;
	TrajectoryKey saved;
	Size		path_size;
	Size		charge;
	bool		external = VARATT_IS_EXTERNAL_ONDISK(key->raw);
	MemoryContext old;

	if (s->used + 128 + key->size >= s->budget && (!external || !s->inline_paths))
		return;
	box = FunctionCall1(&s->box, trip);
	signature.srid = DatumGetInt32(FunctionCall1(&s->srid, box));
	signature.has_z = DatumGetBool(FunctionCall1(&s->has_z, box));
	if (!DatumGetBool(FunctionCall1(&s->is_geodetic, box)) ||
		signature.srid != s->signature.srid || signature.has_z != s->signature.has_z)
	{
		pfree(DatumGetPointer(box));
		return;
	}
	pfree(DatumGetPointer(box));
	path = FunctionCall2(&s->trajectory, trip, BoolGetDatum(false));
	path_size = toast_raw_datum_size(path);
	if (128 + key->size + path_size > s->budget ||
		(s->used + 128 + key->size + path_size > s->budget && (!external || !s->inline_paths)))
		return;
	old = MemoryContextSwitchTo(s->storage);
	saved.size = key->size;
	saved.raw = palloc(saved.size);
	memcpy(saved.raw, key->raw, saved.size);
	copy = PointerGetDatum(PG_DETOAST_DATUM_COPY(path));
	charge = 128 + GetMemoryChunkSpace(saved.raw) + GetMemoryChunkSpace(DatumGetPointer(copy));
	MemoryContextSwitchTo(old);

	/* An on-disk trip pays for both detoasting and building the path.
	 * Keep those projections ahead of inline trips when they compete for
	 * memory, including when the on-disk inputs appear late in the scan. */
	while (external && s->used + charge > s->budget && s->inline_paths)
	{
		TrajectoryDistanceEntry *victim = s->inline_paths;
		TrajectoryKey victim_key = victim->key;
		Datum		victim_path = victim->path;

		s->inline_paths = victim->previous_inline;
		s->used -= victim->charge;
		hash_search(s->paths, &victim_key, HASH_REMOVE, NULL);
		pfree(victim_key.raw);
		pfree(DatumGetPointer(victim_path));
	}
	if (s->used + charge > s->budget)
	{
		pfree(saved.raw);
		pfree(DatumGetPointer(copy));
		return;
	}
	entry = hash_search(s->paths, &saved, HASH_ENTER, NULL);
	entry->path = copy;
	entry->signature = signature;
	entry->charge = charge;
	if (!external)
	{
		entry->previous_inline = s->inline_paths;
		s->inline_paths = entry;
	}
	s->used += charge;
}

static Datum
cached_geography_distance(PG_FUNCTION_ARGS)
{
	GeographyDistanceCall *call = fcinfo->flinfo->fn_extra;
	VexecGeographyDistance *s = call->memo;
	Datum		trip = fcinfo->args[call->trip_arg].value;
	Datum		probe = fcinfo->args[1 - call->trip_arg].value;
	struct varlena *raw = DatumGetPointer(trip);
	TrajectoryKey key = {raw, VARSIZE_ANY(raw)};
	TrajectoryDistanceEntry *entry = NULL;
	LOCAL_FCINFO(native, 3);
	Datum		result;
	bool		cacheable = select_probe(s, probe) &&
		(!VARATT_IS_EXTERNAL(raw) || VARATT_IS_EXTERNAL_ONDISK(raw));

	if (cacheable)
		entry = hash_search(s->paths, &key, HASH_FIND, NULL);
	/* NAD_tgeo_geo uses the same geog_distance kernel for same-dimension
	 * inputs. Mixed dimensions go through its own normalization. */
	if (entry && entry->signature.srid == s->signature.srid &&
		entry->signature.has_z == s->signature.has_z)
	{
		InitFunctionCallInfoData(*native, &s->distance, 3, fcinfo->fncollation,
								 fcinfo->context, fcinfo->resultinfo);
		native->args[0] = (NullableDatum) {entry->path, false};
		native->args[1] = (NullableDatum) {probe, false};
		native->args[2] = (NullableDatum) {BoolGetDatum(true), false};
		s->hits++;
		result = FunctionCallInvoke(native);
		fcinfo->isnull = native->isnull;
		return result;
	}
	InitFunctionCallInfoData(*native, call->native, 2, fcinfo->fncollation,
							 fcinfo->context, fcinfo->resultinfo);
	native->args[0] = fcinfo->args[0];
	native->args[1] = fcinfo->args[1];
	result = FunctionCallInvoke(native);
	fcinfo->isnull = native->isnull;
	if (cacheable && !entry && !native->isnull)
		remember_trajectory(s, &key, trip);
	return result;
}

static VexecGeographyDistance *
distance_memo(ExprEvalStep *step, int trip_arg)
{
	OpExpr	   *op = castNode(OpExpr, step->d.func.finfo->fn_expr);
	Oid			trip = exprType(list_nth(op->args, trip_arg));
	Oid			probe = exprType(list_nth(op->args, 1 - trip_arg));
	Oid			trajectory_args[2] = {trip, BOOLOID};
	Oid			distance_args[3] = {probe, probe, BOOLOID};
	Oid			box;
	HASHCTL		ctl = {0};
	VexecGeographyDistance *s = palloc0(sizeof(*s));

	if (!distance_helper(&s->trajectory, "trajectory", "Tpoint_trajectory", 2, trajectory_args) ||
		get_func_rettype(s->trajectory.fn_oid) != probe ||
		!distance_helper(&s->distance, "distance", "Geo_distance", 3, distance_args) ||
		!distance_helper(&s->box, "stbox", "Tspatial_to_stbox", 1, &trip))
		return NULL;
	box = get_func_rettype(s->box.fn_oid);
	if (!distance_helper(&s->srid, "srid", "Stbox_srid", 1, &box) ||
		!distance_helper(&s->has_z, "hasz", "Stbox_hasz", 1, &box) ||
		!distance_helper(&s->is_geodetic, "isgeodetic", "Stbox_isgeodetic", 1, &box))
		return NULL;
	s->storage = AllocSetContextCreate(CurrentMemoryContext, "geography distance cache", ALLOCSET_DEFAULT_SIZES);
	s->budget = (Size) Min(work_mem, 32 * 1024) * 1024;
	ctl.keysize = sizeof(TrajectoryKey);
	ctl.entrysize = sizeof(TrajectoryDistanceEntry);
	ctl.hash = trajectory_key_hash;
	ctl.match = trajectory_key_cmp;
	ctl.hcxt = s->storage;
	s->paths = hash_create("geography distance trajectories", 32, &ctl,
						   HASH_ELEM | HASH_FUNCTION | HASH_COMPARE | HASH_CONTEXT);
	return s;
}

static void
patch_distance_expr(VexecGeographyDistance **memo, ExprState *state)
{
	if (!state || !(state->flags & EEO_FLAG_INTERPRETER_INITIALIZED))
		return;
	for (int i = 0; i < state->steps_len; i++)
	{
		ExprEvalStep *step = &state->steps[i];
		GeographyDistanceCall *call;
		FmgrInfo   *info;
		int			trip_arg;

		if (ExecEvalStepOp(state, step) != EEOP_FUNCEXPR_STRICT_2 ||
			step->d.func.fn_addr == cached_geography_distance)
			continue;
		trip_arg = distance_args(step->d.func.finfo->fn_expr);
		if (trip_arg < 0)
			continue;
		if (!*memo)
			*memo = distance_memo(step, trip_arg);
		if (!*memo)
			return;
		call = palloc(sizeof(*call));
		call->memo = *memo;
		call->native = step->d.func.finfo;
		call->trip_arg = trip_arg;
		info = palloc(sizeof(*info));
		*info = *call->native;
		info->fn_extra = call;
		info->fn_addr = cached_geography_distance;
		step->d.func.finfo = info;
		step->d.func.fcinfo_data->flinfo = info;
		step->d.func.fn_addr = cached_geography_distance;
	}
}

VexecGeographyDistance *
vexec_geography_distance_begin(PlanState *state)
{
	VexecGeographyDistance *memo = NULL;

	if (!state || !vexec_geography_distance_plan(state->plan))
		return NULL;
	while (state && distance_input(state->plan))
		state = outerPlanState(state);
	if (!state)
		return NULL;
	if (state->ps_ProjInfo)
		patch_distance_expr(&memo, &state->ps_ProjInfo->pi_state);
	if (IsA(state, IndexScanState))
	{
		foreach_node(ExprState, orderby, ((IndexScanState *) state)->indexorderbyorig)
			patch_distance_expr(&memo, orderby);
	}
	if (IsA(state, CustomScanState))
	{
		VexecNode  *scan = (VexecNode *) state;

		for (int i = 0; i < scan->ntargets; i++)
		{
			VexecTop   *target = &scan->targets[i];

			patch_distance_expr(&memo, target->state);
			if (target->eager && target->eager->kind == VE_FALLBACK)
				patch_distance_expr(&memo, target->eager->state);
		}
	}
	return memo;
}

void
vexec_geography_distance_explain(VexecGeographyDistance *memo, ExplainState *es)
{
	if (memo)
	{
		ExplainPropertyInteger("Geography Trajectory Reuses", NULL, memo->hits, es);
		ExplainPropertyInteger("Geography Trajectory Cache Bytes", NULL, memo->used, es);
	}
}
