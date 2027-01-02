/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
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
#include "varatt.h"
#include "bridge.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(batch_view_in);
PG_FUNCTION_INFO_V1(batch_view_out);
PG_FUNCTION_INFO_V1(vexec_python_scalar);
PG_FUNCTION_INFO_V1(vexec_python_transition);
PG_FUNCTION_INFO_V1(vexec_python_grouped_transition);

static const BorrowedCall *current_call;
static uint64 generation;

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
	if (!current_call || (uint32) current_call->token != token)
		elog(ERROR, "batch_view is outside its originating call");
	return current_call;
}

const BorrowedCall *
vexec_python_active(uint64 token)
{
	return current_call && current_call->token == token ? current_call : NULL;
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

void
vexec_python_bind(Oid wrapper, PythonRole role, FmgrInfo *info)
{
	Oid ns = get_namespace_oid("vexec", false);
	Oid view = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid, CStringGetDatum("batch_view"),
							   ObjectIdGetDatum(ns));
	Oid lang = get_language_oid("plpython3u", false);
	HeapTuple decl = SearchSysCache1(PROCOID, ObjectIdGetDatum(wrapper));
	HeapTuple tuple;
	Form_pg_proc proc, worker;
	Oid signature[FUNC_MAX_ARGS], id, result;
	int n = 0;
	Datum transforms;
	bool isnull;
	AclResult acl;

	if (!HeapTupleIsValid(decl) || !OidIsValid(view))
		elog(ERROR, "missing vexec_python declaration");
	proc = (Form_pg_proc) GETSTRUCT(decl);
	if ((role == PY_TRANSITION || role == PY_GROUPED) && (proc->pronargs < 2 || proc->proargtypes.values[0] != proc->prorettype ||
					  get_typtype(proc->prorettype) == TYPTYPE_PSEUDO))
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("transition requires a concrete state type matching its result")));
	if (role == PY_FINAL && proc->pronargs != 1)
		elog(ERROR, "Python finalizer requires exactly one state argument");
	if (role == PY_WINDOW && (proc->prokind != PROKIND_WINDOW || proc->pronargs == 0))
		elog(ERROR, "Python window function requires WINDOW and at least one argument");
	if (role == PY_TRANSITION)
		signature[n++] = proc->prorettype;
	if (role == PY_TABLE)
	{
		if (!proc->proretset || proc->pronargs >= FUNC_MAX_ARGS)
			elog(ERROR, "Python table function requires a set result and room for a batch_view argument");
		n = proc->pronargs;
		memcpy(signature, proc->proargtypes.values, n * sizeof(Oid));
	}
	signature[n++] = view;
	result = role == PY_TRANSITION ? proc->prorettype : role == PY_TABLE ? INT4OID : VOIDOID;
	id = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid, CStringGetDatum(NameStr(proc->proname)),
						 PointerGetDatum(buildoidvector(signature, n)),
						 ObjectIdGetDatum(proc->pronamespace));
	/* Existing declarations retain precedence during a rolling upgrade. */
	if (!OidIsValid(id))
	{
		view = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid, CStringGetDatum("raw_batch_view"),
							   ObjectIdGetDatum(ns));
		if (OidIsValid(view))
		{
			signature[n - 1] = view;
			id = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid, CStringGetDatum(NameStr(proc->proname)),
								 PointerGetDatum(buildoidvector(signature, n)), ObjectIdGetDatum(proc->pronamespace));
		}
	}
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(id));
	if (!HeapTupleIsValid(tuple))
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FUNCTION),
						errmsg("missing batch_view overload of %s", NameStr(proc->proname))));
	worker = (Form_pg_proc) GETSTRUCT(tuple);
	transforms = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_protrftypes, &isnull);
	if (worker->prolang != lang || worker->prokind != PROKIND_FUNCTION || worker->proretset ||
		worker->proowner != proc->proowner || worker->provariadic ||
		worker->prorettype != result ||
		(role == PY_TABLE && worker->proisstrict && !proc->proisstrict) ||
		worker->provolatile == PROVOLATILE_VOLATILE ||
		(proc->provolatile == PROVOLATILE_IMMUTABLE && worker->provolatile != PROVOLATILE_IMMUTABLE) ||
		(proc->proparallel != PROPARALLEL_UNSAFE && worker->proparallel != PROPARALLEL_SAFE &&
		 worker->proparallel != proc->proparallel) ||
		isnull || !OidIsValid(get_transform_fromsql(view, lang, oid_array_to_list(transforms))))
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("incompatible batch_view overload of %s", NameStr(proc->proname)),
						errhint("Declare a PL/Python overload with a transform for its batch view type.")));
	ReleaseSysCache(tuple);
	ReleaseSysCache(decl);
	acl = object_aclcheck(ProcedureRelationId, id, GetUserId(), ACL_EXECUTE);
	if (acl != ACLCHECK_OK)
		aclcheck_error(acl, OBJECT_FUNCTION, get_func_name(id));
	InvokeFunctionExecuteHook(id);
	fmgr_info(id, info);
}

NullableDatum
vexec_python_invoke(FmgrInfo *worker, BorrowedCall *active, const NullableDatum *prefix, int nargs)
{
	LOCAL_FCINFO(local, 2);
	FunctionCallInfo call;
	const BorrowedCall *previous = current_call;
	NullableDatum result = {0, true};

	if (worker->fn_strict)
		for (int i = 0; i < nargs; i++)
			if (prefix[i].isnull)
				return result;
	call = nargs <= 1 ? local : palloc(SizeForFunctionCallInfo(nargs + 1));
	active->token = ++generation;
	InitFunctionCallInfoData(*call, worker, nargs + 1, active->batch->collation, NULL, NULL);
	if (nargs)
		memcpy(call->args, prefix, nargs * sizeof(NullableDatum));
	call->args[nargs] = (NullableDatum) {UInt32GetDatum(active->token), false};
	current_call = active;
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
	if (call != local)
		pfree(call);
	return result;
}

static NullableDatum
invoke(FmgrInfo *worker, const VexecVectorBatch *batch, VexecVectorOutput *out,
	   const NullableDatum *state)
{
	BorrowedCall call = {.batch = batch, .output = out, .capacity = batch->nrows};

	return vexec_python_invoke(worker, &call, state, state ? 1 : 0);
}

static bool
numeric_input(const VexecVectorInput *arg)
{
	const VexecColumn *c = vexec_vector_values(arg);
	int width = vexec_python_width(arg->type);

	return c->layout == VEXEC_FIXED && c->width == width &&
		c->stride >= width && c->stride % width == 0;
}

bool
vexec_python_inputs(const VexecVectorBatch *b)
{
	for (int i = 0; i < b->nargs; i++)
		if (!numeric_input(&b->args[i]))
			return false;
	return true;
}

/* Detoast before entering the interpreter. Inline Datums keep their original
 * storage. Copy the pointer column only on the first required detoast, and
 * fetch a dictionary value at most once across all groups of this batch. */
static Datum *
detoast_selected(const VexecVectorBatch *batch, const VexecVectorInput *arg)
{
	const VexecColumn *c = vexec_vector_values(arg);
	const Datum *values = c->values;
	Datum *flat = NULL;

	for (int i = 0; i < batch->count; i++)
	{
		int slot = vexec_vector_slot(arg, vexec_vector_row(batch, i));
		struct varlena *v;

		if (slot < 0)
			continue;
		v = (struct varlena *) DatumGetPointer(values[slot]);
		if (VARATT_IS_EXTERNAL(v) || VARATT_IS_COMPRESSED(v))
		{
			if (!flat)
			{
				int n = vexec_python_value_count(arg);

				flat = palloc_array(Datum, n);
				memcpy(flat, values, sizeof(Datum) * n);
				values = flat;
			}
			flat[slot] = PointerGetDatum(PG_DETOAST_DATUM_PACKED(values[slot]));
		}
	}
	return flat;
}

static bool
transition_inputs(const VexecVectorBatch *batch, VexecVectorBatch *prepared)
{
	VexecVectorInput *args = NULL;

	*prepared = *batch;
	for (int i = 0; i < batch->nargs; i++)
	{
		const VexecVectorInput *arg = &batch->args[i];
		const VexecColumn *c = vexec_vector_values(arg);
		Datum *flat;

		if (arg->type != TEXTOID)
		{
			if (!numeric_input(arg))
				return false;
			continue;
		}
		if (c->layout == VEXEC_VIEW || (c->layout == VEXEC_OFFSETS && !(c->flags & VEXEC_COL_LENGTHS)))
			continue;
		if (c->layout != VEXEC_DATUM)
			return false;
		flat = detoast_selected(batch, arg);
		if (!flat)
			continue;
		if (!args)
		{
			args = palloc_array(VexecVectorInput, batch->nargs);
			memcpy(args, batch->args, batch->nargs * sizeof(*args));
			prepared->args = args;
		}
		if (arg->column.encoding == VEXEC_DICT)
		{
			VexecColumn *dict = palloc(sizeof(*dict));

			*dict = *c;
			dict->values = flat;
			args[i].column.dictionary = dict;
		}
		else
			args[i].column.values = flat;
	}
	return true;
}

static bool
scalar(const VexecVectorBatch *b, VexecVectorOutput *out)
{
	FmgrInfo info;

	if (out->layout != VEXEC_FIXED || out->width != vexec_python_width(out->type) ||
		out->stride < out->width || out->stride % out->width || !vexec_python_inputs(b))
		return false;
	vexec_python_bind(b->function, PY_SCALAR, &info);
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
	VexecVectorBatch prepared;

	if (!transition_inputs(batch, &prepared))
		return false;
	batch = &prepared;
	vexec_python_bind(batch->function, PY_TRANSITION, &info);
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

/* Python borrows one group index per selected row and the live group-state
 * handles. Numeric Datums are written through their typed, strided fields. */
static bool
grouped_transition(const VexecVectorBatch *batch, VexecVectorGroups *groups)
{
	Oid type = get_func_rettype(batch->function);
	int width = vexec_python_width(type);
	FmgrInfo worker;
	VexecFinalBatch states = {.state_type = type, .states = groups->states, .nrows = groups->count};
	VexecVectorBatch prepared;
	BorrowedCall call = {.batch = &prepared, .final = &states, .groups = groups};

	if (!get_typbyval(type))
		elog(ERROR, "grouped Python transition requires a by-value numeric state");
	if (!transition_inputs(batch, &prepared))
		return false;
	vexec_python_bind(batch->function, PY_GROUPED, &worker);
	vexec_python_invoke(&worker, &call, NULL, 0);
	for (int g = 0; g < groups->count; g++)
	{
		NullableDatum *s = &groups->states[g];
		char *value = (char *) &s->value;

#ifdef WORDS_BIGENDIAN
		value += sizeof(Datum) - width;
#endif
		s->value = s->isnull ? (Datum) 0 : fetch_att(value, true, width);
	}
	return true;
}

static const VexecVectorOps grouped_ops = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{NULL, grouped_transition, 0}, {NULL, grouped_transition, 0}};
VEXEC_VECTOR_FUNCTION(vexec_python_grouped_transition, grouped_ops)

static const VexecVectorOps scalar_ops = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{scalar, NULL, 0}, {scalar, NULL, 0}};
static const VexecVectorOps transition_ops = {VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{NULL, transition, 0}, {NULL, transition, 0}};
VEXEC_VECTOR_FUNCTION(vexec_python_scalar, scalar_ops)
VEXEC_VECTOR_FUNCTION(vexec_python_transition, transition_ops)

static Datum
singleton(FunctionCallInfo fcinfo, PythonRole role)
{
	VexecVectorBatch batch = {0};
	VexecVectorOutput out = {0};
	VexecVectorInput *inputs = palloc0_array(VexecVectorInput, PG_NARGS());
	uint64 *values = palloc0_array(uint64, PG_NARGS());
	uint64 bits = 0, missing = 0, valid = 1, answer = 0;
	Oid *types;
	int nargs, first = role == PY_SCALAR ? 0 : 1;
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
		int width;

		arg->type = types[i];
		arg->length = 1;
		arg->column.encoding = VEXEC_FLAT;
		arg->column.validity = PG_ARGISNULL(i) ? &missing : &valid;
		if (role != PY_SCALAR && types[i] == TEXTOID)
		{
			arg->column.layout = VEXEC_DATUM;
			arg->column.values = &fcinfo->args[i].value;
			continue;
		}
		width = vexec_python_width(types[i]);
		arg->column.layout = VEXEC_FIXED;
		arg->column.stride = arg->column.width = width;
		arg->column.values = &values[i];
		if (!PG_ARGISNULL(i))
		{
			if (get_typbyval(types[i]))
				store_att_byval(&values[i], PG_GETARG_DATUM(i), width);
			else
				memcpy(&values[i], PG_GETARG_POINTER(i), width);
		}
	}
	if (role != PY_SCALAR)
	{
		NullableDatum state;
		VexecVectorGroups groups = {.count = 1, .states = &state};

		if (nargs < 2)
			elog(ERROR, "transition requires state and input");
		state = fcinfo->args[0];
		if (!(role == PY_GROUPED ? grouped_transition(&batch, &groups) : transition(&batch, &groups)))
			elog(ERROR, "unsupported Python transition inputs");
		fcinfo->isnull = state.isnull;
		return state.value;
	}
	vexec_python_bind(batch.function, role, &info);
	vexec_python_one_output(result, &out, &answer, &bits);
	invoke(&info, &batch, &out, NULL);
	return vexec_python_result(fcinfo, &out);
}

Datum
vexec_python_scalar(PG_FUNCTION_ARGS)
{
	return singleton(fcinfo, PY_SCALAR);
}

Datum
vexec_python_transition(PG_FUNCTION_ARGS)
{
	return singleton(fcinfo, PY_TRANSITION);
}

void
vexec_python_check_output(const VexecVectorOutput *out)
{
	int width = vexec_python_width(out->type);

	if (out->layout != VEXEC_FIXED || out->width != width ||
		out->stride < width || out->stride % width)
		elog(ERROR, "Python worker requires a fixed-width numeric output");
}

void
vexec_python_one_output(Oid type, VexecVectorOutput *out, uint64 *value, uint64 *valid)
{
	out->type = type;
	out->layout = VEXEC_FIXED;
	out->stride = out->width = vexec_python_width(type);
	out->values = value;
	out->validity = valid;
}

Datum
vexec_python_result(FunctionCallInfo fcinfo, const VexecVectorOutput *out)
{
	if (!(*out->validity & 1))
		PG_RETURN_NULL();
	if (!get_typbyval(out->type))
		return datumCopy(PointerGetDatum(out->values), false, out->width);
	return fetch_att(out->values, true, out->width);
}

Datum
vexec_python_grouped_transition(PG_FUNCTION_ARGS)
{
	return singleton(fcinfo, PY_GROUPED);
}
