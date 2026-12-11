/* SPDX-License-Identifier: Apache-2.0 */
/* The SQL overload is called through its normal language handler on both
 * the vector and single-row paths. Only the active invocation owns the view. */
#include "postgres.h"
#include "access/tupmacs.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/proclang.h"
#include "miscadmin.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "bridge.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(batch_view_in);
PG_FUNCTION_INFO_V1(batch_view_out);
PG_FUNCTION_INFO_V1(vexec_python_scalar);
PG_FUNCTION_INFO_V1(vexec_python_transition);

static const BorrowedCall *current_call;
static uint32 generation;

Datum
batch_view_in(PG_FUNCTION_ARGS)
{
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("only a running pg_vexec function can supply a batch_view")));
	PG_RETURN_NULL();
}

Datum
batch_view_out(PG_FUNCTION_ARGS)
{
	PG_RETURN_CSTRING(pstrdup("<vexec.batch_view>"));
}

const BorrowedCall *
vexec_python_current(uint32 token)
{
	if (!current_call || current_call->token != token)
		elog(ERROR, "batch_view is outside its originating call");
	return current_call;
}

int
vexec_python_width(Oid type)
{
	switch (type)
	{
		case INT2OID: return 2;
		case INT4OID:
		case FLOAT4OID: return 4;
		case INT8OID:
		case FLOAT8OID: return 8;
		default:
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("unsupported batch_view type %s", format_type_be(type))));
	}
	pg_unreachable();
}

static void
bind_worker(Oid wrapper, bool aggregate, FmgrInfo *info)
{
	Oid view = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid, CStringGetDatum("batch_view"),
							   ObjectIdGetDatum(get_namespace_oid("vexec", false)));
	Oid lang = get_language_oid("plpython3u", false);
	HeapTuple decl = SearchSysCache1(PROCOID, ObjectIdGetDatum(wrapper));
	HeapTuple tuple;
	Form_pg_proc proc, worker;
	Oid signature[2], id;
	Datum transforms;
	bool isnull;
	AclResult acl;

	if (!HeapTupleIsValid(decl) || !OidIsValid(view))
		elog(ERROR, "missing vexec_python declaration");
	proc = (Form_pg_proc) GETSTRUCT(decl);
	if (aggregate && (proc->pronargs < 2 || proc->proargtypes.values[0] != proc->prorettype ||
					  get_typtype(proc->prorettype) == TYPTYPE_PSEUDO))
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("transition requires a concrete state type matching its result")));
	signature[0] = aggregate ? proc->prorettype : view;
	signature[1] = view;
	id = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid, CStringGetDatum(NameStr(proc->proname)),
						 PointerGetDatum(buildoidvector(signature, aggregate ? 2 : 1)),
						 ObjectIdGetDatum(proc->pronamespace));
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(id));
	if (!HeapTupleIsValid(tuple))
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FUNCTION),
						errmsg("missing batch_view overload of %s", NameStr(proc->proname))));
	worker = (Form_pg_proc) GETSTRUCT(tuple);
	transforms = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_protrftypes, &isnull);
	if (worker->prolang != lang || worker->prokind != PROKIND_FUNCTION || worker->proretset ||
		worker->proowner != proc->proowner || worker->provariadic ||
		worker->prorettype != (aggregate ? proc->prorettype : VOIDOID) ||
		worker->provolatile == PROVOLATILE_VOLATILE ||
		(proc->provolatile == PROVOLATILE_IMMUTABLE && worker->provolatile != PROVOLATILE_IMMUTABLE) ||
		(proc->proparallel != PROPARALLEL_UNSAFE && worker->proparallel != PROPARALLEL_SAFE &&
		 worker->proparallel != proc->proparallel) ||
		isnull || !OidIsValid(get_transform_fromsql(view, lang, oid_array_to_list(transforms))))
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("incompatible batch_view overload of %s", NameStr(proc->proname)),
						errhint("Declare a PL/Python overload with TRANSFORM FOR TYPE vexec.batch_view.")));
	ReleaseSysCache(tuple);
	ReleaseSysCache(decl);
	acl = object_aclcheck(ProcedureRelationId, id, GetUserId(), ACL_EXECUTE);
	if (acl != ACLCHECK_OK)
		aclcheck_error(acl, OBJECT_FUNCTION, get_func_name(id));
	InvokeFunctionExecuteHook(id);
	fmgr_info(id, info);
}

static NullableDatum
invoke(FmgrInfo *worker, const VexecVectorBatch *batch, VexecVectorOutput *out,
	   const NullableDatum *state)
{
	LOCAL_FCINFO(call, 2);
	BorrowedCall active = {++generation, CurrentMemoryContext, batch, out};
	const BorrowedCall *previous = current_call;
	NullableDatum result = {0, true};
	int nargs = state ? 2 : 1;

	if (state && state->isnull && worker->fn_strict)
		return result;
	InitFunctionCallInfoData(*call, worker, nargs, batch->collation, NULL, NULL);
	if (state)
		call->args[0] = *state;
	call->args[nargs - 1] = (NullableDatum) {UInt32GetDatum(active.token), false};
	current_call = &active;
	PG_TRY();
	{
		result.value = FunctionCallInvoke(call);
		result.isnull = call->isnull;
	}
	PG_FINALLY();
	{
		current_call = previous;
	}
	PG_END_TRY();
	return result;
}

static bool
numeric_inputs(const VexecVectorBatch *b)
{
	for (int i = 0; i < b->nargs; i++)
	{
		const VexecColumn *c = vexec_vector_values(&b->args[i]);
		int width = vexec_python_width(b->args[i].type);

		if (c->layout != VEXEC_FIXED || c->width != width ||
			c->stride < width || c->stride % width)
			return false;
	}
	return true;
}

static bool
scalar(const VexecVectorBatch *b, VexecVectorOutput *out)
{
	FmgrInfo info;

	if (out->layout != VEXEC_FIXED || out->width != vexec_python_width(out->type) ||
		out->stride < out->width || out->stride % out->width || !numeric_inputs(b))
		return false;
	bind_worker(b->function, false, &info);
	invoke(&info, b, out, NULL);
	return true;
}

/* A group selection only copies row indices. All groups share the same
 * input column storage, including dictionaries and joined columns. */
static bool
transition(const VexecVectorBatch *batch, VexecVectorGroups *groups)
{
	FmgrInfo info;
	int *offsets = NULL, *rows = NULL;

	if (!numeric_inputs(batch))
		return false;
	bind_worker(batch->function, true, &info);
	if (groups->ids)
	{
		int *cursor = palloc_array(int, groups->count);

		offsets = palloc0_array(int, groups->count + 1);
		rows = palloc_array(int, batch->count);
		for (int i = 0; i < batch->count; i++)
			offsets[groups->ids[i] + 1]++;
		for (int g = 0; g < groups->count; g++)
			offsets[g + 1] += offsets[g];
		memcpy(cursor, offsets, sizeof(int) * groups->count);
		for (int i = 0; i < batch->count; i++)
			rows[cursor[groups->ids[i]]++] = vexec_vector_row(batch, i);
	}
	for (int g = 0; g < groups->count; g++)
	{
		VexecVectorBatch selected = *batch;

		if (offsets)
		{
			selected.count = offsets[g + 1] - offsets[g];
			if (!selected.count)
				continue;
			selected.rows = rows + offsets[g];
			selected.first = selected.rows[0];
			if (selected.rows[selected.count - 1] - selected.first + 1 == selected.count)
				selected.rows = NULL;
		}
		groups->states[g] = invoke(&info, &selected, NULL, &groups->states[g]);
	}
	return true;
}

static const VexecVectorOps scalar_ops = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{scalar, NULL, 0}, {scalar, NULL, 0}};
static const VexecVectorOps transition_ops = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{NULL, transition, 0}, {NULL, transition, 0}};
VEXEC_VECTOR_FUNCTION(vexec_python_scalar, scalar_ops)
VEXEC_VECTOR_FUNCTION(vexec_python_transition, transition_ops)

static Datum
singleton(FunctionCallInfo fcinfo, bool aggregate)
{
	VexecVectorBatch batch = {0};
	VexecVectorOutput out = {0};
	VexecVectorInput *inputs = palloc0_array(VexecVectorInput, PG_NARGS());
	uint64 *values = palloc0_array(uint64, PG_NARGS());
	uint64 bits = 0, missing = 0, valid = 1, answer = 0;
	Oid *types;
	int nargs, first = aggregate ? 1 : 0;
	Oid result = get_func_signature(fcinfo->flinfo->fn_oid, &types, &nargs);
	FmgrInfo info;

	if (nargs != PG_NARGS() || nargs < first)
		elog(ERROR, "invalid batch_view function signature");
	batch.function = fcinfo->flinfo->fn_oid;
	batch.collation = PG_GET_COLLATION();
	batch.nargs = nargs - first;
	batch.nrows = batch.count = 1;
	batch.args = inputs;
	for (int i = first; i < nargs; i++)
	{
		VexecVectorInput *arg = &inputs[i - first];
		int width = vexec_python_width(types[i]);

		arg->type = types[i];
		arg->length = 1;
		arg->column.layout = VEXEC_FIXED;
		arg->column.encoding = VEXEC_FLAT;
		arg->column.stride = arg->column.width = width;
		arg->column.values = &values[i];
		arg->column.validity = PG_ARGISNULL(i) ? &missing : &valid;
		if (!PG_ARGISNULL(i))
		{
			if (get_typbyval(types[i]))
				store_att_byval(&values[i], PG_GETARG_DATUM(i), width);
			else
				memcpy(&values[i], PG_GETARG_POINTER(i), width);
		}
	}
	bind_worker(batch.function, aggregate, &info);
	if (aggregate)
	{
		NullableDatum state = invoke(&info, &batch, NULL, &fcinfo->args[0]);

		fcinfo->isnull = state.isnull;
		return state.value;
	}
	out.type = result;
	out.layout = VEXEC_FIXED;
	out.stride = out.width = vexec_python_width(result);
	out.values = &answer;
	out.validity = &bits;
	invoke(&info, &batch, &out, NULL);
	if (!(bits & 1))
		PG_RETURN_NULL();
	if (!get_typbyval(result))
		return datumCopy(PointerGetDatum(&answer), false, out.width);
	return fetch_att(&answer, true, out.width);
}

Datum
vexec_python_scalar(PG_FUNCTION_ARGS)
{
	return singleton(fcinfo, false);
}

Datum
vexec_python_transition(PG_FUNCTION_ARGS)
{
	return singleton(fcinfo, true);
}
