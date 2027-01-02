/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Share a costly immutable operand of two float comparisons without eager
 * evaluation. A simple CASE holds the operand at its original first demand;
 * CaseTestExpr reads it inside each WHEN. Core still owns errors and NULLs,
 * including on native scans below min_rows and under LIMIT. */
#include "postgres.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_class.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_type_d.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/cost.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "vexec.h"
#include "plan/plan.h"

static bool
unsafe(Node *node, void *context)
{
	(void) context;
	if (!node) return false;
	if (IsA(node, SubLink) || IsA(node, SubPlan) || IsA(node, Query) ||
		IsA(node, CoerceToDomain) || IsA(node, CoerceViaIO) || IsA(node, SQLValueFunction)) return true;
	if (IsA(node, FuncExpr))
	{
		FuncExpr *f = (FuncExpr *) node;
		if (f->funcretset || func_volatile(f->funcid) != PROVOLATILE_IMMUTABLE) return true;
		/* Planning has not expanded defaults yet. Only literal defaults are
		 * certified here; a volatile omitted default must never be shared. */
		if (list_length(f->args) < get_func_nargs(f->funcid))
		{
			HeapTuple t = SearchSysCache1(PROCOID, ObjectIdGetDatum(f->funcid));
			bool null, bad = false;
			Datum d;
			ListCell *lc;
			if (!HeapTupleIsValid(t)) return true;
			d = SysCacheGetAttr(PROCOID, t, Anum_pg_proc_proargdefaults, &null);
			if (null) bad = true;
			else foreach(lc, (List *) stringToNode(TextDatumGetCString(d)))
				if (!IsA(lfirst(lc), Const)) bad = true;
			ReleaseSysCache(t);
			if (bad) return true;
		}
	}
	return expression_tree_walker(node, unsafe, NULL);
}

static Node *
operand(OpExpr *op, int *position)
{
	Oid fn = get_opcode(op->opno);
	if (op->opretset || list_length(op->args) != 2 ||
		(fn != F_FLOAT8LT && fn != F_FLOAT8LE && fn != F_FLOAT8GT && fn != F_FLOAT8GE &&
		 fn != F_FLOAT8EQ && fn != F_FLOAT8NE)) return NULL;
	for (int i = 0; i < 2; i++)
	{
		Node *bound = list_nth(op->args, 1-i);
		/* Integer literals' implicit float8 casts have not been folded at
		 * planner_setup_hook. Retain those literal casts for core to fold. */
		if (IsA(bound, FuncExpr))
		{
			FuncExpr *f = (FuncExpr *) bound;
			Oid cast = f->funcid;
			if (!f->funcretset && f->funcformat != COERCE_EXPLICIT_CALL &&
				list_length(f->args) == 1 &&
				(cast == F_FLOAT8_INT2 || cast == F_FLOAT8_INT4 || cast == F_FLOAT8_INT8 ||
				 cast == F_FLOAT8_FLOAT4 || cast == F_FLOAT8_NUMERIC) &&
				func_volatile(f->funcid) == PROVOLATILE_IMMUTABLE)
				bound = linitial(f->args);
		}
		/* A NULL comparison can become a one-time false filter and suppress
		 * even a raising operand. Keep that native optimization untouched.
		 * The permitted casts cannot return NULL for a non-NULL literal. */
		if (IsA(bound, Const) && !((Const *) bound)->constisnull &&
			exprType(list_nth(op->args, i)) == FLOAT8OID)
		{ *position = i; return list_nth(op->args, i); }
	}
	return NULL;
}

static Node *
share_qual(Node *node, void *context)
{
	BoolExpr *b;
	OpExpr *ops[2];
	Node *a, *other;
	int positions[2];
	QualCost cost;
	CaseExpr *c;
	BoolExpr *predicate;
	if (!node) return NULL;
	if (!IsA(node, BoolExpr)) return copyObject(node);
	b = (BoolExpr *) node;
	if ((b->boolop != OR_EXPR && b->boolop != AND_EXPR) || list_length(b->args) != 2 ||
		!IsA(linitial(b->args), OpExpr) || !IsA(lsecond(b->args), OpExpr))
		return expression_tree_mutator(node, share_qual, context);
	ops[0] = linitial_node(OpExpr, b->args); ops[1] = lsecond_node(OpExpr, b->args);
	a = operand(ops[0], &positions[0]); other = operand(ops[1], &positions[1]);
	if (!a || !other || !equal(a, other) || IsA(a, Var) || IsA(a, Const) || IsA(a, Param) ||
		!contain_var_clause(a) || contain_mutable_functions(a) || unsafe(a, NULL))
		return copyObject(node);
	cost_qual_eval_node(&cost, a, NULL);
	if (cost.per_tuple <= 4 * cpu_operator_cost) return copyObject(node);
	predicate = copyObject(b);
	for (int i = 0; i < 2; i++)
	{
		CaseTestExpr *test = makeNode(CaseTestExpr);
		OpExpr *op = list_nth(predicate->args, i);
		test->typeId = FLOAT8OID; test->typeMod = -1; test->collation = InvalidOid;
		lfirst(list_nth_cell(op->args, positions[i])) = test;
	}
	c = makeNode(CaseExpr); c->casetype = BOOLOID; c->location = -1;
	c->arg = (Expr *) copyObject(a);
	for (int i = 0; i < 2; i++)
	{
		CaseWhen *w = makeNode(CaseWhen);
		BooleanTest *test = makeNode(BooleanTest);
		test->arg = (Expr *) copyObject(predicate); test->booltesttype = i ? IS_FALSE : IS_TRUE;
		test->location = -1; w->expr = (Expr *) test;
		w->result = (Expr *) makeBoolConst(!i, false); w->location = -1;
		c->args = lappend(c->args, w);
	}
	c->defresult = (Expr *) makeNullConst(BOOLOID, -1, InvalidOid);
	return (Node *) c;
}

static bool
unindexed_heap(Query *q)
{
	RangeTblEntry *r;
	HeapTuple tuple;
	Form_pg_class rel;
	bool eligible;
	if (list_length(q->rtable) != 1 || !q->jointree ||
		list_length(q->jointree->fromlist) != 1 ||
		!IsA(linitial(q->jointree->fromlist), RangeTblRef)) return false;
	r = linitial_node(RangeTblEntry, q->rtable);
	if (r->rtekind != RTE_RELATION) return false;
	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(r->relid));
	if (!HeapTupleIsValid(tuple)) return false;
	rel = (Form_pg_class) GETSTRUCT(tuple);
	/* CASE would hide expression-index quals, FDW pushdown and inherited
	 * child indexes. Keep those optimizations visible to the native planner. */
	eligible = rel->relkind == RELKIND_RELATION && rel->relam == HEAP_TABLE_AM_OID &&
		!rel->relhasindex && !rel->relhassubclass;
	ReleaseSysCache(tuple);
	return eligible;
}

static bool
share_query(Node *node, void *context)
{
	if (!node) return false;
	if (IsA(node, Query))
	{
		Query *q = (Query *) node;
		if (q->commandType == CMD_SELECT && !q->hasRowSecurity && unindexed_heap(q))
			q->jointree->quals = share_qual(q->jointree->quals, NULL);
		return query_tree_walker(q, share_query, context, 0);
	}
	return expression_tree_walker(node, share_query, context);
}

void vexec_share_filter_expressions(Query *query)
{
	if (vexec_enable_shared_exprs && !needs_fmgr_hook)
		share_query((Node *) query, NULL);
}
