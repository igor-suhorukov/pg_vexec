/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* The SQL shape of a batch UDF is batch_value(f(ARRAY[x], ARRAY[y], ...)).
 * The caller promises that f maps each row independently and in order.
 * Keep both calls visible to PostgreSQL for privileges and dependencies. */
#include "postgres.h"

#include "catalog/namespace.h"
#include "catalog/pg_proc.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "utils/array.h"
#include "utils/lsyscache.h"

#include "expr/kernel.h"

PG_FUNCTION_INFO_V1(vexec_batch_value);

ArrayType *
vexec_batch_result(Datum result, Oid element, int count)
{
	ArrayType  *array = DatumGetArrayTypeP(result);

	if (ARR_ELEMTYPE(array) != element || ARR_NDIM(array) != 1 ||
		ARR_DIMS(array)[0] != count)
		ereport(ERROR,
				(errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
				 errmsg("batch UDF must return a one-dimensional array of %d element(s)", count)));
	return array;
}

Datum
vexec_batch_value(PG_FUNCTION_ARGS)
{
	ArrayType  *array = PG_GETARG_ARRAYTYPE_P(0);
	Oid			element = ARR_ELEMTYPE(array);
	int16		len;
	bool		byval;
	char		align;
	Datum		value;

	vexec_batch_result(PointerGetDatum(array), element, 1);
	get_typlenbyvalalign(element, &len, &byval, &align);
	value = array_get_element(PointerGetDatum(array), 1, ARR_LBOUND(array),
							  -1, len, byval, align, &fcinfo->isnull);
	return value;
}

/* Constant folding turns ARRAY[constant] into an array Const. */
static Expr *
singleton_value(Expr *arg)
{
	if (IsA(arg, ArrayExpr))
	{
		ArrayExpr  *a = (ArrayExpr *) arg;

		if (!a->multidims && list_length(a->elements) == 1 &&
			exprType(linitial(a->elements)) == a->element_typeid)
			return linitial(a->elements);
	}
	else if (IsA(arg, Const))
	{
		Const	   *c = (Const *) arg;
		Oid			element = get_element_type(c->consttype);
		ArrayType  *array;
		int16		len;
		bool		byval;
		char		align;
		Datum		value;
		bool		isnull;

		if (!OidIsValid(element) || c->constisnull || get_array_type(element) != c->consttype)
			return NULL;
		array = DatumGetArrayTypeP(c->constvalue);
		if (ARR_NDIM(array) != 1 || ARR_DIMS(array)[0] != 1 || ARR_LBOUND(array)[0] != 1)
			return NULL;
		get_typlenbyvalalign(element, &len, &byval, &align);
		value = array_get_element(PointerGetDatum(array), 1, ARR_LBOUND(array),
								  -1, len, byval, align, &isnull);
		return (Expr *) makeConst(element, -1, c->constcollid, len, value, isnull, byval);
	}
	return NULL;
}

bool
vexec_batch_arguments(FuncExpr *marker, FuncExpr **function, List **inputs)
{
	FuncExpr   *f;
	FmgrInfo	info;
	ListCell   *lc;

	if (list_length(marker->args) != 1 || !IsA(linitial(marker->args), FuncExpr))
		return false;
	f = linitial_node(FuncExpr, marker->args);
	if (f->args == NIL || f->funcretset || f->funcvariadic ||
		get_array_type(marker->funcresulttype) != f->funcresulttype ||
		get_func_namespace(marker->funcid) != get_namespace_oid("vexec", true) ||
		func_volatile(marker->funcid) == PROVOLATILE_VOLATILE || !vexec_kernel_permitted(marker->funcid))
		return false;
	/* Check the actual scalar implementation, including after CREATE OR REPLACE. */
	fmgr_info(marker->funcid, &info);
	if (info.fn_addr != vexec_batch_value ||
		func_volatile(f->funcid) == PROVOLATILE_VOLATILE || !vexec_kernel_permitted(f->funcid))
		return false;
	*inputs = NIL;
	foreach(lc, f->args)
	{
		Expr	   *value = singleton_value(lfirst(lc));

		if (value == NULL)
			return false;
		*inputs = lappend(*inputs, value);
	}
	*function = f;
	return true;
}
