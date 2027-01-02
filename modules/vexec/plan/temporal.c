/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Offer the MobilityDB time index before checking a trip's exact value. */
#include "postgres.h"

#include "access/genam.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "catalog/dependency.h"
#include "catalog/namespace.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class_d.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_proc_d.h"
#include "catalog/pg_type.h"
#include "commands/extension.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/cost.h"
#include "parser/parse_func.h"
#include "parser/parsetree.h"
#include "utils/acl.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"

static bool
plain_join_qual(Node *node)
{
	ListCell   *lc;

	if (!node)
		return true;
	if (IsA(node, BoolExpr) && ((BoolExpr *) node)->boolop == AND_EXPR)
	{
		foreach(lc, ((BoolExpr *) node)->args)
			if (!plain_join_qual(lfirst(lc)))
				return false;
		return true;
	}
	if (IsA(node, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) node;
		Oid			fn = get_opcode(op->opno);

		return (fn == F_INT2EQ || fn == F_INT4EQ || fn == F_INT8EQ) &&
			list_length(op->args) == 2 && IsA(linitial(op->args), Var) &&
			IsA(lsecond(op->args), Var);
	}
	return false;
}

static bool
plain_join_input(Query *parse, Node *node)
{
	check_stack_depth();
	if (IsA(node, RangeTblRef))
	{
		RangeTblEntry *rte = rt_fetch(((RangeTblRef *) node)->rtindex, parse->rtable);

		return rte->rtekind == RTE_RELATION && rte->relkind == RELKIND_RELATION &&
			!rte->securityQuals && !rte->tablesample;
	}
	if (IsA(node, JoinExpr))
	{
		JoinExpr   *join = (JoinExpr *) node;

		return join->jointype == JOIN_INNER && plain_join_qual(join->quals) &&
			plain_join_input(parse, join->larg) && plain_join_input(parse, join->rarg);
	}
	return false;
}

static bool
time_index(Oid relid, AttrNumber attr, Oid op, int strategy)
{
	Relation	rel = table_open(relid, NoLock);
	List	   *indexes = RelationGetIndexList(rel);
	ListCell   *lc;
	bool		found = false;

	foreach(lc, indexes)
	{
		Relation	index = try_index_open(lfirst_oid(lc), AccessShareLock);

		if (!index)
			continue;
		found = index->rd_rel->relam == GIST_AM_OID && index->rd_index->indisvalid &&
			!index->rd_index->indcheckxmin && index->rd_index->indkey.values[0] == attr &&
			RelationGetIndexPredicate(index) == NIL &&
			get_op_opfamily_strategy(op, index->rd_opfamily[0]) == strategy;
		index_close(index, AccessShareLock);
		if (found)
			break;
	}
	list_free(indexes);
	table_close(rel, NoLock);
	return found;
}

void
vexec_infer_temporal_index_qual(Query *parse, PlannerGlobal *glob)
{
	const GpCoreApi *core;
	FromExpr   *jointree = parse->jointree;
	NullTest   *test;
	FuncExpr   *value;
	Var		   *trip;
	Var		   *instant;
	RangeTblEntry *rte;
	Oid			ext;
	Oid			nsp;
	char	   *schema;
	Oid			argtype = TIMESTAMPTZOID;
	Oid			span_fn;
	Oid			span_type;
	Oid			contains;
	Oid			contains_fn;
	CaseExpr   *span;
	CaseWhen   *finite;
	Expr	   *guard;
	ListCell   *lc;

	if (parse->commandType != CMD_SELECT || parse->hasRowSecurity || parse->hasModifyingCTE ||
		parse->hasSubLinks || parse->hasTargetSRFs || parse->rowMarks ||
		needs_fmgr_hook || !enable_indexscan || !jointree || !jointree->quals ||
		!IsA(jointree->quals, NullTest))
		return;
	test = castNode(NullTest, jointree->quals);
	if (test->nulltesttype != IS_NOT_NULL || test->argisrow || !IsA(test->arg, FuncExpr))
		return;
	value = castNode(FuncExpr, test->arg);
	if (value->funcid < FirstNormalObjectId || list_length(value->args) != 2 ||
		!IsA(linitial(value->args), Var) || !IsA(lsecond(value->args), Var))
		return;
	trip = linitial_node(Var, value->args);
	instant = lsecond_node(Var, value->args);
	if (trip->varlevelsup || instant->varlevelsup || trip->varno == instant->varno ||
		trip->varattno <= 0 || instant->varattno <= 0)
		return;
	if (instant->vartype == TIMESTAMPTZOID ?
		!vexec_mobility_function(value->funcid, "valueattimestamp", "Temporal_value_at_timestamptz") :
		!vexec_mobility_function(value->funcid, "attime", "Temporal_at_tstzspan"))
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	foreach(lc, jointree->fromlist)
		if (!plain_join_input(parse, lfirst(lc)))
			return;
	rte = rt_fetch(trip->varno, parse->rtable);
	if (rte->inh && has_subclass(rte->relid))
		return;
	ext = vexec_mobility_extension();
	nsp = get_extension_schema(ext);
	if (trip->vartype != GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid,
										CStringGetDatum("tgeompoint"), ObjectIdGetDatum(nsp)))
		return;

	schema = get_namespace_name(nsp);
	/* A nonempty restriction requires temporal overlap. Keep the exact
	 * restriction for sequence gaps, discrete values and open endpoints. */
	if (instant->vartype != TIMESTAMPTZOID)
	{
		Oid			op = OpernameGetOprid(list_make2(makeString(schema), makeString("&&")),
										  trip->vartype, instant->vartype);
		Oid			fn;

		if (!OidIsValid(op) || getExtensionOfObject(OperatorRelationId, op) != ext)
			return;
		fn = get_opcode(op);
		if ((!vexec_mobility_function(fn, "stboxoverlaps", "Overlaps_temporal_tstzspan") &&
			 !vexec_mobility_function(fn, "temporal_overlaps", "Overlaps_temporal_tstzspan")) ||
			object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK ||
			!time_index(rte->relid, trip->varattno, op, RTOverlapStrategyNumber))
			return;
		guard = make_opclause(op, BOOLOID, false, (Expr *) copyObject(trip),
							  (Expr *) copyObject(instant), InvalidOid, InvalidOid);
		jointree->quals = (Node *) makeBoolExpr(AND_EXPR, list_make2(guard, test), -1);
		glob->dependsOnRole = true;
		return;
	}
	span_fn = LookupFuncName(list_make2(makeString(schema), makeString("span")), 1, &argtype, true);
	if (!vexec_mobility_function(span_fn, "span", "Value_to_span") ||
		object_aclcheck(ProcedureRelationId, span_fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
		return;
	span_type = get_func_rettype(span_fn);
	contains = OpernameGetOprid(list_make2(makeString(schema), makeString("@>")),
								trip->vartype, span_type);
	if (!OidIsValid(contains) || getExtensionOfObject(OperatorRelationId, contains) != ext)
		return;
	contains_fn = get_opcode(contains);
	if ((!vexec_mobility_function(contains_fn, "stboxcontains", "Contains_temporal_tstzspan") &&
		 !vexec_mobility_function(contains_fn, "temporal_contains", "Contains_temporal_tstzspan")) ||
		object_aclcheck(ProcedureRelationId, contains_fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK ||
		!time_index(rte->relid, trip->varattno, contains, RTContainsStrategyNumber))
		return;

	/* The MobilityDB span constructor rejects infinities. A temporal point
	 * has finite timestamps, so a nonfinite or NULL probe has no value.
	 * Keep valueAtTimestamp for exclusive endpoints, gaps and interpolation. */
	finite = makeNode(CaseWhen);
	finite->expr = (Expr *) makeFuncExpr(F_ISFINITE_TIMESTAMPTZ, BOOLOID,
										list_make1(copyObject(instant)), InvalidOid,
										InvalidOid, COERCE_EXPLICIT_CALL);
	finite->result = (Expr *) makeFuncExpr(span_fn, span_type,
										  list_make1(copyObject(instant)), InvalidOid,
										  InvalidOid, COERCE_EXPLICIT_CALL);
	finite->location = -1;
	span = makeNode(CaseExpr);
	span->casetype = span_type;
	span->args = list_make1(finite);
	span->defresult = (Expr *) makeNullConst(span_type, -1, InvalidOid);
	span->location = -1;
	guard = make_opclause(contains, BOOLOID, false, (Expr *) copyObject(trip),
						  (Expr *) span, InvalidOid, InvalidOid);
	jointree->quals = (Node *) makeBoolExpr(AND_EXPR, list_make2(guard, test), -1);
	glob->dependsOnRole = true;
}
