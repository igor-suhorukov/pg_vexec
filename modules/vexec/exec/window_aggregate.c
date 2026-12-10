/* SPDX-License-Identifier: Apache-2.0 */
/* Execute an ordinary catalog aggregate over ordered batches of a window
 * frame. Resolve and validate the SQL signature before building fmgr calls. */
#include "postgres.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_proc.h"
#include "executor/executor.h"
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
	int ntrans;
	VexecWindowOrder *order;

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
		if (!IsPolymorphicType(declared[i]) && declared[i] != ANYOID && !IsBinaryCoercible(actual[i], declared[i]))
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH), errmsg("window aggregate argument %d has an incompatible type", i+1)));
		ref->args = lappend(ref->args, makeTargetEntry(arg, i+1, NULL, false));
		ref->aggargtypes = lappend_oid(ref->aggargtypes, actual[i]);
	}
	result = enforce_generic_type_consistency(actual, declared, proc->pronargs, proc->prorettype, false);
	if (result != fn->wintype)
		ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH), errmsg("window result type must match the aggregate result type")));
	ref->aggtype = result;
	ref->aggtranstype = resolve_aggregate_transtype(oid, form->aggtranstype, actual, proc->pronargs);
	ReleaseSysCache(proc_tuple);
	ReleaseSysCache(agg_tuple);
	r->spec.distinct = DatumGetBool(option(win, fn, 2));
	if (ARR_NDIM(keys) > 1 || ARR_HASNULL(keys))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("expected one-dimensional non-NULL sort keys")));
	r->spec.norder = ArrayGetNItems(ARR_NDIM(keys), ARR_DIMS(keys));
	if (r->spec.norder > FUNC_MAX_ARGS)
		elog(ERROR, "too many window sort keys");
	order = palloc0_array(VexecWindowOrder, r->spec.norder);
	for (int i = 0; i < r->spec.norder; i++)
	{
		int k = ((int32 *) ARR_DATA_PTR(keys))[i];

		if (!k || k < -nargs || k > nargs)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("invalid window sort key %d", k)));
		order[i].argument = abs(k)-1;
		order[i].descending = order[i].nulls_first = k < 0;
	}
	r->spec.order = order;
	r->agg = vexec_agg_context_create(&r->owner->ss.ps, r->owner->ss.ps.state,
		AGGSPLIT_SIMPLE, 1, 1, CreateExprContext(r->owner->ss.ps.state), CreateExprContext(r->owner->ss.ps.state));
	r->trans = vexec_aggtrans_setup(r->agg, list_make1(ref), NIL, r->owner->ss.ps.state, &ntrans);
	vexec_agg_batch_bind(ref, AGGSPLIT_SIMPLE, r->trans, r->agg);
	return r;
}

static void
reduce_values(const VexecWindowBatch *frame, void *opaque)
{
	WindowReducer *r = opaque;
	VexecBatch *b = frame->private_data;
	VexecVec *cols[FUNC_MAX_ARGS];

	if (r->trans->batchfn)
	{
		for (int c = 0; c < b->ncols; c++)
			cols[c] = &b->cols[c];
		vexec_agg_batch_advance(r->trans, r->agg, b, NULL, 0, (char *) &r->group,
								NULL, b->nrows, cols);
	}
	else
	{
		for (int row = 0; row < b->nrows; row++)
		{
			Datum values[FUNC_MAX_ARGS];
			bool nulls[FUNC_MAX_ARGS];
			for (int c = 0; c < b->ncols; c++)
				values[c] = frame->datum(frame, c, row, &nulls[c]);
			vexec_aggtrans_advance(r->trans, r->agg, &r->group, values, nulls);
		}
	}
	ResetExprContext(r->agg->tmpcontext);
}

PG_FUNCTION_INFO_V1(vexec_window_aggregate);

Datum
vexec_window_aggregate(PG_FUNCTION_ARGS)
{
	WindowReducer *r = fcinfo->flinfo->fn_extra;
	Datum result;
	if (!WindowObjectIsValid(PG_WINDOW_OBJECT()))
		elog(ERROR, "expected window function context");
	if (!r)
	{
		MemoryContext old = MemoryContextSwitchTo(fcinfo->flinfo->fn_mcxt);
		r = init_reducer(fcinfo);
		fcinfo->flinfo->fn_extra = r;
		MemoryContextSwitchTo(old);
	}
	ReScanExprContext(r->agg->curaggcontext);
	vexec_aggtrans_init(r->trans, r->agg, &r->group);
	vexec_visit_window_args(fcinfo, WINDOW_VALUES, WINDOW_FILTER, &r->spec, reduce_values, r);
	vexec_aggtrans_result(r->trans, r->agg, 0, &r->group, &result, &fcinfo->isnull);
	return fcinfo->isnull ? (Datum) 0 : datumCopy(result, r->agg->peragg[0].resulttypeByVal,
												  r->agg->peragg[0].resulttypeLen);
}
