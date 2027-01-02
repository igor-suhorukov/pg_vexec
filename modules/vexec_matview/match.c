/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Match analyzed expressions and join trees, never SQL strings. */
#include "postgres.h"

#include "access/transam.h"
#include "catalog/dependency.h"
#include "catalog/pg_class.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "commands/extension.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_func.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/prs2lock.h"
#include "utils/acl.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "matview.h"

typedef enum MatchKind
{
	ROWS,						/* keep the query's aggregation */
	SAME_GROUPS,				/* read one result row per group */
	ROLLUP						/* combine measures from finer groups */
} MatchKind;

typedef struct Mapping
{
	MatchKind	kind;
	Index		group_index;
	List	   *columns;
	List	   *group_keys;
	TupleDesc	desc;
	bool		failed;
} Mapping;

static bool
unsafe_function(Oid fn, void *context)
{
	return fn >= FirstNormalObjectId || func_volatile(fn) != PROVOLATILE_IMMUTABLE ||
		object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK;
}

static bool
unsafe_expr(Node *n, void *context)
{
	if (!n)
		return false;
	if (IsA(n, Var))
	{
		Var		   *v = (Var *) n;

		return v->varattno <= 0 || v->varlevelsup || v->vartype >= FirstNormalObjectId;
	}
	if (IsA(n, GroupingFunc))
	{
		if (((GroupingFunc *) n)->agglevelsup)
			return true;
	}
	else if (IsA(n, Aggref))
	{
		Aggref	   *a = (Aggref *) n;

		if (a->aggorder || a->aggdirectargs ||
			a->agglevelsup || a->aggvariadic)
			return true;
	}
	else if (!IsA(n, List) && !IsA(n, TargetEntry) && !IsA(n, Const) &&
			 !IsA(n, WindowFunc) && !IsA(n, SortGroupClause) &&
			 !IsA(n, Param) && !IsA(n, OpExpr) && !IsA(n, FuncExpr) &&
			 !IsA(n, BoolExpr) && !IsA(n, NullTest) && !IsA(n, BooleanTest) &&
			 !IsA(n, RelabelType) && !IsA(n, CoalesceExpr))
		return true;
	if (check_functions_in_node(n, unsafe_function, NULL))
		return true;
	return expression_tree_walker(n, unsafe_expr, NULL);
}

static bool
supported_from(Node *n)
{
	check_stack_depth();
	if (IsA(n, RangeTblRef))
		return true;
	if (IsA(n, JoinExpr))
	{
		JoinExpr   *join = (JoinExpr *) n;

		return join->jointype == JOIN_INNER && !join->alias &&
			!join->isNatural && !join->usingClause && join->quals &&
			!unsafe_expr(join->quals, NULL) &&
			supported_from(join->larg) && supported_from(join->rarg);
	}
	return false;
}

/* Preserve source order and repeated relations for exact join matching. */
List *
vexec_matview_sources(Query *q)
{
	List	   *sources = NIL;

	if (q->commandType != CMD_SELECT || q->rowMarks || q->hasRowSecurity ||
		q->hasTargetSRFs || q->hasSubLinks || q->hasModifyingCTE ||
		q->cteList || q->setOperations ||
		q->constraintDeps || !q->jointree ||
		list_length(q->jointree->fromlist) != 1 ||
		!supported_from(linitial(q->jointree->fromlist)))
		return NIL;
	foreach_ptr(RangeTblEntry, rte, q->rtable)
	{
		if (rte->rtekind == RTE_JOIN && rte->jointype == JOIN_INNER)
			continue;
		if (rte->rtekind == RTE_GROUP && q->hasGroupRTE &&
			rte == llast(q->rtable) && !unsafe_expr((Node *) rte->groupexprs, NULL))
			continue;
		if (rte->rtekind != RTE_RELATION ||
			(rte->relkind != RELKIND_RELATION && rte->relkind != RELKIND_FOREIGN_TABLE) ||
			rte->tablesample || rte->securityQuals || !rte->perminfoindex ||
			rte->rellockmode != AccessShareLock)
			return NIL;
		sources = lappend_oid(sources, rte->relid);
	}
	if (list_length(sources) != list_length(q->rteperminfos))
		return NIL;

	/* Window keys live in the target list, including resjunk entries.
	 * Frame offsets cannot reference input columns at this query level. */
	foreach_ptr(WindowClause, win, q->windowClause)
	{
		if (unsafe_expr(win->startOffset, NULL) || unsafe_expr(win->endOffset, NULL))
			return NIL;
	}
	if (unsafe_expr((Node *) q->targetList, NULL) ||
		unsafe_expr(q->jointree->quals, NULL) || unsafe_expr(q->havingQual, NULL) ||
		unsafe_expr(q->limitCount, NULL) || unsafe_expr(q->limitOffset, NULL))
		return NIL;
	return sources;
}

Query *
vexec_matview_definition(Relation mv)
{
	RewriteRule *rule;
	Query	   *query;

	if (mv->rd_rel->relkind != RELKIND_MATVIEW || !vexec_matview_managed_storage(mv) ||
		mv->rd_rel->relpersistence != RELPERSISTENCE_PERMANENT ||
		!mv->rd_rules || mv->rd_rules->numLocks != 1)
		return NULL;
	rule = mv->rd_rules->rules[0];
	if (rule->event != CMD_SELECT || !rule->isInstead || list_length(rule->actions) != 1)
		return NULL;

	/*
	 * The planner is allowed to modify expressions. Never pass the rule's
	 * relcache storage to it, even indirectly.
	 */
	query = copyObject(linitial_node(Query, rule->actions));
	if (query->hasWindowFuncs || query->distinctClause || query->groupingSets ||
		query->havingQual || query->limitCount || query->limitOffset)
		return NULL;
	if (query->hasGroupRTE)
	{
		RangeTblEntry *group = llast_node(RangeTblEntry, query->rtable);

		foreach_ptr(Node, key, group->groupexprs)
		{
			Oid			coll = exprCollation(key);

			if (OidIsValid(coll) && !get_collation_isdeterministic(coll))
				return NULL;
		}
	}
	return query;
}

static Var *
column_for(Node *expr, Mapping *map)
{
	foreach_ptr(TargetEntry, tle, map->columns)
	{
		Form_pg_attribute attr;

		if (tle->resjunk || tle->resno > map->desc->natts ||
			!equal(expr, tle->expr))
			continue;
		attr = TupleDescAttr(map->desc, tle->resno - 1);
		if (!attr->attisdropped && attr->atttypid == exprType(expr) &&
			attr->atttypmod == exprTypmod(expr) && attr->attcollation == exprCollation(expr))
			return makeVar(1, tle->resno, attr->atttypid, attr->atttypmod,
						   attr->attcollation, 0);
	}
	return NULL;
}

/*
 * COUNT and SUM(int2/int4) have bigint results. SUM(bigint) returns
 * numeric, so restore the original result type after combining groups.
 */
static Expr *
combine(Aggref *a, Var *column, bool count, Expr *filter)
{
	Aggref	   *agg = copyObject(a);
	Expr	   *result = (Expr *) agg;

	agg->args = list_make1(makeTargetEntry((Expr *) column, 1, NULL, false));
	agg->aggargtypes = list_make1_oid(column->vartype);
	agg->aggstar = false;
	agg->aggfilter = copyObject(filter);
	agg->aggtranstype = InvalidOid;
	agg->inputcollid = column->varcollid;
	switch (a->aggfnoid)
	{
		case F_COUNT_:
		case F_COUNT_ANY:
		case F_SUM_INT2:
		case F_SUM_INT4:
		case F_SUM_INT8:
		case F_SUM_NUMERIC:
			agg->aggfnoid = column->vartype == INT8OID ? F_SUM_INT8 : F_SUM_NUMERIC;
			agg->aggtype = NUMERICOID;
			if (a->aggtype == INT8OID)
				result = (Expr *) makeFuncExpr(F_INT8_NUMERIC, INT8OID, list_make1(agg),
											   InvalidOid, InvalidOid, COERCE_EXPLICIT_CAST);
			if (count)
			{
				CoalesceExpr *coalesce = makeNode(CoalesceExpr);
				Const	   *zero = makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
											 Int64GetDatum(0), false, FLOAT8PASSBYVAL);

				coalesce->coalescetype = INT8OID;
				coalesce->args = list_make2(result, zero);
				coalesce->location = -1;
				result = (Expr *) coalesce;
			}
			return result;
		case F_MIN_INT2:
		case F_MIN_INT4:
		case F_MIN_INT8:
		case F_MIN_DATE:
		case F_MIN_NUMERIC:
		case F_MAX_INT2:
		case F_MAX_INT4:
		case F_MAX_INT8:
		case F_MAX_DATE:
		case F_MAX_NUMERIC:
			return result;
		default:
			return NULL;
	}
}

/* Match SUM(x*x) or SUM(x::numeric*x::numeric) on the same input. */
static Var *
square_sum(Aggref *a, Mapping *map)
{
	Node	   *input = (Node *) linitial_node(TargetEntry, a->args)->expr;

	foreach_ptr(TargetEntry, tle, map->columns)
	{
		Aggref	   *sum;
		OpExpr	   *op;
		Node	   *arg;
		Oid			mul;

		if (tle->resjunk || !IsA(tle->expr, Aggref))
			continue;
		sum = (Aggref *) tle->expr;
		if ((sum->aggfnoid != F_SUM_NUMERIC && sum->aggfnoid != F_SUM_INT8 &&
			 sum->aggfnoid != F_SUM_INT4 && sum->aggfnoid != F_SUM_INT2) ||
			sum->aggdistinct || !equal(sum->aggfilter, a->aggfilter))
			continue;
		arg = (Node *) linitial_node(TargetEntry, sum->args)->expr;
		if (!IsA(arg, OpExpr))
			continue;
		op = (OpExpr *) arg;
		mul = get_opcode(op->opno);
		if ((mul != F_NUMERIC_MUL && mul != F_INT8MUL &&
			 mul != F_INT4MUL && mul != F_INT2MUL) ||
			!equal(linitial(op->args), lsecond(op->args)))
			continue;
		arg = linitial(op->args);
		if (IsA(arg, FuncExpr))
		{
			FuncExpr   *cast = (FuncExpr *) arg;

			if (cast->funcid == F_NUMERIC_INT2 || cast->funcid == F_NUMERIC_INT4 ||
				cast->funcid == F_NUMERIC_INT8)
				arg = linitial(cast->args);
		}
		if (equal(input, arg))
			return column_for((Node *) sum, map);
	}
	return NULL;
}

/*
 * Never average averages. The count must refer to the same nullable
 * expression, not COUNT(*). A NULL sum keeps an empty average NULL.
 */
static Expr *
rollup_moments(Aggref *a, Mapping *map, Expr *filter)
{
	Aggref	   *sum = copyObject(a);
	Aggref	   *count = copyObject(a);
	Var		   *s;
	Var		   *n;
	Expr	   *numerator;
	Expr	   *denominator;
	Var		   *squares = NULL;
	bool		sample = true;
	bool		stddev = false;
	bool		average = false;

	switch (a->aggfnoid)
	{
		case F_AVG_INT2:
		case F_AVG_INT4:
		case F_AVG_INT8:
		case F_AVG_NUMERIC:
			average = true;
			break;
		case F_STDDEV_POP_INT2:
		case F_STDDEV_POP_INT4:
		case F_STDDEV_POP_INT8:
		case F_STDDEV_POP_NUMERIC:
			sample = false;
			stddev = true;
			break;
		case F_STDDEV_INT2:
		case F_STDDEV_INT4:
		case F_STDDEV_INT8:
		case F_STDDEV_NUMERIC:
		case F_STDDEV_SAMP_INT2:
		case F_STDDEV_SAMP_INT4:
		case F_STDDEV_SAMP_INT8:
		case F_STDDEV_SAMP_NUMERIC:
			stddev = true;
			break;
		case F_VAR_POP_INT2:
		case F_VAR_POP_INT4:
		case F_VAR_POP_INT8:
		case F_VAR_POP_NUMERIC:
			sample = false;
			break;
		case F_VARIANCE_INT2:
		case F_VARIANCE_INT4:
		case F_VARIANCE_INT8:
		case F_VARIANCE_NUMERIC:
		case F_VAR_SAMP_INT2:
		case F_VAR_SAMP_INT4:
		case F_VAR_SAMP_INT8:
		case F_VAR_SAMP_NUMERIC:
			break;
		default:
			return NULL;
	}
	switch (linitial_oid(a->aggargtypes))
	{
		case INT2OID:
			sum->aggfnoid = F_SUM_INT2;
			break;
		case INT4OID:
			sum->aggfnoid = F_SUM_INT4;
			break;
		case INT8OID:
			sum->aggfnoid = F_SUM_INT8;
			break;
		case NUMERICOID:
			sum->aggfnoid = F_SUM_NUMERIC;
			break;
		default:
			return NULL;
	}
	sum->aggtype = get_func_rettype(sum->aggfnoid);
	count->aggfnoid = F_COUNT_ANY;
	count->aggtype = INT8OID;
	s = column_for((Node *) sum, map);
	n = column_for((Node *) count, map);
	if (!s || !n)
		return NULL;
	/* Keep both intermediate totals numeric. */
	sum->aggtype = count->aggtype = NUMERICOID;
	numerator = combine(sum, s, false, filter);
	denominator = combine(count, n, false, filter);
	if (!average)
	{
		Oid			types[] = {NUMERICOID, NUMERICOID, NUMERICOID, BOOLOID, BOOLOID};
		Oid			fn = LookupFuncName(list_make2(makeString("vexec_matview"),
												   makeString("finish_variance")), 5, types, true);
		Expr	   *ss;

		squares = square_sum(a, map);
		if (!squares || !OidIsValid(fn) ||
			getExtensionOfObject(ProcedureRelationId, fn) != get_extension_oid("vexec_matview", false) ||
			object_aclcheck(ProcedureRelationId, fn, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK)
			return NULL;
		ss = combine(sum, squares, false, filter);
		return (Expr *) makeFuncExpr(fn, NUMERICOID,
									 list_make5(denominator, numerator, ss, makeBoolConst(sample, false),
												makeBoolConst(stddev, false)),
									 InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL);
	}
	return (Expr *) makeFuncExpr(F_NUMERIC_DIV, NUMERICOID,
								 list_make2(numerator, denominator),
								 InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL);
}

static Expr *
rollup_measure(Aggref *a, Mapping *map, Expr *filter)
{
	Var		   *column = column_for((Node *) a, map);
	Expr	   *e = NULL;

	if (column)
		e = combine(a, column, a->aggfnoid == F_COUNT_ ||
					a->aggfnoid == F_COUNT_ANY, filter);
	return e ? e : rollup_moments(a, map, filter);
}

static Node *
map_expr(Node *n, Mapping *map)
{
	Var		   *column;

	if (!n || map->failed)
		return n;
	/* Retained GROUP Vars refer to the remapped group entry, not the MV. */
	if (IsA(n, Var) && ((Var *) n)->varno == map->group_index)
	{
		Var		   *v = copyObject((Var *) n);

		/* GROUPING SETS marks keys that can be nulled by the group RTE. */
		if (bms_is_member(map->group_index, v->varnullingrels))
		{
			v->varnullingrels = bms_del_member(v->varnullingrels, map->group_index);
			v->varnullingrels = bms_add_member(v->varnullingrels, 2);
		}
		v->varno = 2;
		v->varnosyn = 0;
		v->varattnosyn = 0;
		return (Node *) v;
	}

	/*
	 * A constant in a raw projection must stay a constant in an aggregate
	 * query. A scalar expression around a measure must be evaluated after
	 * combining groups, never taken from an arbitrary input group.
	 */
	column = (IsA(n, Var) || (map->group_keys && list_member(map->group_keys, n)) ||
			  (IsA(n, Aggref) && map->kind == SAME_GROUPS) ||
			  (map->kind == ROWS && (IsA(n, OpExpr) || IsA(n, FuncExpr)) &&
			   contain_var_clause(n))) ? column_for(n, map) : NULL;
	if (IsA(n, Aggref) && map->kind == ROLLUP)
	{
		Aggref	   *a = (Aggref *) n;
		Expr	   *e;

		/* Distinct values can be recovered from exposed keys. Partial
		 * distinct counts cannot be added across overlapping groups. */
		if (a->aggdistinct)
			return expression_tree_mutator(n, map_expr, map);

		/* An exact filtered measure already incorporates the predicate.
		 * Otherwise apply it to each input group of an unfiltered measure. */
		e = rollup_measure(a, map, NULL);
		if (!e && a->aggfilter)
		{
			Aggref	   *plain = copyObject(a);
			Expr	   *filter = (Expr *) map_expr((Node *) a->aggfilter, map);

			plain->aggfilter = NULL;
			e = rollup_measure(plain, map, filter);
		}
		if (e)
			return (Node *) e;
	}
	else if (column)
		return (Node *) column;
	if (IsA(n, Var) || (IsA(n, Aggref) && map->kind != ROWS))
	{
		map->failed = true;
		return n;
	}
	return expression_tree_mutator(n, map_expr, map);
}

static List *
group_keys(Query *q)
{
	if (!q->hasGroupRTE)
		return NIL;
	return llast_node(RangeTblEntry, q->rtable)->groupexprs;
}

Query *
vexec_matview_rewrite(Query *q, Relation mv)
{
	Query	   *view = vexec_matview_definition(mv);
	Mapping		map = {0};
	List	   *remaining;
	Query	   *rw;
	ParseState *pstate;
	RangeTblEntry *rte;
	List	   *groups;

	if (!view || !equal(vexec_matview_sources(view), vexec_matview_sources(q)) ||
		!equal(view->jointree->fromlist, q->jointree->fromlist))
		return NULL;

	/*
	 * Require each conjunct of the stored filter. Only predicates on
	 * available output columns may be applied to the surviving rows.
	 * make_ands_implicit may return the query's own list. Each candidate must
	 * start with all the original predicates, even after a failed match.
	 */
	remaining = list_copy(make_ands_implicit((Expr *) q->jointree->quals));
	foreach_ptr(Expr, clause, make_ands_implicit((Expr *) view->jointree->quals))
	{
		if (!list_member(remaining, clause))
			return NULL;
		remaining = list_delete(remaining, clause);
	}
	map.desc = RelationGetDescr(mv);
	map.columns = view->hasGroupRTE ?
		(List *) flatten_group_exprs(NULL, view, (Node *) view->targetList) : view->targetList;
	map.group_keys = groups = group_keys(view);
	if (!view->hasAggs && !groups)
		map.kind = ROWS;
	else if (groups && q->distinctClause && !q->hasDistinctOn &&
			 !q->hasAggs && !q->groupClause && !q->groupingSets && !q->havingQual && !q->hasWindowFuncs)
		/* Multiplicity is irrelevant when deduplicating projected keys. */
		map.kind = SAME_GROUPS;
	else
	{
		if ((!q->hasAggs && !q->groupClause) ||
			(!groups && (q->groupClause || q->groupingSets || remaining)) ||
			list_difference(group_keys(q), groups))
			return NULL;
		/* Even if the union of requested keys equals the stored keys,
		 * subtotals and duplicate grouping sets still require aggregation. */
		map.kind = (q->groupingSets || list_difference(groups, group_keys(q))) ?
			ROLLUP : SAME_GROUPS;
	}

	rw = copyObject(q);
	if (map.kind == SAME_GROUPS)
	{
		if (rw->hasGroupRTE)
		{
			rw->targetList = (List *) flatten_group_exprs(NULL, rw, (Node *) rw->targetList);
			rw->havingQual = flatten_group_exprs(NULL, rw, rw->havingQual);
			rw->hasGroupRTE = false;
		}
		rw->groupClause = NIL;
		rw->hasAggs = false;
		if (rw->havingQual)
		{
			remaining = lappend(remaining, rw->havingQual);
			rw->havingQual = NULL;
		}
	}
	else if (rw->hasGroupRTE)
	{
		RangeTblEntry *group = llast_node(RangeTblEntry, rw->rtable);

		map.group_index = list_length(rw->rtable);
		group->groupexprs = (List *) map_expr((Node *) group->groupexprs, &map);
	}
	rw->targetList = (List *) map_expr((Node *) rw->targetList, &map);
	rw->jointree->quals = map_expr((Node *) make_ands_explicit(remaining), &map);
	rw->havingQual = map_expr(rw->havingQual, &map);
	if (map.failed)
		return NULL;

	pstate = make_parsestate(NULL);
	addRangeTableEntryForRelation(pstate, mv, AccessShareLock, NULL, false, true);
	rte = linitial_node(RangeTblEntry, pstate->p_rtable);
	rw->rtable = rw->hasGroupRTE ? list_make2(rte, llast(rw->rtable)) : list_make1(rte);
	rw->jointree->fromlist = list_make1(makeNode(RangeTblRef));
	linitial_node(RangeTblRef, rw->jointree->fromlist)->rtindex = 1;
	rw->rteperminfos = pstate->p_rteperminfos;
	free_parsestate(pstate);
	return rw;
}
