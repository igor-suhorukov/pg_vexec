/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Compare the stored integer when a numeric literal has an exact inverse. */
#include "postgres.h"

#include "access/stratnum.h"
#include "access/table.h"
#include "catalog/pg_index.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_opfamily_d.h"
#include "catalog/pg_proc_d.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/miscnodes.h"
#include "utils/acl.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/numeric.h"
#include "utils/syscache.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "expr/kernel.h"
#include "plan/plan.h"
#include "plan/shape.h"

static bool
permitted(Oid fn)
{
	return OidIsValid(fn) && vexec_kernel_permitted(fn) &&
		object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) == ACLCHECK_OK;
}

/* Retain the original predicate for expression and partial index matching. */
static bool
simple_indexes(Oid relid)
{
	Relation rel = table_open(relid, NoLock);
	List *indexes = RelationGetIndexList(rel);
	ListCell *lc;
	bool simple = true;

	foreach(lc, indexes)
	{
		HeapTuple tup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(lfirst_oid(lc)));

		if (!HeapTupleIsValid(tup))
			continue;
		simple = heap_attisnull(tup, Anum_pg_index_indexprs, NULL) &&
			heap_attisnull(tup, Anum_pg_index_indpred, NULL);
		ReleaseSysCache(tup);
		if (!simple)
			break;
	}
	list_free(indexes);
	table_close(rel, NoLock);
	return simple;
}

static Expr *
integer_filter(OpExpr *op)
{
	FuncExpr *cast;
	Const *literal;
	Var *var;
	Numeric number;
	ErrorSaveContext err = { .type = T_ErrorSaveContext };
	int64 value;
	Oid fn, cmp;
	StrategyNumber strategy;

	if (list_length(op->args) != 2 || !IsA(linitial(op->args), FuncExpr) ||
		!IsA(lsecond(op->args), Const) || op->opno >= FirstNormalObjectId)
		return NULL;
	cast = linitial_node(FuncExpr, op->args);
	literal = lsecond_node(Const, op->args);
	if (cast->funcformat != COERCE_IMPLICIT_CAST || list_length(cast->args) != 1 ||
		!IsA(linitial(cast->args), Var) || literal->consttype != NUMERICOID ||
		literal->constisnull ||
		(cast->funcid != F_NUMERIC_INT4 && cast->funcid != F_NUMERIC_INT2 &&
		 cast->funcid != F_NUMERIC_INT8))
		return NULL;
	var = linitial_node(Var, cast->args);
	if (var->varlevelsup || var->varno != 1 || var->varattno <= 0)
		return NULL;
	fn = get_opcode(op->opno);
	switch (fn)
	{
		case F_NUMERIC_LT: strategy = BTLessStrategyNumber; break;
		case F_NUMERIC_LE: strategy = BTLessEqualStrategyNumber; break;
		case F_NUMERIC_EQ: strategy = BTEqualStrategyNumber; break;
		case F_NUMERIC_GE: strategy = BTGreaterEqualStrategyNumber; break;
		case F_NUMERIC_GT: strategy = BTGreaterStrategyNumber; break;
		default: return NULL;
	}

	/* numeric_int8_safe rounds. Reject fractions, nonfinite values and
	 * overflow, including values whose rounding would cross the boundary. */
	number = DatumGetNumeric(literal->constvalue);
	value = numeric_int8_safe(number, (Node *) &err);
	if (SOFT_ERROR_OCCURRED(&err) ||
		!DatumGetBool(DirectFunctionCall2(numeric_eq, NumericGetDatum(number),
										 NumericGetDatum(int64_to_numeric(value)))))
		return NULL;
	literal = shape_integer_const(var->vartype, value);
	if (!literal)
		return NULL;
	cmp = get_opfamily_member(INTEGER_BTREE_FAM_OID, var->vartype, var->vartype, strategy);
	if (!OidIsValid(cmp) || !permitted(cast->funcid) || !permitted(fn) ||
		!permitted(get_opcode(cmp)))
		return NULL;
	return make_opclause(cmp, BOOLOID, false, (Expr *) var, (Expr *) literal,
						 InvalidOid, InvalidOid);
}

void
vexec_fold_filter_casts(Query *q, PlannerGlobal *glob)
{
	RangeTblEntry *rte;
	List *quals;
	ListCell *lc;
	List *newquals = NIL;

	if (!vexec_enable_scan || !shape_plain(q) || !q->jointree->quals ||
		q->hasSubLinks || list_length(q->rtable) != 1)
		return;
	rte = linitial_node(RangeTblEntry, q->rtable);
	if (rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_RELATION ||
		rte->securityQuals || rte->tablesample)
		return;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	foreach(lc, quals)
	{
		Expr *filter;

		if (!IsA(lfirst(lc), OpExpr) || !(filter = integer_filter(lfirst(lc))))
			continue;
		if (!newquals)
		{
			const GpCoreApi *core = vexec_gp_core();

			if ((core && !core->is_single_node()) || (rte->inh && has_subclass(rte->relid)) ||
				!simple_indexes(rte->relid))
				return;
			newquals = list_copy(quals);
			glob->dependsOnRole = true;
		}
		lfirst(list_nth_cell(newquals, foreach_current_index(lc))) = filter;
	}
	if (newquals)
		q->jointree->quals = (Node *) make_ands_explicit(newquals);
}
