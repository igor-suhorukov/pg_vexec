/* SPDX-License-Identifier: Apache-2.0 */
/* Optional batch entry points for the SFUNC of a PostgreSQL aggregate. */
#include "postgres.h"

#include "access/transam.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "executor/execExpr.h"
#include "common/hashfn.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "parser/parse_agg.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/expandeddatum.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

#include "exec/aggtrans.h"
#include "exec/vector_udf.h"
#include "expr/kernel.h"

PG_FUNCTION_INFO_V1(vexec_batch_state);
PG_FUNCTION_INFO_V1(vexec_batch_aggregate);

/* A scalar SQL transition returns its reducer's result for a singleton. */
Datum
vexec_batch_state(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();
	PG_RETURN_DATUM(PG_GETARG_DATUM(0));
}

/* A native SFUNC opts in with SUPPORT. Core has no planner request to handle. */
Datum
vexec_batch_aggregate(PG_FUNCTION_ARGS)
{
	PG_RETURN_POINTER(NULL);
}

static bool
is_marker(Oid id, const char *name, PGFunction fn)
{
	FmgrInfo	info;

	if (!OidIsValid(id) || get_func_namespace(id) != get_namespace_oid("vexec", true) ||
		strcmp(get_func_name(id), name) != 0 || func_volatile(id) == PROVOLATILE_VOLATILE ||
		!vexec_kernel_permitted(id) ||
		object_aclcheck(ProcedureRelationId, id, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return false;
	fmgr_info(id, &info);
	return info.fn_addr == fn;
}

static bool
is_argument(Node *node, int number, Oid type)
{
	return IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXTERN &&
		((Param *) node)->paramid == number && ((Param *) node)->paramtype == type;
}

/* Only a parsed RETURN of exactly batch_state(f(state, ARRAY[x], ...)).
 * OIDs and dependencies belong to PostgreSQL, including across renames. */
static Oid
sql_reducer(HeapTuple tuple, Oid state, Oid *inputs, int n, Oid *collation)
{
	bool		isnull;
	Datum		body = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_prosqlbody, &isnull);
	Node	   *tree;
	Query	   *query;
	FuncExpr   *marker;
	FuncExpr   *fn;
	Expr	   *expr;
	ListCell   *lc;
	int			i = 0;

	if (isnull)
		return InvalidOid;
	tree = stringToNode(TextDatumGetCString(body));
	if (!IsA(tree, Query))
		return InvalidOid;
	query = (Query *) tree;
	if (!query->isReturn || list_length(query->targetList) != 1)
		return InvalidOid;
	expr = linitial_node(TargetEntry, query->targetList)->expr;
	if (!IsA(expr, FuncExpr))
		return InvalidOid;
	marker = (FuncExpr *) expr;
	if (marker->funcresulttype != state || list_length(marker->args) != 1 ||
		!IsA(linitial(marker->args), FuncExpr) ||
		!is_marker(marker->funcid, "batch_state", vexec_batch_state))
		return InvalidOid;
	fn = linitial_node(FuncExpr, marker->args);
	if (fn->funcresulttype != state || fn->funcretset || fn->funcvariadic ||
		list_length(fn->args) != n + 1 || !is_argument(linitial(fn->args), 1, state))
		return InvalidOid;
	for_each_from(lc, fn->args, 1)
	{
		ArrayExpr  *array = lfirst(lc);

		if (!IsA(array, ArrayExpr) || array->multidims || list_length(array->elements) != 1 ||
			array->element_typeid != inputs[i] ||
			!is_argument(linitial(array->elements), i + 2, inputs[i]))
			return InvalidOid;
		i++;
	}
	/* Core executes this already-analyzed SQL body with its recorded collation. */
	*collation = fn->inputcollid;
	return fn->funcid;
}

static bool
parallel_compatible(char scalar, char batch)
{
	return batch == PROPARALLEL_SAFE || scalar == PROPARALLEL_UNSAFE || scalar == batch;
}

static bool
bind_transition(Aggref *agg, AggSplit split, Oid sfunc, Oid state, VexecAggTrans *t, AggState *aggstate)
{
	const VexecVectorKernels *vector;
	Oid			inputs[FUNC_MAX_ARGS];
	Oid			signature[FUNC_MAX_ARGS];
	Oid			batch = InvalidOid;
	Oid			collation = agg->inputcollid;
	HeapTuple	tuple;
	Form_pg_proc proc;
	HeapTuple	cbtuple;
	Form_pg_proc cb;
	bool		native;
	bool		ok;
	int			n;

	if (agg->aggfnoid < FirstNormalObjectId || DO_AGGSPLIT_COMBINE(split) ||
		agg->aggdistinct || (agg->aggorder && !AGGKIND_IS_ORDERED_SET(agg->aggkind)) ||
		agg->aggvariadic || object_access_hook)
		return false;
	if (sfunc < FirstNormalObjectId || !vexec_kernel_permitted(sfunc))
		return false;
	vector = vexec_vector_bind(sfunc, vexec_layout_config().format == VEXEC_FORMAT_ARROW);
	if (vector && vector->transition)
	{
		if (t)
		{
			t->vector = vector;
			t->batchfn = t->pertrans->transfn_fcinfo;
		}
		return true;
	}
	n = get_aggregate_argtypes(agg, inputs);
	if (n < 1 || n >= FUNC_MAX_ARGS)
		return false;
	if (IsPolymorphicType(state))
		state = resolve_aggregate_transtype(agg->aggfnoid, state, inputs, n);
	if (agg->aggdirectargs)
	{
		int direct = list_length(agg->aggdirectargs);
		n -= direct;
		memmove(inputs, inputs + direct, n * sizeof(Oid));
	}
	signature[0] = state;
	for (int i = 0; i < n; i++)
	{
		signature[i + 1] = get_array_type(inputs[i]);
		if (!OidIsValid(signature[i + 1]) || OidIsValid(get_base_element_type(inputs[i])))
			return false;
	}
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(sfunc));
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	if (proc->provolatile == PROVOLATILE_VOLATILE || proc->pronargs != n + 1)
	{
		ReleaseSysCache(tuple);
		return false;
	}
	native = is_marker(proc->prosupport, "batch_aggregate", vexec_batch_aggregate);
	if (native)
		batch = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid,
							   CStringGetDatum(NameStr(proc->proname)),
							   PointerGetDatum(buildoidvector(signature, n + 1)),
							   ObjectIdGetDatum(proc->pronamespace));
	else if (proc->prolang == SQLlanguageId)
		batch = sql_reducer(tuple, state, inputs, n, &collation);
	if (!OidIsValid(batch) || !vexec_kernel_permitted(batch) ||
		object_aclcheck(ProcedureRelationId, batch, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
	{
		ReleaseSysCache(tuple);
		return false;
	}
	cbtuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(batch));
	cb = (Form_pg_proc) GETSTRUCT(cbtuple);
	ok = cb->prokind == PROKIND_FUNCTION && !cb->proretset && !OidIsValid(cb->provariadic) &&
		cb->provolatile != PROVOLATILE_VOLATILE &&
		(proc->provolatile != PROVOLATILE_IMMUTABLE || cb->provolatile == PROVOLATILE_IMMUTABLE) &&
		parallel_compatible(proc->proparallel, cb->proparallel) &&
		parallel_compatible(func_parallel(agg->aggfnoid), cb->proparallel) &&
		(!native || !cb->proisstrict || proc->proisstrict) &&
		(!native || (proc->proowner == cb->proowner && cb->prorettype == state));
	ReleaseSysCache(cbtuple);
	ReleaseSysCache(tuple);
	if (ok && t)
	{
		Expr	   *expr;
		FmgrInfo   *info = palloc_object(FmgrInfo);

		build_aggregate_transfn_expr(signature + 1, n, 0, false, state, collation,
									 batch, InvalidOid, &expr, NULL);
		fmgr_info(batch, info);
		fmgr_info_set_expr((Node *) expr, info);
		t->batchfn = (FunctionCallInfo) palloc(SizeForFunctionCallInfo(n + 1));
		InitFunctionCallInfoData(*t->batchfn, info, n + 1, collation,
								 native ? (Node *) aggstate : NULL, NULL);
	}
	return ok;
}

bool
vexec_window_batch_possible(Aggref *agg, Oid sfunc, Oid state)
{
	return bind_transition(agg, AGGSPLIT_SIMPLE, sfunc, state, NULL, NULL);
}

bool
vexec_agg_batch_bind(Aggref *agg, AggSplit split, VexecAggTrans *t, AggState *aggstate)
{
	Oid sfunc, state;

	if (t)
	{
		sfunc = t->pertrans->transfn_oid;
		state = t->pertrans->aggtranstype;
	}
	else
	{
		HeapTuple	at = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(agg->aggfnoid));
		Form_pg_aggregate a;

		if (!HeapTupleIsValid(at))
			return false;
		a = (Form_pg_aggregate) GETSTRUCT(at);
		sfunc = a->aggtransfn;
		state = a->aggtranstype;
		ReleaseSysCache(at);
	}
	return bind_transition(agg, split, sfunc, state, t, aggstate);
}

static void
batch_arguments(VexecAggTrans *t, VexecBatch *work, VexecVec **args, int *rows, int n)
{
	Datum	   *values;
	bool	   *nulls;
	int			lower = 1;

	values = palloc_array(Datum, n);
	nulls = palloc_array(bool, n);
	for (int i = 0; i < t->nargs; i++)
	{
		const VexecType *type = args[i]->type;
		ArrayType  *array;

		for (int j = 0; j < n; j++)
			values[j] = vexec_vec_datum(work, args[i], rows[j], &nulls[j]);
		array = construct_md_array(values, nulls, 1, &n, &lower, type->typid,
								   type->typlen, type->typbyval, type->typalign);
		t->batchfn->args[i + 1].value = PointerGetDatum(array);
		t->batchfn->args[i + 1].isnull = false;
	}
}

/* The caller has applied FILTER and removed strict NULL inputs. PostgreSQL
 * seeds a strict transition without INITCOND from the first accepted row. */
static void
advance_run(VexecAggTrans *t, AggState *aggstate, AggStatePerGroup group,
			VexecBatch *work, VexecVec **args, int *rows, int n)
{
	AggStatePerTrans pt = t->pertrans;
	MemoryContext old;

	if (pt->transfn.fn_strict && group->noTransValue)
	{
		Datum		seed[FUNC_MAX_ARGS];
		bool		isnull[FUNC_MAX_ARGS];

		for (int i = 0; i < t->nargs; i++)
			seed[i] = vexec_vec_datum(work, args[i], rows[0], &isnull[i]);
		vexec_aggtrans_advance(t, aggstate, group, seed, isnull);
		rows++;
		n--;
	}
	if (!n || ((pt->transfn.fn_strict || t->batchfn->flinfo->fn_strict) && group->transValueIsNull))
		return;
	old = MemoryContextSwitchTo(aggstate->tmpcontext->ecxt_per_tuple_memory);
	batch_arguments(t, work, args, rows, n);
	vexec_agg_invoke(aggstate, pt, group, t->batchfn);
	t->batch_calls++;
	t->batch_rows += n;
	MemoryContextSwitchTo(old);
}

static bool
has_null(VexecVec **args, int nargs, int row)
{
	for (int i = 0; i < nargs; i++)
		if (vexec_vec_isnull(args[i], row))
			return true;
	return false;
}

static void
advance_vector_row(VexecAggTrans *t, AggState *aggstate, AggStatePerGroup group,
				   VexecBatch *work, VexecVec **args, int row)
{
	Datum		values[FUNC_MAX_ARGS];
	bool		nulls[FUNC_MAX_ARGS];

	for (int i = 0; i < t->nargs; i++)
		values[i] = vexec_vec_datum(work, args[i], row, &nulls[i]);
	vexec_aggtrans_advance(t, aggstate, group, values, nulls);
}

/* Number groups in order of their first selected row. Only group numbers,
 * row indices and state handles are gathered, never the input payloads. */
static void
advance_vector(VexecAggTrans *t, AggState *aggstate, VexecBatch *work,
			   char **groups, Size off, char *plain, const uint64 *take,
			   int nrows, VexecVec **args)
{
	int			capacity = vexec_bits_count(take, nrows);
	int			limit = groups ? capacity : 1;
	unsigned	mask = groups ? pg_nextpower2_32(2 * capacity) - 1 : 0;
	int		   *table = groups ? vexec_batch_alloc0(work, sizeof(int) * (mask + 1)) : NULL;
	AggStatePerGroup *live = vexec_batch_alloc(work, sizeof(*live) * limit);
	int		   *rows = vexec_batch_alloc(work, sizeof(int) * capacity);
	int		   *ids = groups ? vexec_batch_alloc(work, sizeof(int) * capacity) : NULL;
	VexecVectorBatch batch = {0};
	VexecVectorGroups g = {0};
	AggStatePerTrans pt = t->pertrans;
	int			n = 0;
	bool		accepted;
	MemoryContext old;

	Assert(capacity > 0);
	g.states = vexec_batch_alloc(work, sizeof(NullableDatum) * limit);
	VEXEC_FOREACH_ROW(take, nrows, r)
	{
		AggStatePerGroup state = (AggStatePerGroup) (groups ? groups[r] + off : plain);
		unsigned	slot = 0;
		int			id = 0;

		if (pt->transfn.fn_strict)
		{
			if (has_null(args, t->nargs, r))
				continue;
			if (state->noTransValue)
			{
				advance_vector_row(t, aggstate, state, work, args, r);
				continue;
			}
			if (state->transValueIsNull)
				continue;
		}
		if (groups)
		{
			slot = murmurhash32((uint32) ((uintptr_t) state >> 3)) & mask;
			while (table[slot] && live[table[slot] - 1] != state)
				slot = (slot + 1) & mask;
			id = table[slot] ? table[slot] - 1 : g.count;
		}
		if (id == g.count)
		{
			live[id] = state;
			g.states[id].value = state->transValue;
			g.states[id].isnull = state->transValueIsNull;
			g.count++;
			if (groups)
				table[slot] = id + 1;
		}
		if (ids)
			ids[n] = id;
		rows[n++] = r;
	}
	if (!n)
		return;
	batch.function = pt->transfn_oid;
	batch.collation = pt->aggCollation;
	batch.nargs = t->nargs;
	batch.args = vexec_vector_inputs(work, args, t->nargs);
	batch.nrows = nrows;
	vexec_vector_selection(&batch, rows, n);
	g.ids = g.count > 1 ? ids : NULL;
	g.memory = aggstate->curaggcontext->ecxt_per_tuple_memory;
	g.fcinfo = pt->transfn_fcinfo;
	aggstate->curpertrans = pt;
	aggstate->current_set = 0;
	old = MemoryContextSwitchTo(aggstate->tmpcontext->ecxt_per_tuple_memory);
	accepted = t->vector->transition(&batch, &g);
	MemoryContextSwitchTo(old);
	if (accepted)
	{
		for (int i = 0; i < g.count; i++)
			vexec_agg_store(aggstate, pt, live[i], g.states[i].isnull ? (Datum) 0 : g.states[i].value,
							g.states[i].isnull);
		t->batch_calls++;
		t->batch_rows += n;
	}
	else
		for (int i = 0; i < n; i++)
			advance_vector_row(t, aggstate, live[ids ? ids[i] : 0], work, args, rows[i]);
	aggstate->curpertrans = NULL;
}

void
vexec_agg_batch_advance(VexecAggTrans *t, AggState *aggstate, VexecBatch *work,
						char **groups, Size off, char *plain, const uint64 *rows,
						int nrows, VexecVec **args)
{
	int		   *run;
	char	   *current = NULL;
	int			n = 0;

	if (t->vector)
	{
		advance_vector(t, aggstate, work, groups, off, plain, rows, nrows, args);
		return;
	}
	run = vexec_batch_alloc(work, sizeof(int) * nrows);
	VEXEC_FOREACH_ROW(rows, nrows, row)
	{
		char	   *state = groups ? groups[row] + off : plain;

		if (t->pertrans->transfn.fn_strict && has_null(args, t->nargs, row))
			continue;
		if (n && state != current)
		{
			advance_run(t, aggstate, (AggStatePerGroup) current, work, args, run, n);
			n = 0;
		}
		current = state;
		run[n++] = row;
	}
	if (n)
		advance_run(t, aggstate, (AggStatePerGroup) current, work, args, run, n);
}

/* SQL wrappers have ordinary SQL values as states. Compute independent
 * group updates against those values before changing any live group. A
 * failure can then be retried with the original SFUNC in input/transition
 * order, even if two different groups or aggregates would raise. */
typedef struct BatchGroupRow
{
	char	   *group;
	int			row;
} BatchGroupRow;

typedef struct BatchGroupUpdate
{
	struct BatchGroupUpdate *next;
	AggStatePerTrans pt;
	AggStatePerGroup group;
	AggStatePerGroupData result;
} BatchGroupUpdate;

typedef struct SqlBatchPass
{
	VexecBatch *work;
	VexecVec  **columns;
	VexecAggTrans *trans;			/* copies with local instrumentation */
	int			ntrans;
	BatchGroupRow *rows;
	int			nrows;
	Size		off;
	BatchGroupUpdate *updates;
	MemoryContext scratch;
} SqlBatchPass;

static int
compare_group_rows(const void *a, const void *b)
{
	const BatchGroupRow *x = a;
	const BatchGroupRow *y = b;

	if (x->group != y->group)
		return (uintptr_t) x->group < (uintptr_t) y->group ? -1 : 1;
	return pg_cmp_s32(x->row, y->row);
}

static bool
passes_filter(SqlBatchPass *pass, VexecAggTrans *t, int row)
{
	bool		isnull;
	Datum		value;

	if (t->filter < 0)
		return true;
	value = vexec_vec_datum(pass->work, pass->columns[t->filter], row, &isnull);
	return !isnull && DatumGetBool(value);
}


/* Inputs follow their order within the group. Outgoing by-reference values
 * survive both the call's scratch reset and the speculative subtransaction. */
static void
stage_sql_groups(void *arg)
{
	SqlBatchPass *pass = arg;
	int		   *rows = palloc_array(int, pass->nrows);
	int			first = 0;

	while (first < pass->nrows)
	{
		int			end = first + 1;
		char	   *group = pass->rows[first].group;

		while (end < pass->nrows && pass->rows[end].group == group)
			end++;
		for (int i = 0; i < pass->ntrans; i++)
		{
			VexecAggTrans *t = &pass->trans[i];
			AggStatePerTrans pt = t->pertrans;
			FunctionCallInfo fcinfo = t->batchfn;
			VexecVec  **args = pass->columns + t->firstarg;
			AggStatePerGroup live = (AggStatePerGroup) (group + pass->off + t->stateoff);
			AggStatePerGroupData result = *live;
			MemoryContext old;
			BatchGroupUpdate *update;
			int			n = 0;
			int			seed = 0;

			for (int j = first; j < end; j++)
			{
				int			row = pass->rows[j].row;

				if (passes_filter(pass, t, row) &&
					(!pt->transfn.fn_strict || !has_null(args, t->nargs, row)))
					rows[n++] = row;
			}
			if (!n)
				continue;
			if (pt->transfn.fn_strict && live->noTransValue)
			{
				result.transValue = vexec_vec_datum(pass->work, args[0], rows[0], &result.transValueIsNull);
				result.noTransValue = false;
				seed = 1;
			}
			else if ((pt->transfn.fn_strict || fcinfo->flinfo->fn_strict) && live->transValueIsNull)
				continue;

			old = MemoryContextSwitchTo(pass->scratch);
			if (n > seed)
			{
				PgStat_FunctionCallUsage usage;

				batch_arguments(t, pass->work, args, rows + seed, n - seed);
				fcinfo->args[0].value = MakeExpandedObjectReadOnly(result.transValue,
												result.transValueIsNull, pt->transtypeLen);
				fcinfo->args[0].isnull = result.transValueIsNull;
				fcinfo->isnull = false;
				pgstat_init_function_usage(fcinfo, &usage);
				result.transValue = FunctionCallInvoke(fcinfo);
				pgstat_end_function_usage(&usage, true);
				result.transValueIsNull = fcinfo->isnull;
				t->batch_calls++;
				t->batch_rows += n - seed;
			}
			MemoryContextSwitchTo(old);
			update = palloc_object(BatchGroupUpdate);
			update->next = pass->updates;
			pass->updates = update;
			update->group = live;
			update->pt = pt;
			update->result = result;
			update->result.transValue = result.transValueIsNull ? (Datum) 0 :
				datumCopy(result.transValue, pt->transtypeByVal, pt->transtypeLen);
			MemoryContextReset(pass->scratch);
		}
		first = end;
		CHECK_FOR_INTERRUPTS();
	}
}

void
vexec_agg_sql_batches(VexecAggTrans *trans, int ntrans, const bool *batched,
					  AggState *aggstate, VexecBatch *work, char **groups,
					  Size off, char *plain, const uint64 *rows, int nrows,
					  VexecVec **columns)
{
	MemoryContext mem = AllocSetContextCreate(CurrentMemoryContext, "VecAgg batch transitions",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext old = MemoryContextSwitchTo(mem);
	SqlBatchPass pass = {0};

	pass.work = work;
	pass.columns = columns;
	pass.off = off;
	pass.trans = palloc_array(VexecAggTrans, ntrans);
	pass.rows = palloc_array(BatchGroupRow, nrows);
	pass.scratch = AllocSetContextCreate(mem, "VecAgg reducer call", ALLOCSET_SMALL_SIZES);
	for (int i = 0; i < ntrans; i++)
		if (batched[i] && trans[i].batchfn && !trans[i].batchfn->context)
		{
			VexecAggTrans *t = &pass.trans[pass.ntrans++];

			*t = trans[i];
			t->batch_rows = t->batch_calls = 0;
		}
	VEXEC_FOREACH_ROW(rows, nrows, row)
	{
		pass.rows[pass.nrows].group = groups ? groups[row] : plain;
		pass.rows[pass.nrows++].row = row;
	}
	if (groups)
		qsort(pass.rows, pass.nrows, sizeof(BatchGroupRow), compare_group_rows);
	if (vexec_try_batch(stage_sql_groups, &pass))
	{
		for (BatchGroupUpdate *u = pass.updates; u; u = u->next)
		{
			Datum		value = u->result.transValue;

			if (!u->pt->transtypeByVal && value != u->group->transValue)
			{
				value = ExecAggCopyTransValue(aggstate, u->pt, value, u->result.transValueIsNull,
											  u->group->transValue, u->group->transValueIsNull);
				MemoryContextSwitchTo(mem);
			}
			*u->group = u->result;
			u->group->transValue = value;
		}
		for (int i = 0; i < pass.ntrans; i++)
		{
			trans[pass.trans[i].transno].batch_rows += pass.trans[i].batch_rows;
			trans[pass.trans[i].transno].batch_calls += pass.trans[i].batch_calls;
		}
	}
	else
	{
		Datum		values[FUNC_MAX_ARGS];
		bool		nulls[FUNC_MAX_ARGS];

		VEXEC_FOREACH_ROW(rows, nrows, row)
		{
			char	   *g = groups ? groups[row] : plain;

			for (int i = 0; i < pass.ntrans; i++)
			{
				VexecAggTrans *t = &pass.trans[i];

				if (!passes_filter(&pass, t, row))
					continue;
				for (int k = 0; k < t->nargs; k++)
					values[k] = vexec_vec_datum(work, columns[t->firstarg + k], row, &nulls[k]);
				vexec_aggtrans_advance(t, aggstate, g + off + t->stateoff, values, nulls);
			}
		}
	}
	MemoryContextSwitchTo(old);
	MemoryContextDelete(mem);
}
