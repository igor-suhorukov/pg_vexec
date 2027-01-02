/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include "access/transam.h"
#include "catalog/namespace.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "miscadmin.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

#include "batch/export.h"
#include "exec/vector_udf.h"
#include "vexec_object_access.h"
#include "expr/kernel.h"

PG_FUNCTION_INFO_V1(vexec_vector_function);

Datum
vexec_vector_function(PG_FUNCTION_ARGS)
{
	PG_RETURN_POINTER(NULL);	/* no core planner support requests */
}

static void *
companion(Oid fn, char kind, bool table, const char *suffix, bool scalar_expr)
{
	HeapTuple	tuple;
	Form_pg_proc proc;
	Oid			support;
	FmgrInfo	info;
	char	   *library;
	char	   *symbol;

	/* vexec_compile_top initializes the original scalar FuncExpr through
	 * ExecInitExpr/Qual, including ACL and object-access checks, before binding.
	 * Other callback roles retain the conservative fallback unless the
	 * only installed hook is Parquet's relation observer. */
	if (fn < FirstNormalObjectId || (!scalar_expr && vexec_other_access_hook()))
		return NULL;
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(fn));
	if (!HeapTupleIsValid(tuple))
		return NULL;
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	support = proc->prosupport;
	if (!OidIsValid(support) || proc->prolang != ClanguageId ||
		proc->prokind != kind || proc->proretset != table ||
		proc->provolatile == PROVOLATILE_VOLATILE ||
		get_func_namespace(support) != get_namespace_oid("vexec", true) ||
		strcmp(get_func_name(support), "vector_function") != 0 ||
		!vexec_kernel_permitted(fn) || !vexec_kernel_permitted(support) ||
		object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
	{
		ReleaseSysCache(tuple);
		return NULL;
	}
	fmgr_info(support, &info);
	if (info.fn_addr != vexec_vector_function)
	{
		ReleaseSysCache(tuple);
		return NULL;
	}
	library = TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tuple, Anum_pg_proc_probin));
	symbol = TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tuple, Anum_pg_proc_prosrc));
	ReleaseSysCache(tuple);
	return load_external_function(library, psprintf("%s_%s", symbol,
								  suffix), false, NULL);
}

const VexecTableOps *
vexec_table_bind(Oid fn)
{
	const VexecTableOps *(*describe)(void) = (const VexecTableOps *(*)(void)) companion(fn, PROKIND_FUNCTION, true, "vexec_table_v1", false);

	return describe ? describe() : NULL;
}

static const VexecVectorKernels *
bind_columns(Oid fn, bool arrow, const char *suffix, bool scalar_expr)
{
	const VexecVectorOps *(*describe)(void) = (const VexecVectorOps *(*)(void)) companion(fn, PROKIND_FUNCTION, false, suffix, scalar_expr);
	const VexecVectorOps *ops;

	if (!describe)
		return NULL;
	ops = describe();
	if (!ops || ops->size < sizeof(VexecVectorOps) ||
		(ops->version != VEXEC_VECTOR_ABI_V1 && ops->version != VEXEC_VECTOR_ABI_V2) ||
		(((ops->postgres.flags | ops->arrow.flags) & VEXEC_VECTOR_SCALAR_ROW_REPLAY) &&
		 (ops->version != VEXEC_VECTOR_ABI_V2 || strcmp(suffix, "vexec_v1") != 0)))
		return NULL;
	return arrow ? &ops->arrow : &ops->postgres;
}

const VexecVectorKernels *
vexec_vector_bind(Oid fn, bool arrow, bool scalar_expr)
{
	return bind_columns(fn, arrow, "vexec_v1", scalar_expr);
}

const VexecVectorKernels *
vexec_combine_bind(Oid fn, bool arrow)
{
	return bind_columns(fn, arrow, "vexec_combine_v1", false);
}

const VexecVectorKernels *
vexec_deserial_bind(Oid fn, bool arrow)
{
	return bind_columns(fn, arrow, "vexec_deserial_v1", false);
}

const VexecWindowStreamOps *
vexec_window_stream_bind(Oid fn)
{
	const VexecWindowStreamOps *(*describe)(void) = companion(fn, PROKIND_WINDOW, false, "vexec_window_v1", false);
	const VexecWindowStreamOps *ops = describe ? describe() : NULL;

	return ops && ops->state_size && ops->postgres && ops->arrow ? ops : NULL;
}

VexecFinalKernel
vexec_state_output_bind(Oid fn, bool arrow, bool serialize)
{
	const VexecFinalOps *(*describe)(void) = companion(fn, PROKIND_FUNCTION, false,
		serialize ? "vexec_serial_v1" : "vexec_final_v1", false);
	const VexecFinalOps *ops = describe ? describe() : NULL;

	return ops ? (arrow ? ops->arrow : ops->postgres) : NULL;
}

/* Only these small descriptors are copied. The payload and validity buffers
 * stay in the input vectors, including constant and dictionary columns. */
static void
borrow_column(VexecBatch *work, const VexecVec *v, VexecVectorInput *input)
{
	VexecColumn *c = &input->column;

	if (v->encoding == VEXEC_JOIN_INDEXED)
	{
		input->row_index = v->row_index;
		v = v->indexed_base;
	}
	input->borrow_arrow = vexec_borrow_arrow;
	input->private_data = v;
	input->type = v->type->typid;
	input->typmod = v->type->typmod;
	input->collation = v->type->collation;
	input->length = v->nvalues;
	c->layout = v->shape.layout;
	c->encoding = v->encoding;
	c->flags = v->flags;
	c->arrow_values = v->shape.arrow_values;
	c->scale = v->shape.scale;
	c->width = v->shape.width;
	c->stride = v->shape.stride;
	c->validity = v->validity;
	c->values = v->values;
	c->buffers = (const void *const *) v->buffers;
	c->buffer_sizes = v->buffer_sizes;
	c->nbuffers = v->nbuffers;
	c->datums = v->datums;
	if (v->encoding == VEXEC_DICT)
	{
		VexecVectorInput *dict = vexec_batch_alloc0(work, sizeof(*dict));

		borrow_column(work, v->dictionary, dict);
		c->dictionary = &dict->column;
		c->ndictionary = dict->length;
		c->codes = v->codes;
	}
	if (c->layout == VEXEC_STRUCT)
	{
		VexecVectorInput *fields = vexec_batch_alloc0(work, c->width * sizeof(*fields));
		for (int i = 0; i < c->width; i++)
			borrow_column(work, &v->children[0][i], &fields[i]);
		input->children[0] = fields;
	}
	else if (VEXEC_NESTED_LAYOUT(c->layout))
		for (int i = 0; i < (c->layout == VEXEC_MAP ? 2 : 1); i++)
		{
			VexecVectorInput *child = vexec_batch_alloc0(work, sizeof(*child));

			borrow_column(work, v->children[i], child);
			input->children[i] = child;
		}
}

VexecVectorInput *
vexec_vector_inputs(VexecBatch *work, VexecVec **args, int n)
{
	VexecVectorInput *inputs = vexec_batch_alloc0(work, sizeof(*inputs) * Max(n, 1));

	for (int i = 0; i < n; i++)
		borrow_column(work, args[i], &inputs[i]);
	return inputs;
}

void
vexec_vector_selection(VexecVectorBatch *batch, int *rows, int count)
{
	batch->count = count;
	batch->first = count ? rows[0] : 0;
	batch->rows = count && rows[count - 1] - rows[0] + 1 != count ? rows : NULL;
}

/* Even an all-NULL OFFSETS register has an addressable empty data buffer. */
static char empty_bytes;

static char *
reserve_bytes(VexecVectorOutput *out, Size size)
{
	VexecVec   *vec = out->private_data;

	if ((vec->nbuffers && vec->buffers[0] != &empty_bytes) ||
		(out->layout != VEXEC_VIEW && out->layout != VEXEC_OFFSETS) ||
		!AllocSizeIsValid(size))
		elog(ERROR, "invalid vector UDF output buffer reservation");
	if (!vec->nbuffers)
	{
		vec->buffers = MemoryContextAlloc(out->memory, sizeof(char *));
		vec->buffer_sizes = MemoryContextAlloc(out->memory, sizeof(int64));
	}
	vec->buffer_sizes[0] = size;
	vec->buffers[0] = MemoryContextAlloc(out->memory, Max(size, 1));
	vec->nbuffers = 1;
	return vec->buffers[0];
}

void
vexec_vector_output(VexecBatch *work, VexecVec *vec, VexecVectorOutput *out)
{
	out->type = vec->type->typid;
	out->typmod = vec->type->typmod;
	out->layout = vec->shape.layout;
	out->arrow_values = vec->shape.arrow_values;
	out->scale = vec->shape.scale;
	out->width = vec->shape.width;
	out->stride = vec->shape.stride;
	out->values = vec->values;
	vec->validity = vexec_bitmap_alloc(work, vec->nvalues, false);
	out->validity = vec->validity;
	out->memory = work->mcxt;
	out->private_data = vec;
	out->reserve_bytes = reserve_bytes;
	if (out->layout == VEXEC_OFFSETS)
	{
		vec->buffers = vexec_batch_alloc(work, sizeof(char *));
		vec->buffer_sizes = vexec_batch_alloc0(work, sizeof(int64));
		vec->buffers[0] = &empty_bytes;
		vec->nbuffers = 1;
	}
}
