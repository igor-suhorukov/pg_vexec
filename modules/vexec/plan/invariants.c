/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Cache row-independent STABLE expressions in lazy, execution-local InitPlans. */
#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "catalog/pg_language_d.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

#include "plan/plan.h"

typedef struct InvariantContext
{
	bool changed;
} InvariantContext;

/* Only explicit scalar calls: in particular, no outer Vars, executor Params,
 * subqueries, coercion checks or omitted/volatile default arguments. Purely
 * IMMUTABLE trees are left to PostgreSQL's constant folder. */
static bool
invariant_walker(Node *node, bool *stable)
{
	Oid funcid;
	List *args;

	if (node == NULL)
		return false;
	switch (nodeTag(node))
	{
		case T_Const:
			return false;
		case T_Param:
			return ((Param *) node)->paramkind != PARAM_EXTERN;
		case T_List:
		case T_RelabelType:
		case T_CollateExpr:
			return expression_tree_walker(node, invariant_walker, stable);
		case T_FuncExpr:
			if (((FuncExpr *) node)->funcretset)
				return true;
			funcid = ((FuncExpr *) node)->funcid;
			args = ((FuncExpr *) node)->args;
			break;
		case T_OpExpr:
			if (((OpExpr *) node)->opretset)
				return true;
			funcid = get_opcode(((OpExpr *) node)->opno);
			args = ((OpExpr *) node)->args;
			break;
		default:
			return true;
	}
	if (!OidIsValid(funcid) || get_func_nargs(funcid) != list_length(args) ||
		func_volatile(funcid) == PROVOLATILE_VOLATILE)
		return true;
	if (func_volatile(funcid) == PROVOLATILE_STABLE)
		*stable = true;
	return expression_tree_walker(node, invariant_walker, stable);
}

/* A volatile call elsewhere can change session state read by a STABLE call.
 * Defaults are not expanded at this hook, so leave such queries alone too. */
static bool
unsafe_context(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, FuncExpr))
	{
		FuncExpr *f = (FuncExpr *) node;

		if (f->funcretset || get_func_nargs(f->funcid) != list_length(f->args))
			return true;
	}
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, unsafe_context, context, 0);
	return expression_tree_walker(node, unsafe_context, context);
}

static Node *
lift_invariant(Node *node, InvariantContext *context)
{
	bool stable = false;

	if (node == NULL)
		return NULL;
	/* Existing query boundaries have their own parameter and security scope. */
	if (IsA(node, Query) || IsA(node, SubLink))
		return copyObject(node);
	if ((IsA(node, FuncExpr) || IsA(node, OpExpr)) &&
		!invariant_walker(node, &stable) && stable &&
		get_typtype(exprType(node)) != TYPTYPE_PSEUDO)
	{
		Query *query = makeNode(Query);
		SubLink *link = makeNode(SubLink);

		query->commandType = CMD_SELECT;
		query->querySource = QSRC_ORIGINAL;
		query->canSetTag = true;
		query->targetList = list_make1(makeTargetEntry((Expr *) copyObject(node),
												 1, pstrdup("invariant"), false));
		query->jointree = makeFromExpr(NIL, NULL);
		link->subLinkType = EXPR_SUBLINK;
		link->subselect = (Node *) query;
		link->location = -1;
		context->changed = true;
		return (Node *) link;
	}
	return expression_tree_mutator(node, lift_invariant, context);
}

/* Replacing a costly operand by a Param changes the cost of its qual. With
 * several quals core can then reorder a raising call ahead of its guard.
 * Restrict filter lifting to one binary C/internal operator, one plain base
 * column and one wholly invariant operand. Unlike a SQL operator, this cannot
 * inline into several competing quals. Targets retain their evaluation sites. */
static void
lift_filter(Query *query, InvariantContext *context)
{
	FromExpr *from = query->jointree;
	RangeTblRef *ref;
	OpExpr *op;
	HeapTuple tuple;
	bool plain;
	ListCell *lc;

	if (from->quals == NULL || list_length(from->fromlist) != 1 || !IsA(linitial(from->fromlist), RangeTblRef) ||
		!IsA(from->quals, OpExpr))
		return;
	ref = linitial_node(RangeTblRef, from->fromlist);
	if (rt_fetch(ref->rtindex, query->rtable)->rtekind != RTE_RELATION)
		return;
	op = (OpExpr *) from->quals;
	if (op->opretset || list_length(op->args) != 2)
		return;
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(get_opcode(op->opno)));
	if (!HeapTupleIsValid(tuple))
		return;
	plain = ((Form_pg_proc) GETSTRUCT(tuple))->prolang == ClanguageId ||
		((Form_pg_proc) GETSTRUCT(tuple))->prolang == INTERNALlanguageId;
	ReleaseSysCache(tuple);
	if (!plain)
		return;
	foreach(lc, op->args)
	{
		Node *column = lfirst(lc);
		Node *operand = lc == list_head(op->args) ? lsecond(op->args) : linitial(op->args);
		bool stable = false;

		while (IsA(column, RelabelType) || IsA(column, CollateExpr))
			column = IsA(column, RelabelType) ? (Node *) ((RelabelType *) column)->arg :
				(Node *) ((CollateExpr *) column)->arg;
		if (IsA(column, Var) && ((Var *) column)->varno == ref->rtindex &&
			((Var *) column)->varlevelsup == 0 &&
			!invariant_walker(operand, &stable) && stable)
		{
			op->args = lc == list_head(op->args) ?
				list_make2(lfirst(lc), lift_invariant(operand, context)) :
				list_make2(lift_invariant(operand, context), lfirst(lc));
			return;
		}
	}
}

void
vexec_hoist_invariants(Query *query)
{
	InvariantContext context = {false};
	ListCell *lc;

	if (query->commandType != CMD_SELECT || query->hasModifyingCTE ||
		query->hasRowSecurity || query->hasTargetSRFs || query->rowMarks ||
		query->jointree == NULL || query->jointree->fromlist == NIL ||
		contain_volatile_functions((Node *) query) ||
		unsafe_context((Node *) query, NULL))
		return;
	foreach(lc, query->rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);

		if (rte->security_barrier || rte->securityQuals)
			return;
	}

	/* Keep the original evaluation sites. A scalar subquery becomes a lazy
	 * PARAM_EXEC, shared by the vector program and its row fallback. Evaluating
	 * at node startup, or caching only in the vector evaluator, would either
	 * raise on unvisited rows or repeat the work when a qual falls back. Core
	 * owns the result Datum and resets it for each prepared-plan execution. */
	query->targetList = (List *) lift_invariant((Node *) query->targetList, &context);
	lift_filter(query, &context);
	if (context.changed)
		query->hasSubLinks = true;
}
