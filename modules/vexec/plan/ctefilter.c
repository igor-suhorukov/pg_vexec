/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Apply the union of the consumers' required keys before aggregating a CTE. */
#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/pg_class.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_type_d.h"
#include "common/int.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "utils/typcache.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"
#include "plan/shape.h"

#define MAX_CTE_REFS 8

/* The parser leaves an integer literal addition as an operator expression. */
static Node *
integer_literal(Node *n)
{
	OpExpr *op;
	Const *a, *b;
	int32 sum;

	if (IsA(n, Const))
		return n;
	if (!IsA(n, OpExpr))
		return NULL;
	op = castNode(OpExpr, n);
	if (get_opcode(op->opno) != F_INT4PL || list_length(op->args) != 2 ||
		!IsA(linitial(op->args), Const) || !IsA(lsecond(op->args), Const))
		return NULL;
	a = linitial_node(Const, op->args);
	b = lsecond_node(Const, op->args);
	if (a->constisnull || b->constisnull ||
		pg_add_s32_overflow(DatumGetInt32(a->constvalue), DatumGetInt32(b->constvalue), &sum))
		return NULL;
	return (Node *) makeConst(INT4OID, -1, InvalidOid, sizeof(int32),
							 Int32GetDatum(sum), false, true);
}

/* The added predicate is necessary for at least one consumer. Original
 * predicates still decide which surviving rows each consumer sees. */
static List *
consumer_keys(Query *q, AttrNumber *attno)
{
	Bitmapset *seen = NULL;
	List *keys = NIL;

	foreach_ptr(Node, term, make_ands_implicit((Expr *) q->jointree->quals))
	{
		OpExpr *op;
		Node *arg;
		Var *key;
		Const *value;

		if (!IsA(term, OpExpr))
			continue;
		op = castNode(OpExpr, term);
		if (list_length(op->args) != 2)
			continue;
		key = shape_var(linitial(op->args));
		arg = lsecond(op->args);
		if (!key)
		{
			key = shape_var(arg);
			arg = linitial(op->args);
		}
		if (!key || (*attno && key->varattno != *attno) ||
			bms_is_member(key->varno, seen))
			continue;
		arg = integer_literal(arg);
		if (!arg || !(value = shape_integer_equality(op, key, arg)))
			continue;
		*attno = key->varattno;
		seen = bms_add_member(seen, key->varno);
		keys = list_append_unique(keys, value);
	}
	return bms_num_members(seen) == list_length(q->rtable) ? keys : NIL;
}

/* Bounded numeric columns can contain NaN, which these operations and SUM
 * propagate. The bounded expression depth and positive integral divisors
 * keep the finite results within Numeric's representable range. */
static bool
safe_sum_arg(Node *n, int depth)
{
	Var *v = shape_var(n);
	OpExpr *op;
	Node *left, *right;

	if (v)
		return v->vartype == NUMERICOID && v->vartypmod >= VARHDRSZ;
	if (depth == 0 || !IsA(n, OpExpr))
		return false;
	op = castNode(OpExpr, n);
	if (list_length(op->args) != 2)
		return false;
	left = linitial(op->args);
	right = lsecond(op->args);
	switch (get_opcode(op->opno))
	{
		case F_NUMERIC_ADD:
		case F_NUMERIC_SUB:
			return safe_sum_arg(left, depth - 1) && safe_sum_arg(right, depth - 1);
		case F_NUMERIC_DIV:
			if (IsA(right, FuncExpr))
			{
				FuncExpr *cast = castNode(FuncExpr, right);
				Node *arg;

				if (cast->funcid != F_NUMERIC_INT4 || list_length(cast->args) != 1)
					return false;
				arg = linitial(cast->args);
				return IsA(arg, Const) && !castNode(Const, arg)->constisnull &&
					DatumGetInt32(castNode(Const, arg)->constvalue) > 0 &&
					safe_sum_arg(left, depth - 1);
			}
			break;
	}
	return false;
}

static bool
safe_output(Node *n)
{
	Aggref *agg;

	if (shape_var(n) || IsA(n, Const))
		return true;
	if (!IsA(n, Aggref))
		return false;
	agg = castNode(Aggref, n);
	return agg->aggfnoid == F_SUM_NUMERIC && !agg->agglevelsup &&
		!agg->aggfilter && !agg->aggdistinct && !agg->aggorder &&
		list_length(agg->args) == 1 &&
		safe_sum_arg((Node *) linitial_node(TargetEntry, agg->args)->expr, 6);
}

static bool
union_all_leaves(Node *n, int *leaves)
{
	SetOperationStmt *set;

	check_stack_depth();
	if (IsA(n, RangeTblRef))
		return castNode(RangeTblRef, n)->rtindex == ++*leaves;
	if (!IsA(n, SetOperationStmt))
		return false;
	set = castNode(SetOperationStmt, n);
	return set->op == SETOP_UNION && set->all &&
		union_all_leaves(set->larg, leaves) && union_all_leaves(set->rarg, leaves);
}

static Var *
producer_key(Query *q, AttrNumber attno)
{
	RangeTblEntry *group;
	TargetEntry *tle;
	Var *key;

	if (!shape_plain(q) || !q->hasGroupRTE || !q->hasAggs || q->hasSubLinks ||
		q->cteList || q->setOperations || q->havingQual || q->windowClause ||
		q->limitCount || q->limitOffset || q->sortClause || q->distinctClause ||
		!shape_base_inputs(q) || vexec_unsafe_merge_predicate(q->jointree->quals, NULL))
		return NULL;
	foreach_ptr(Node, from, q->jointree->fromlist)
		if (!IsA(from, RangeTblRef))
			return NULL;
	foreach_ptr(TargetEntry, target, q->targetList)
		if (!safe_output((Node *) target->expr))
			return NULL;

	tle = get_tle_by_resno(q->targetList, attno);
	key = tle && tle->ressortgroupref ? shape_var((Node *) tle->expr) : NULL;
	group = llast_node(RangeTblEntry, q->rtable);
	if (!key || group->rtekind != RTE_GROUP || key->varno != list_length(q->rtable))
		return NULL;
	key = shape_var(list_nth(group->groupexprs, key->varattno - 1));
	if (!key)
		return NULL;

	/* Leave producers that already restrict this key on their current path. */
	foreach_ptr(Var, var, pull_var_clause(q->jointree->quals, 0))
		if (var->varno == key->varno && var->varattno == key->varattno)
			return NULL;
	return key;
}

static double
catalog_rows(Oid relid)
{
	HeapTuple tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
	double rows;

	if (!HeapTupleIsValid(tuple))
		return 0;
	rows = ((Form_pg_class) GETSTRUCT(tuple))->reltuples;
	ReleaseSysCache(tuple);
	return rows;
}

static bool
restrictive_key(Query *q, Var *key, int values)
{
	Oid relid = rt_fetch(key->varno, q->rtable)->relid;
	HeapTuple tuple;
	double distinct;

	tuple = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(relid),
							Int16GetDatum(key->varattno), BoolGetDatum(false));
	if (!HeapTupleIsValid(tuple))
		return false;
	distinct = ((Form_pg_statistic) GETSTRUCT(tuple))->stadistinct;
	ReleaseSysCache(tuple);
	if (distinct < 0)
		distinct *= -catalog_rows(relid);
	return distinct >= 8 * values;
}

static Expr *
key_filter(Var *key, List *keys)
{
	ScalarArrayOpExpr *op = makeNode(ScalarArrayOpExpr);
	ArrayExpr *array = makeNode(ArrayExpr);

	array->element_typeid = key->vartype;
	array->array_typeid = get_array_type(key->vartype);
	array->elements = copyObject(keys);
	array->location = -1;
	op->opno = lookup_type_cache(key->vartype, TYPECACHE_EQ_OPR)->eq_opr;
	op->opfuncid = get_opcode(op->opno);
	op->useOr = true;
	op->args = list_make2(copyObject(key), array);
	op->location = -1;
	return (Expr *) op;
}

void
vexec_filter_shared_cte(Query *q)
{
	const GpCoreApi *core;
	CommonTableExpr *cte;
	Query *producer;
	AttrNumber attno = 0;
	List *keys;
	Expr *filters[MAX_CTE_REFS];
	ListCell *lc;
	int refs = list_length(q->rtable);
	int leaves = 0;
	double largest = 0;

	if (list_length(q->cteList) != 1 || refs < 2 || refs > MAX_CTE_REFS ||
		!shape_plain(q) || q->hasSubLinks || q->setOperations ||
		list_length(q->jointree->fromlist) != refs)
		return;
	cte = shape_cte(q, linitial_node(RangeTblEntry, q->rtable), 0);
	if (!cte || cte->cterefcount != refs)
		return;
	foreach_ptr(RangeTblEntry, rte, q->rtable)
		if (shape_cte(q, rte, 0) != cte)
			return;
	foreach(lc, q->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef) ||
			lfirst_node(RangeTblRef, lc)->rtindex != foreach_current_index(lc) + 1)
			return;

	core = vexec_gp_core();
	if ((core && !core->is_single_node()) || contain_volatile_functions((Node *) q))
		return;
	producer = castNode(Query, cte->ctequery);
	if (!shape_plain(producer) || producer->cteList || producer->limitCount ||
		producer->limitOffset || producer->sortClause || !producer->setOperations ||
		list_length(producer->rtable) > MAX_CTE_REFS ||
		!union_all_leaves(producer->setOperations, &leaves) || leaves != list_length(producer->rtable))
		return;
	keys = consumer_keys(q, &attno);
	if (!keys)
		return;
	foreach(lc, producer->rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);
		Query *leaf;
		Var *key;
		Expr *filter;

		if (rte->rtekind != RTE_SUBQUERY || rte->lateral || rte->security_barrier)
			return;
		leaf = rte->subquery;
		key = producer_key(leaf, attno);
		if (!key || key->vartype != linitial_node(Const, keys)->consttype ||
			!restrictive_key(leaf, key, list_length(keys)))
			return;
		filter = key_filter(key, keys);
		if (vexec_missing_execute((Node *) filter, NULL))
			return;
		filters[foreach_current_index(lc)] = filter;
		foreach_ptr(RangeTblEntry, input, leaf->rtable)
			if (input->rtekind == RTE_RELATION)
			{
				double rows = catalog_rows(input->relid);

				largest = Max(largest, rows);
			}
	}
	if (largest < 1000000)
		return;
	foreach(lc, producer->rtable)
	{
		Query *leaf = lfirst_node(RangeTblEntry, lc)->subquery;

		leaf->jointree->quals = make_and_qual(leaf->jointree->quals,
											 (Node *) filters[foreach_current_index(lc)]);
	}
}
