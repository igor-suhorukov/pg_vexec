/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include <math.h>

#include "access/htup_details.h"
#include "utils/builtins.h"
#include "catalog/pg_type_d.h"
#include "commands/extension.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "parser/parse_coerce.h"
#include "utils/array.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "utils/typcache.h"

#include "cluster.h"

typedef struct VxcGroup
{
	Dataset		data;
	Datum		config;
} VxcGroup;

/* Compile the same casts as the source-table API once per aggregate expression.
 * Only types validated by embedding_cast() can get here, including pgvector
 * extensions in a non-default schema. */
static Node *
cast_to(Node *expr, Oid from, Oid to)
{
	Node	   *cast = coerce_to_target_type(NULL, expr, from, to, -1,
											 COERCION_EXPLICIT, COERCE_EXPLICIT_CAST, -1);

	if (!cast)
		ereport(ERROR, (errmsg("cannot convert %s to %s", format_type_be(from), format_type_be(to))));
	return cast;
}

static ExprState *
embedding_expression(FunctionCallInfo fcinfo)
{
	Oid			type = get_fn_expr_argtype(fcinfo->flinfo, 2);
	MemoryContext old = MemoryContextSwitchTo(fcinfo->flinfo->fn_mcxt);
	CaseTestExpr *input = makeNode(CaseTestExpr);
	Node	   *expr = (Node *) input;
	ExprState  *state;

	(void) embedding_cast(type);
	input->typeId = type;
	input->typeMod = -1;
	if (!OidIsValid(get_element_type(type)))
	{
		Oid			schema = get_extension_schema(get_extension_oid("vector", false));
		Oid			sparse = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
										CStringGetDatum("sparsevec"), ObjectIdGetDatum(schema));

		if (type == sparse)
		{
			Oid			dense = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
										   CStringGetDatum("vector"), ObjectIdGetDatum(schema));

			expr = cast_to(expr, type, dense);
			type = dense;
		}
		expr = cast_to(expr, type, FLOAT4ARRAYOID);
		type = FLOAT4ARRAYOID;
	}
	state = ExecInitExpr((Expr *) cast_to(expr, type, FLOAT8ARRAYOID), NULL);
	MemoryContextSwitchTo(old);
	fcinfo->flinfo->fn_extra = state;
	return state;
}

static Datum
add_vector(FunctionCallInfo fcinfo, bool score)
{
	MemoryContext aggctx;
	MemoryContext old;
	VxcGroup	   *group = PG_ARGISNULL(0) ? NULL : (VxcGroup *) PG_GETARG_POINTER(0);
	ExprState  *expr = fcinfo->flinfo->fn_extra;
	ExprContext econtext = {0};
	Datum		value;
	Datum		config = 0;
	ArrayType  *array;
	double	   *point;
	int			dim;
	bool		isnull;

	if (!AggCheckCallContext(fcinfo, &aggctx))
		elog(ERROR, "aggregate context required");
	if (PG_ARGISNULL(2))
	{
		if (!group)
			PG_RETURN_NULL();
		PG_RETURN_POINTER(group);
	}
	if (!score && PG_ARGISNULL(1))
		ereport(ERROR, (errmsg("NULL id for a non-NULL embedding")));
	if (PG_NARGS() == 4)
	{
		if (PG_ARGISNULL(3))
			ereport(ERROR, (errmsg("HDBSCAN options cannot be NULL")));
		config = PointerGetDatum(PG_GETARG_HEAPTUPLEHEADER(3));
		if (group && !datumIsEqual(config, group->config, false, -1))
			ereport(ERROR, (errmsg("HDBSCAN options must be constant within each group")));
	}
	if (!expr)
		expr = embedding_expression(fcinfo);
	econtext.type = T_ExprContext;
	econtext.ecxt_per_query_memory = fcinfo->flinfo->fn_mcxt;
	econtext.ecxt_per_tuple_memory = CurrentMemoryContext;
	econtext.caseValue_datum = PG_GETARG_DATUM(2);
	value = ExecEvalExpr(expr, &econtext, &isnull);
	if (isnull)
		ereport(ERROR, (errmsg("unexpected NULL vector conversion")));
	array = DatumGetArrayTypeP(value);
	if (ARR_NDIM(array) != 1 || ARR_ELEMTYPE(array) != FLOAT8OID || array_contains_nulls(array))
		ereport(ERROR, (errmsg("expected a nonempty one-dimensional vector without NULL elements")));
	dim = ARR_DIMS(array)[0];
	if (group && dim != group->data.dim)
		ereport(ERROR, (errmsg("inconsistent vector dimensions")));
	point = (double *) ARR_DATA_PTR(array);
	for (int i = 0; i < dim; ++i)
		if (!isfinite(point[i]))
			ereport(ERROR, (errmsg("vector coordinates must be finite")));
	old = MemoryContextSwitchTo(aggctx);
	if (!group)
	{
		group = palloc0_object(VxcGroup);
		/* Hash aggregation can keep many small, wide groups at once. */
		group->data.capacity = 1;
		group->data.dim = dim;
		group->data.ids = palloc_object(int64);
		group->data.points32 = palloc_array(float, dim);
		if (config)
			group->config = datumCopy(config, false, -1);
	}
	append_point(&group->data, 0, PG_ARGISNULL(1) ? -1 : PG_GETARG_INT64(1), dim, point);
	MemoryContextSwitchTo(old);
	PG_RETURN_POINTER(group);
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_add);
Datum
vxc_hdbscan_add(PG_FUNCTION_ARGS)
{
	return add_vector(fcinfo, false);
}

PG_FUNCTION_INFO_V1(vxc_validity_add);
Datum
vxc_validity_add(PG_FUNCTION_ARGS)
{
	return add_vector(fcinfo, true);
}

/* Final functions must leave the transition state intact for repeated
 * evaluation, including window aggregates. Match the table API's ID order. */
static int
compare_rows(const void *a, const void *b, void *arg)
{
	const int64 *ids = arg;
	int64		x = ids[*(const int *) a];
	int64		y = ids[*(const int *) b];

	return (x > y) - (x < y);
}

static Dataset
ordered_data(const Dataset *input)
{
	Dataset		out = *input;
	int		   *order = palloc_array(int, out.rows);

	for (int i = 0; i < out.rows; i++)
		order[i] = i;
	qsort_arg(order, out.rows, sizeof(int), compare_rows, input->ids);
	out.ids = palloc_array(int64, out.rows);
	out.points32 = palloc_array(float, (Size) out.rows * out.dim);
	for (int i = 0; i < out.rows; i++)
	{
		out.ids[i] = input->ids[order[i]];
		memcpy(out.points32 + (Size) i * out.dim, input->points32 + (Size) order[i] * out.dim,
			   sizeof(float) * out.dim);
	}
	return out;
}

static VxcOptions
group_options(const VxcGroup *group)
{
	Datum		args[11];

	if (!group->config)
		return vxc_options(NULL);
	for (int i = 0; i < lengthof(args); ++i)
	{
		bool		isnull;

		args[i] = GetAttributeByNum(DatumGetHeapTupleHeader(group->config), i + 1, &isnull);
		if (isnull)
			ereport(ERROR, (errmsg("HDBSCAN options cannot contain NULL fields")));
	}
	return vxc_options(args);
}

PG_FUNCTION_INFO_V1(vxc_hdbscan_final);
Datum
vxc_hdbscan_final(PG_FUNCTION_ARGS)
{
	VxcGroup	   *group = (VxcGroup *) PG_GETARG_POINTER(0);
	VxcOptions	opts = group_options(group);
	Dataset		data = ordered_data(&group->data);
	int64_t    *labels = palloc_array(int64_t, data.rows);
	float	   *prob = palloc_array(float, data.rows);
	char	   *medoids = palloc_array(char, data.rows);
	Oid			type = get_element_type(get_func_rettype(fcinfo->flinfo->fn_oid));
	TupleDesc	desc = lookup_rowtype_tupdesc(type, -1);
	ArrayBuildState *result = initArrayResult(type, CurrentMemoryContext, false);

	fit_vectors(&data, &opts, labels, prob, medoids, NULL);
	for (int i = 0; i < data.rows; i++)
	{
		Datum		fields[] = {Int64GetDatum(data.ids[i]), Int32GetDatum(labels[i]),
								Float4GetDatum(prob[i]), BoolGetDatum(medoids[i])};
		bool		nulls[4] = {false};
		HeapTuple	tuple = heap_form_tuple(desc, fields, nulls);

		accumArrayResult(result, HeapTupleGetDatum(tuple), false, type, CurrentMemoryContext);
		heap_freetuple(tuple);
		CHECK_FOR_INTERRUPTS();
	}
	ReleaseTupleDesc(desc);
	PG_RETURN_DATUM(makeArrayResult(result, CurrentMemoryContext));
}

PG_FUNCTION_INFO_V1(vxc_validity_final);
Datum
vxc_validity_final(PG_FUNCTION_ARGS)
{
	VxcGroup	   *group = (VxcGroup *) PG_GETARG_POINTER(0);
	VxcOptions	opts = group_options(group);
	Dataset		data;
	double		score;

	if (group->data.rows < 2)
		PG_RETURN_NULL();
	data = ordered_data(&group->data);
	fit_vectors(&data, &opts, data.ids, NULL, NULL, &score);
	if (isnan(score))
		PG_RETURN_NULL();
	PG_RETURN_FLOAT8(score);
}
