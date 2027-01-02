/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * registry.c
 *	  vexec's side of the batch-source registry (pg_vector_executor.md
 *	  §3.5.1; the contract is vexec_source.h), and of the batch-sink
 *	  registry (§3.16; vexec_sink.h).
 *
 * The registry lives behind a rendezvous variable, and storage modules
 * register into it from their own _PG_init in any order with vexec.  vexec
 * makes it when it loads, reads it when it plans a scan, and shows it in
 * vexec.sources().  Heap and every access method without a source are read
 * through the slot path (§3.5.2, §3.5.5), from V1.  The sinks' registry is
 * the same, read when VecInsert writes and shown in vexec.sinks(), from VI.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "catalog/pg_am.h"
#include "funcapi.h"
#include "nodes/pathnodes.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/tuplestore.h"
#include "utils/typcache.h"

#include "vexec_sink.h"
#include "vexec_source.h"

#include "vexec.h"
#include "source/source.h"

PG_FUNCTION_INFO_V1(vexec_sources);
PG_FUNCTION_INFO_V1(vexec_sinks);

/* Keep executor parameters out of the ordinary constant pruning quals. */
static void
set_source_param(VexecSourceSpec *spec, int minor, Expr *qual, ParamExecData *params)
{
	FuncExpr   *fn;
	Var		   *var;
	Param	   *param;
	Const	   *radius = NULL;

	if (!IsA(qual, FuncExpr))
		return;
	fn = (FuncExpr *) qual;
	if (fn->funcretset)
		return;
	if (minor >= 28 && list_length(fn->args) == 3)
	{
		radius = lthird(fn->args);
		if (!IsA(radius, Const) || radius->consttype != FLOAT8OID || radius->constisnull ||
			!isfinite(DatumGetFloat8(radius->constvalue)) || DatumGetFloat8(radius->constvalue) < 0)
			return;
	}
	else if (list_length(fn->args) != 2)
		return;
	var = linitial(fn->args);
	param = lsecond(fn->args);
	if (IsA(var, Param))
	{
		var = lsecond(fn->args);
		param = linitial(fn->args);
	}
	if (!IsA(var, Var) || var->varattno <= 0 || var->varlevelsup ||
		!IsA(param, Param) || param->paramkind != PARAM_EXEC ||
		param->paramtype != var->vartype)
		return;
	spec->param_func = fn->funcid;
	spec->param_radius = radius;
	spec->param_column = var->varattno;
	if (params)
		spec->param_value = &params[param->paramid];
}

/*
 * Restrict sibling conjuncts to plain, non-throwing built-in comparisons.
 * The source must never skip an error or a side effect to evaluate a
 * later spatial condition. Neither casts nor user-defined operators qualify.
 */
bool
vexec_source_safe_comparison(OpExpr *op)
{
	Var		   *v;
	Const	   *c;
	TypeCacheEntry *tc;

	if (op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
		return false;
	v = linitial(op->args);
	c = lsecond(op->args);
	if (IsA(v, Const))
	{
		v = lsecond(op->args);
		c = linitial(op->args);
	}
	if (!IsA(v, Var) || v->varattno <= 0 || v->varlevelsup ||
		!IsA(c, Const) || v->vartype != c->consttype)
		return false;
	switch (v->vartype)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case DATEOID:
		case TIMESTAMPOID:
		case TIMESTAMPTZOID:
			tc = lookup_type_cache(v->vartype, TYPECACHE_BTREE_OPFAMILY);
			return get_op_opfamily_strategy(op->opno, tc->btree_opf) > 0;
		default:
			return false;
	}
}

/* Use the same rule before and after setrefs. Only an entire top-level
 * conjunct may supply the box. Leave the ordinary pruning quals intact. */
void
vexec_source_param(VexecSourceSpec *spec, int minor, List *clauses,
				   const Bitmapset *relids, ParamExecData *params)
{
	Expr	   *candidate = NULL;
	ListCell   *lc;

	foreach(lc, clauses)
	{
		Expr	   *expr;

		if (relids)
		{
			RestrictInfo *ri = lfirst_node(RestrictInfo, lc);

			if (ri->security_level || !bms_is_subset(ri->clause_relids, relids))
				return;
			expr = ri->clause;
		}
		else
			expr = lfirst(lc);
		if (!candidate && IsA(expr, FuncExpr))
			candidate = expr;
		else if (!IsA(expr, OpExpr) || !vexec_source_safe_comparison((OpExpr *) expr))
			return;
	}
	if (candidate)
		set_source_param(spec, minor, candidate, params);
}

void
vexec_source_registry_install(void)
{
	(void) vexec_source_registry();
}

/*
 * How a relation's scan would get its batches: through the source its
 * access method registered, or through the slot path, which every access
 * method that can be scanned at all has.  *how names which.
 */
const VexecSourceRoutine *
vexec_source_for(Relation rel, const char **how)
{
	const VexecSourceRoutine *src;

	if (rel->rd_tableam == NULL)
	{
		*how = "no table access method";
		return NULL;
	}
	src = vexec_find_source(rel->rd_tableam);
	if (src != NULL)
	{
		*how = src->name ? src->name : "a registered source";
		return src;
	}
	*how = "the slot path";
	return NULL;
}

/* The name of the table access method of this database a routine serves. */
static char *
source_am_name(const TableAmRoutine *routine)
{
	Relation	pg_am;
	SysScanDesc scan;
	HeapTuple	tup;
	char	   *amname = NULL;

	pg_am = table_open(AccessMethodRelationId, AccessShareLock);
	scan = systable_beginscan(pg_am, InvalidOid, false, NULL, 0, NULL);
	while ((tup = systable_getnext(scan)) != NULL)
	{
		Form_pg_am	am = (Form_pg_am) GETSTRUCT(tup);

		if (am->amtype == AMTYPE_TABLE &&
			GetTableAmRoutine(am->amhandler) == routine)
		{
			amname = pstrdup(NameStr(am->amname));
			break;
		}
	}
	systable_endscan(scan);
	table_close(pg_am, AccessShareLock);
	return amname;
}

/*
 * vexec.sources(): the sources registered in this server, each with the
 * table access method of this database it serves, if any.
 */
Datum
vexec_sources(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	VexecSourceRegistry **rv;
	VexecSourceRegistry *reg;
	int			i;

	InitMaterializedSRF(fcinfo, 0);

	rv = (VexecSourceRegistry **) find_rendezvous_variable(VEXEC_SOURCE_RENDEZVOUS);
	reg = *rv;
	if (reg == NULL || reg->magic != VEXEC_SOURCE_MAGIC)
		PG_RETURN_VOID();

	for (i = 0; i < reg->nsources; i++)
	{
		const VexecSourceRoutine *src = reg->sources[i];
		Datum		values[7];
		bool		nulls[7] = {false, false, false, false, false, false, false};
		char	   *amname = source_am_name(src->am);

		values[0] = CStringGetTextDatum(src->name ? src->name : "");
		if (amname)
			values[1] = CStringGetTextDatum(amname);
		else
			nulls[1] = true;
		values[2] = Int32GetDatum(src->minor);
		values[3] = BoolGetDatum(VEXEC_SOURCE_HAS(src, estimate));
		values[4] = BoolGetDatum(VEXEC_SOURCE_HAS(src, aggregate));
		values[5] = BoolGetDatum(VEXEC_SOURCE_HAS(src, set_keys));
		values[6] = BoolGetDatum(VEXEC_SOURCE_HAS(src, dictionary_id));
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	PG_RETURN_VOID();
}

/*
 * vexec.sinks(): the sinks registered in this server, each with the table
 * access method of this database it serves, if any.
 */
Datum
vexec_sinks(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	VexecSinkRegistry **rv;
	VexecSinkRegistry *reg;
	int			i;

	InitMaterializedSRF(fcinfo, 0);

	rv = (VexecSinkRegistry **) find_rendezvous_variable(VEXEC_SINK_RENDEZVOUS);
	reg = *rv;
	if (reg == NULL || reg->magic != VEXEC_SINK_MAGIC)
		PG_RETURN_VOID();

	for (i = 0; i < reg->nsinks; i++)
	{
		const VexecSinkRoutine *sink = reg->sinks[i];
		Datum		values[3];
		bool		nulls[3] = {false, false, false};
		char	   *amname = source_am_name(sink->am);

		values[0] = CStringGetTextDatum(sink->name ? sink->name : "");
		if (amname)
			values[1] = CStringGetTextDatum(amname);
		else
			nulls[1] = true;
		values[2] = Int32GetDatum(sink->minor);
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	PG_RETURN_VOID();
}
