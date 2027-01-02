/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* A fixed-width column and its Arrow-style validity bitmap share a bytea.
 * PL/Python exposes bytea as bytes, which NumPy and Arrow can borrow safely. */
#include "postgres.h"

#include "access/tupmacs.h"
#include "catalog/pg_proc.h"
#include "miscadmin.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

#include "exec/exec.h"
#include "exec/vector_udf.h"
#include "vexec_vector.h"

PG_FUNCTION_INFO_V1(vexec_buffer_function);
PG_FUNCTION_INFO_V1(vexec_buffer_transition);

static int
numeric_width(Oid type)
{
	switch (type)
	{
		case INT2OID:
			return 2;
		case INT4OID:
		case FLOAT4OID:
			return 4;
		case INT8OID:
		case FLOAT8OID:
			return 8;
		default:
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("unsupported buffer UDF type %s", format_type_be(type))));
	}
	pg_unreachable();
}

static bytea *
allocate_column(int n, int width)
{
	Size size = VARHDRSZ + (Size) n * width + (n+7)/8;
	bytea *b = palloc0(size);

	SET_VARSIZE(b, size);
	return b;
}

static void
pack_column(const VexecVectorBatch *batch, int arg, bytea *column, int width)
{
	const VexecVectorInput *input = &batch->args[arg];
	const VexecColumn *src = vexec_vector_values(input);
	char *data = VARDATA(column);
	uint8 *valid = (uint8 *) data + (Size) width * batch->count;

	if (!input->row_index && !batch->rows && input->column.encoding == VEXEC_FLAT &&
		!src->validity && src->stride == width)
	{
		memcpy(data, (char *) src->values + (Size) width * batch->first, (Size) width * batch->count);
		memset(valid, 0xff, batch->count/8);
		if (batch->count%8)
			valid[batch->count/8] = (1U << (batch->count%8))-1;
		return;
	}
	for (int j = 0; j < batch->count; j++)
	{
		int slot = vexec_vector_slot(input, vexec_vector_row(batch, j));

		if (slot < 0 || (src->validity && !(src->validity[slot/64] & (UINT64CONST(1) << (slot%64)))))
			continue;
		memcpy(data + (Size) j*width, (char *) src->values + (Size) slot*src->stride, width);
		valid[j/8] |= 1U << (j%8);
	}
}

/* Bind the overload by namespace, name, exact binary signature and owner.
 * Check permissions under the invoking role on both scalar and batch paths. */
static NullableDatum
call_worker(Oid wrapper, int n, int nargs, bytea **columns, const NullableDatum *state)
{
	Oid signature[FUNC_MAX_ARGS];
	HeapTuple tuple, callback;
	Form_pg_proc proc, worker;
	Oid id;
	FmgrInfo info;
	FunctionCallInfo call;
	NullableDatum result = {0};
	int prefix = state ? 2 : 1;
	Oid expected;

	if (nargs < 1 || nargs + prefix > FUNC_MAX_ARGS)
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("buffer function requires between 1 and %d numeric inputs", FUNC_MAX_ARGS-prefix)));
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(wrapper));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for function %u", wrapper);
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	expected = state ? proc->prorettype : BYTEAOID;
	if (state)
	{
		if (proc->pronargs != nargs+1 || proc->proargtypes.values[0] != expected ||
			get_typtype(expected) == TYPTYPE_PSEUDO)
			ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
							errmsg("buffer transition requires a concrete SQL state and matching return type")));
		signature[0] = expected;
	}
	signature[prefix-1] = INT4OID;
	for (int i = 0; i < nargs; i++)
		signature[i+prefix] = BYTEAOID;
	id = GetSysCacheOid3(PROCNAMEARGSNSP, Anum_pg_proc_oid, CStringGetDatum(NameStr(proc->proname)),
						 PointerGetDatum(buildoidvector(signature, nargs+prefix)), ObjectIdGetDatum(proc->pronamespace));
	callback = SearchSysCache1(PROCOID, ObjectIdGetDatum(id));
	if (!HeapTupleIsValid(callback))
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FUNCTION),
						errmsg("missing buffer overload of %s", NameStr(proc->proname)),
						errhint("The overload takes the transition state (for an aggregate), an integer row count and one bytea per input column.")));
	worker = (Form_pg_proc) GETSTRUCT(callback);
	if (worker->prokind != PROKIND_FUNCTION || worker->proretset || worker->provariadic ||
		worker->proowner != proc->proowner || worker->prorettype != expected ||
		worker->provolatile == PROVOLATILE_VOLATILE ||
		(proc->provolatile == PROVOLATILE_IMMUTABLE && worker->provolatile != PROVOLATILE_IMMUTABLE) ||
		(proc->proparallel != PROPARALLEL_UNSAFE && worker->proparallel != PROPARALLEL_SAFE &&
		 proc->proparallel != worker->proparallel))
		ereport(ERROR, (errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						errmsg("incompatible buffer overload of %s", NameStr(proc->proname))));
	ReleaseSysCache(callback);
	ReleaseSysCache(tuple);
	vexec_check_execute(id, GetUserId());
	fmgr_info(id, &info);
	if (state && state->isnull && info.fn_strict)
	{
		result.isnull = true;
		return result;
	}
	call = palloc0(SizeForFunctionCallInfo(nargs+prefix));
	InitFunctionCallInfoData(*call, &info, nargs+prefix, InvalidOid, NULL, NULL);
	if (state)
		call->args[0] = *state;
	call->args[prefix-1].value = Int32GetDatum(n);
	for (int i = 0; i < nargs; i++)
		call->args[i+prefix].value = PointerGetDatum(columns[i]);
	result.value = FunctionCallInvoke(call);
	result.isnull = call->isnull;
	return result;
}

static bytea *
invoke_worker(Oid wrapper, int n, int nargs, bytea **columns, int width)
{
	NullableDatum result = call_worker(wrapper, n, nargs, columns, NULL);
	bytea *bytes;
	Size length, data_len = (Size) n * width;

	if (result.isnull)
		ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("buffer worker returned a NULL buffer")));
	bytes = DatumGetByteaPP(result.value);
	length = VARSIZE_ANY_EXHDR(bytes);
	if (length != data_len && length != data_len + (n+7)/8)
		ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
						errmsg("buffer worker returned %zu bytes for %d result(s) of width %d", length, n, width)));
	return bytes;
}

static bool
pack_inputs(const VexecVectorBatch *batch, bytea **columns)
{
	for (int i = 0; i < batch->nargs; i++)
	{
		int w = numeric_width(batch->args[i].type);
		const VexecColumn *src = vexec_vector_values(&batch->args[i]);

		if (src->layout != VEXEC_FIXED || src->width != w)
			return false;
		columns[i] = allocate_column(batch->count, w);
		pack_column(batch, i, columns[i], w);
	}
	return true;
}

static bool
buffer_scalar(const VexecVectorBatch *batch, VexecVectorOutput *out)
{
	bytea *columns[FUNC_MAX_ARGS];
	bytea *result;
	const char *data;
	const uint8 *valid = NULL;
	int width = numeric_width(out->type);
	Size length = (Size) width * batch->count;

	if (!batch->count)
		return true;
	if (out->layout != VEXEC_FIXED)
		return false;
	if (!pack_inputs(batch, columns))
		return false;
	result = invoke_worker(batch->function, batch->count, batch->nargs, columns, width);
	data = VARDATA_ANY(result);
	if (VARSIZE_ANY_EXHDR(result) > length)
		valid = (const uint8 *) data + length;
	for (int i = 0; i < batch->count; i++)
	{
		int row = vexec_vector_row(batch, i);

		if (valid && !(valid[i/8] & (1U << (i%8))))
			continue;
		memcpy((char *) out->values + (Size) row*out->stride, data + (Size) i*width, width);
		vexec_vector_valid(out, row);
	}
	return true;
}

static const VexecVectorOps buffer_ops = {
	VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{buffer_scalar, NULL, 0}, {buffer_scalar, NULL, 0}
};
VEXEC_VECTOR_FUNCTION(vexec_buffer_function, buffer_ops)

static void
pack_singleton(FunctionCallInfo fcinfo, int first, int declared, const Oid *argtypes, bytea **columns)
{
	if (declared != PG_NARGS())
		elog(ERROR, "buffer function argument count differs from its declaration");
	for (int i = first; i < declared; i++)
	{
		Oid type = argtypes[i];
		int w = numeric_width(type);
		bytea *col = allocate_column(1, w);

		if (!PG_ARGISNULL(i))
		{
			if (get_typbyval(type))
			{
				Datum buf = 0;
				store_att_byval(&buf, PG_GETARG_DATUM(i), w);
				memcpy(VARDATA(col), &buf, w);
			}
			else
				memcpy(VARDATA(col), PG_GETARG_POINTER(i), w);
			VARDATA(col)[w] = 1;
		}
		columns[i-first] = col;
	}
}

Datum
vexec_buffer_function(PG_FUNCTION_ARGS)
{
	bytea *columns[FUNC_MAX_ARGS];
	Oid oid = fcinfo->flinfo->fn_oid;
	Oid *argtypes;
	int declared;
	Oid result_type = get_func_signature(oid, &argtypes, &declared);
	int width = numeric_width(result_type);
	bytea *result;
	Datum aligned = 0;
	const char *data;

	pack_singleton(fcinfo, 0, declared, argtypes, columns);
	result = invoke_worker(oid, 1, PG_NARGS(), columns, width);
	data = VARDATA_ANY(result);
	if (VARSIZE_ANY_EXHDR(result) > width && !(data[width]&1))
		PG_RETURN_NULL();
	if (!get_typbyval(result_type))
		return datumCopy(PointerGetDatum(data), false, width);
	memcpy(&aligned, data, width);
	return fetch_att(&aligned, true, width);
}

/* Keep per-group input order; gather indices before packing any values.
 * One caller-owned state per group is published after all calls succeed. */
static bool
buffer_transition(const VexecVectorBatch *batch, VexecVectorGroups *groups)
{
	int *offsets = NULL, *rows = NULL;
	NullableDatum *next = palloc_array(NullableDatum, groups->count);

	if (groups->ids)
	{
		int *cursor = palloc_array(int, groups->count);

		offsets = palloc0_array(int, groups->count+1);
		rows = palloc_array(int, batch->count);
		for (int j = 0; j < batch->count; j++)
			offsets[groups->ids[j]+1]++;
		for (int g = 0; g < groups->count; g++)
			offsets[g+1] += offsets[g];
		memcpy(cursor, offsets, sizeof(int) * groups->count);
		for (int j = 0; j < batch->count; j++)
			rows[cursor[groups->ids[j]]++] = vexec_vector_row(batch, j);
	}
	for (int g = 0; g < groups->count; g++)
	{
		VexecVectorBatch selected = *batch;
		bytea *columns[FUNC_MAX_ARGS];

		if (offsets)
			vexec_vector_selection(&selected, rows+offsets[g], offsets[g+1]-offsets[g]);
		if (!pack_inputs(&selected, columns))
			return false;
		next[g] = call_worker(batch->function, selected.count, selected.nargs, columns, &groups->states[g]);
	}
	memcpy(groups->states, next, sizeof(*next) * groups->count);
	return true;
}

static const VexecVectorOps transition_ops = {
	VEXEC_VECTOR_ABI_V1, sizeof(VexecVectorOps),
	{NULL, buffer_transition, 0}, {NULL, buffer_transition, 0}
};
VEXEC_VECTOR_FUNCTION(vexec_buffer_transition, transition_ops)

Datum
vexec_buffer_transition(PG_FUNCTION_ARGS)
{
	bytea *columns[FUNC_MAX_ARGS];
	Oid *argtypes;
	int declared;
	NullableDatum result;

	get_func_signature(fcinfo->flinfo->fn_oid, &argtypes, &declared);
	pack_singleton(fcinfo, 1, declared, argtypes, columns);
	result = call_worker(fcinfo->flinfo->fn_oid, 1, declared-1, columns, &fcinfo->args[0]);
	fcinfo->isnull = result.isnull;
	return result.value;
}
