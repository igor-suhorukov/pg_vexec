/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Execute an ordinary catalog aggregate over ordered batches of a window
 * frame. Resolve and validate the SQL signature before building fmgr calls. */
#include "postgres.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_proc.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "optimizer/optimizer.h"
#include "optimizer/clauses.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "parser/parse_agg.h"
#include "parser/parse_coerce.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "windowapi.h"

#include "exec/vector_udf.h"
#include "exec/aggtrans.h"

#define WINDOW_VALUES 5
#define WINDOW_FILTER 4

typedef struct WindowReducer
{
	AggState *agg;
	VexecAggTrans *trans;
	AggStatePerGroupData group;
	VexecWindowSpec spec;
	WindowAggState *owner;
	VexecAggTrans *inverse;
	VexecBatch *delta;
	int64 head, tail, accepted;
} WindowReducer;

static Datum
option(WindowObject win, WindowFunc *fn, int arg)
{
	Node *expr = list_nth(fn->args, arg);
	bool isnull;
	Datum value;

	if (!(IsA(expr, Const) || (IsA(expr, Param) && ((Param *) expr)->paramkind == PARAM_EXTERN)))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("window aggregate options must be constants or external parameters")));
	value = WinGetFuncArgCurrent(win, arg, &isnull);
	if (isnull)
		ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("NULL window aggregate option")));
	return value;
}

static WindowReducer *
init_reducer(FunctionCallInfo fcinfo)
{
	WindowObject win = PG_WINDOW_OBJECT();
	WindowFunc *fn = (WindowFunc *) fcinfo->flinfo->fn_expr;
	WindowReducer *r = palloc0(sizeof(*r));
	Oid oid = DatumGetObjectId(option(win, fn, 1));
	ArrayType *keys = DatumGetArrayTypeP(option(win, fn, 3));
	int nargs = PG_NARGS() - WINDOW_VALUES;
	Oid actual[FUNC_MAX_ARGS], declared[FUNC_MAX_ARGS];
	HeapTuple proc_tuple, agg_tuple;
	Form_pg_proc proc;
	Form_pg_aggregate form;
	Aggref *ref = makeNode(Aggref);
	Oid result;
	bool incremental, moving;
	VexecWindowOrder *order;
	int key_width;

	r->owner = vexec_window_owner(fcinfo);
	if (!r->owner)
		elog(ERROR, "cannot locate active WindowAgg for window aggregate");
	proc_tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(oid));
	agg_tuple = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(oid));
	if (!HeapTupleIsValid(proc_tuple) || !HeapTupleIsValid(agg_tuple))
		ereport(ERROR, (errcode(ERRCODE_WRONG_OBJECT_TYPE), errmsg("expected an aggregate function")));
	proc = (Form_pg_proc) GETSTRUCT(proc_tuple);
	form = (Form_pg_aggregate) GETSTRUCT(agg_tuple);
	if (form->aggkind != AGGKIND_NORMAL || proc->provariadic || proc->pronargs < 1 ||
		proc->pronargs > nargs || proc->prorettype == INTERNALOID)
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION), errmsg("unsupported window aggregate signature")));
	ref->aggfnoid = oid;
	ref->aggkind = AGGKIND_NORMAL;
	ref->aggsplit = AGGSPLIT_SIMPLE;
	ref->inputcollid = fn->inputcollid;
	ref->aggcollid = fn->wincollid;
	r->spec.nvalues = proc->pronargs;
	for (int i = 0; i < proc->pronargs; i++)
	{
		Expr *arg = list_nth(fn->args, WINDOW_VALUES + i);
		actual[i] = exprType((Node *) arg);
		declared[i] = proc->proargtypes.values[i];
		ref->args = lappend(ref->args, makeTargetEntry(arg, i+1, NULL, false));
		ref->aggargtypes = lappend_oid(ref->aggargtypes, actual[i]);
	}
	result = enforce_generic_type_consistency(actual, declared, proc->pronargs, proc->prorettype, false);
	/* The parser normally inserts common-type casts. Here the arguments
	 * belong to the variadic wrapper, so fmgr may only receive a Datum
	 * already binary-compatible with the resolved aggregate signature. */
	for (int i = 0; i < proc->pronargs; i++)
	{
		if (actual[i] == UNKNOWNOID ||
			(!IsPolymorphicType(declared[i]) && declared[i] != ANYOID &&
			 !IsBinaryCoercible(actual[i], declared[i])))
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("window aggregate argument %d has an incompatible type", i+1),
							errhint("Cast the argument explicitly to the aggregate input type.")));
	}
	if (result != fn->wintype)
		ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH), errmsg("window result type must match the aggregate result type")));
	ref->aggtype = result;
	r->spec.distinct = DatumGetBool(option(win, fn, 2));
	incremental = !r->spec.distinct && ARR_NDIM(keys) == 0 &&
		IsA(linitial(fn->args), Const) &&
		!(r->owner->frameOptions & FRAMEOPTION_EXCLUSION) &&
		!contain_volatile_functions((Node *) fn->args) && !contain_subplans((Node *) fn->args);
	moving = incremental && OidIsValid(form->aggminvtransfn) &&
		form->aggmfinalmodify == AGGMODIFY_READ_ONLY &&
		(!(r->owner->frameOptions & FRAMEOPTION_START_UNBOUNDED_PRECEDING) ||
		 form->aggfinalmodify != AGGMODIFY_READ_ONLY);
	incremental = incremental && (moving || form->aggfinalmodify == AGGMODIFY_READ_ONLY);
	ref->aggtranstype = resolve_aggregate_transtype(oid,
		moving ? form->aggmtranstype : form->aggtranstype, actual, proc->pronargs);
	ReleaseSysCache(proc_tuple);
	ReleaseSysCache(agg_tuple);
	if (ARR_NDIM(keys) > 2 || (ARR_NDIM(keys) == 2 && ARR_DIMS(keys)[1] != 2) ||
		array_contains_nulls(keys))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("expected sort positions or pairs of sort position and NULLS FIRST flag")));
	key_width = ARR_NDIM(keys) == 2 ? 2 : 1;
	r->spec.norder = ARR_NDIM(keys) ? ARR_DIMS(keys)[0] : 0;
	if (r->spec.norder > FUNC_MAX_ARGS)
		elog(ERROR, "too many window sort keys");
	order = palloc0_array(VexecWindowOrder, r->spec.norder);
	for (int i = 0; i < r->spec.norder; i++)
	{
		const int32 *key = (int32 *) ARR_DATA_PTR(keys) + i * key_width;
		int k = key[0];

		if (!k || k < -nargs || k > nargs)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("invalid window sort key %d", k)));
		order[i].argument = abs(k)-1;
		order[i].descending = k < 0;
		if (key_width == 2 && key[1] != 0 && key[1] != 1)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("invalid NULLS FIRST flag")));
		order[i].nulls_first = key_width == 2 ? key[1] == 1 : order[i].descending;
	}
	r->spec.order = order;
	r->agg = vexec_agg_context_create(&r->owner->ss.ps, r->owner->ss.ps.state,
		AGGSPLIT_SIMPLE, 1, 1, CreateExprContext(r->owner->ss.ps.state), CreateExprContext(r->owner->ss.ps.state));
	r->trans = vexec_aggtrans_window(r->agg, ref, moving ? &r->inverse : NULL);
	if (incremental)
	{
		VexecType *types[FUNC_MAX_ARGS];

		for (int i = 0; i < r->spec.nvalues; i++)
		{
			Node *arg = list_nth(fn->args, WINDOW_VALUES + i);
			types[i] = vexec_type_make(exprType(arg), exprTypmod(arg), exprCollation(arg));
		}
		r->delta = vexec_batch_create(CurrentMemoryContext, r->spec.nvalues, types);
	}
	if (moving)
		vexec_agg_batch_bind(ref, AGGSPLIT_SIMPLE, r->inverse, r->agg);
	vexec_agg_batch_bind(ref, AGGSPLIT_SIMPLE, r->trans, r->agg);
	return r;
}

static void
reduce_batch(WindowReducer *r, VexecAggTrans *transition, VexecBatch *b)
{
	if (transition->batchfn)
	{
		VexecVec *cols[FUNC_MAX_ARGS];
		uint64 *take = vexec_bitmap_alloc(b, b->nrows, true);

		for (int c = 0; c < b->ncols; c++)
			cols[c] = &b->cols[c];
		vexec_agg_batch_advance(transition, r->agg, b, NULL, 0, (char *) &r->group,
								take, b->nrows, cols);
	}
	else
	{
		for (int row = 0; row < b->nrows; row++)
		{
			Datum values[FUNC_MAX_ARGS];
			bool nulls[FUNC_MAX_ARGS];
			for (int c = 0; c < b->ncols; c++)
				values[c] = vexec_vec_datum(b, &b->cols[c], row, &nulls[c]);
			vexec_aggtrans_advance(transition, r->agg, &r->group, values, nulls);
			if (r->inverse && r->group.transValueIsNull)
				break;
		}
	}
	ResetExprContext(r->agg->tmpcontext);
}

static void
reduce_values(const VexecWindowBatch *frame, void *opaque)
{
	WindowReducer *r = opaque;
	reduce_batch(r, r->trans, frame->private_data);
}

static void
restart(WindowReducer *r)
{
	ReScanExprContext(r->agg->curaggcontext);
	vexec_aggtrans_init(r->trans, r->agg, &r->group);
	r->accepted = 0;
}

/* Fetch just the rows crossing a frame boundary. Strict inputs and FILTER
 * do not contribute to PostgreSQL's count of invertible transitions. */
static bool
advance_interval(WindowObject win, WindowReducer *r, VexecAggTrans *t, int64 lo, int64 hi)
{
	int64 current = WinGetCurrentPosition(win);
	VexecBatch *b = r->delta;
	VexecLayoutConfig cfg = vexec_layout_config();
	MemoryContext row = r->agg->tmpcontext->ecxt_per_tuple_memory;

	while (lo < hi)
	{
		vexec_batch_reset(b);
		vexec_batch_begin_rows_limit(b, (int) Min((int64) vexec_batch_rows, hi-lo));
		while (b->nrows < b->room && lo < hi)
		{
			int64 rel = lo++ - current;
			Datum vals[FUNC_MAX_ARGS];
			bool nulls[FUNC_MAX_ARGS], isout, null, valid = true;
			Datum pass;
			MemoryContext old;

			CHECK_FOR_INTERRUPTS();
			if (rel < PG_INT32_MIN || rel > PG_INT32_MAX)
				ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
								errmsg("window row exceeds the PostgreSQL API offset range")));
			old = MemoryContextSwitchTo(row);
			pass = WinGetFuncArgInPartition(win, WINDOW_FILTER, (int) rel, WINDOW_SEEK_CURRENT,
										   false, &null, &isout);
			if (!isout && !null && DatumGetBool(pass))
			{
				for (int c = 0; c < b->ncols; c++)
				{
					const VexecType *type = b->cols[c].type;
					Datum d = WinGetFuncArgInPartition(win, WINDOW_VALUES+c, (int) rel,
													   WINDOW_SEEK_CURRENT, false, &nulls[c], &isout);
					if (isout)
						elog(ERROR, "window frame extends past partition");
					vals[c] = nulls[c] ? (Datum) 0 : datumCopy(d, type->typbyval, type->typlen);
					valid &= !nulls[c];
				}
				if (valid || !t->pertrans->transfn.fn_strict)
					vexec_batch_add_values(b, vals, nulls);
			}
			MemoryContextSwitchTo(old);
			ResetExprContext(r->agg->tmpcontext);
		}
		if (!b->nrows)
			continue;
		if (t == r->inverse && r->accepted == b->nrows)
		{
			restart(r);
			continue;
		}
		vexec_batch_apply_config(b, &cfg);
		reduce_batch(r, t, b);
		if (t == r->inverse && r->group.transValueIsNull)
			return false;
		if (r->inverse && r->group.transValueIsNull)
			ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
							errmsg("moving-aggregate transition function returned null")));
		r->accepted += t == r->inverse ? -b->nrows : b->nrows;
	}
	return true;
}

static void
reduce_incrementally(WindowObject win, WindowReducer *r)
{
	bool *started = WinGetPartitionLocalMemory(win, sizeof(bool));
	bool isnull, empty;
	int64 head, tail, from;

	/* Evaluating the constant anchor asks core to update the exact bounds,
	 * including offset RANGE, GROUPS, NULL peers and direction. */
	WinGetFuncArgInFrame(win, 0, 0, WINDOW_SEEK_HEAD, false, &isnull, &empty);
	head = r->owner->frameheadpos;
	if (!empty)
		WinGetFuncArgInFrame(win, 0, 0, WINDOW_SEEK_TAIL, false, &isnull, NULL);
	tail = empty ? head : r->owner->frametailpos;
	from = r->tail;
	if (!*started || head >= r->tail || head < r->head || tail < r->tail ||
		(head > r->head && (!r->inverse || !advance_interval(win, r, r->inverse, r->head, head))))
	{
		restart(r);
		from = head;
	}
	advance_interval(win, r, r->trans, from, tail);
	*started = true;
	r->head = head;
	r->tail = tail;
	WinSetMarkPosition(win, Min(head, WinGetCurrentPosition(win)));
}

PG_FUNCTION_INFO_V1(vexec_window_aggregate);

Datum
vexec_window_aggregate(PG_FUNCTION_ARGS)
{
	WindowReducer *r = fcinfo->flinfo->fn_extra;
	Datum result;
	if (!WindowObjectIsValid(PG_WINDOW_OBJECT()))
		elog(ERROR, "expected window function context");
	WinCheckAndInitializeNullTreatment(PG_WINDOW_OBJECT(), false, fcinfo);
	if (!r)
	{
		MemoryContext old = MemoryContextSwitchTo(fcinfo->flinfo->fn_mcxt);
		r = init_reducer(fcinfo);
		fcinfo->flinfo->fn_extra = r;
		MemoryContextSwitchTo(old);
	}
	if (r->delta)
		reduce_incrementally(PG_WINDOW_OBJECT(), r);
	else
	{
		restart(r);
		vexec_visit_window_args(fcinfo, WINDOW_VALUES, WINDOW_FILTER, &r->spec, reduce_values, r);
	}
	vexec_aggtrans_result(r->trans, r->agg, 0, &r->group, &result, &fcinfo->isnull);
	return fcinfo->isnull ? (Datum) 0 : datumCopy(result, r->agg->peragg[0].resulttypeByVal,
												  r->agg->peragg[0].resulttypeLen);
}
