/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Group canonical integer text by its integer, formatting only the groups.
 * The parser's RTE_GROUP lets output/HAVING references retain the original
 * cast while a new junk TLE gives GROUP BY its integer equality and order. */
#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/pg_collation_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/tlist.h"
#include "utils/acl.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/typcache.h"

#include "vexec.h"
#include "expr/kernel.h"
#include "plan/plan.h"

typedef struct GroupCast
{
	CoerceViaIO *cast;
	Oid			type;
	TypeCacheEntry *cache;
	Index		ref;
} GroupCast;

typedef struct GroupCasts
{
	Index		rti;
	int			nkeys;
	GroupCast  *keys;
} GroupCasts;

static bool
permitted(Oid function)
{
	return OidIsValid(function) && vexec_kernel_permitted(function) &&
		object_aclcheck(ProcedureRelationId, function, GetUserId(), ACL_EXECUTE) == ACLCHECK_OK;
}

static bool
grouping_function(Node *node, void *unused)
{
	if (!node)
		return false;
	if (IsA(node, GroupingFunc))
		return true;
	return expression_tree_walker(node, grouping_function, unused);
}

static Node *
format_group_var(Node *node, GroupCasts *s)
{
	if (!node)
		return NULL;
	if (IsA(node, Var))
	{
		Var *v = (Var *) node;

		if (v->varlevelsup == 0 && v->varno == s->rti && v->varattno > 0 &&
			v->varattno <= s->nkeys && v->vartype == TEXTOID)
		{
			GroupCast *key = &s->keys[v->varattno - 1];

			if (key->cast)
			{
				CoerceViaIO *cast = copyObject(key->cast);
				Var *integer = copyObject(v);

				integer->vartype = key->type;
				integer->vartypmod = -1;
				integer->varcollid = InvalidOid;
				cast->arg = (Expr *) integer;
				cast->resultcollid = v->varcollid;
				return (Node *) cast;
			}
		}
		return copyObject(node);
	}
	return expression_tree_mutator(node, format_group_var, s);
}

static void
defer_group_casts(Query *q)
{
	RangeTblEntry *group = NULL;
	GroupCasts s = {0};
	List *clauses = NIL;
	Index maxref = 0;
	int ncandidates = 0;
	ListCell *lc;

	if (q->commandType != CMD_SELECT || !q->hasGroupRTE || !q->groupClause ||
		q->groupingSets || q->hasSubLinks || q->hasRowSecurity || q->hasModifyingCTE ||
		q->hasRecursive || q->setOperations || q->cteList || q->rowMarks)
		return;
	foreach(lc, q->rtable)
	{
		RangeTblEntry *rte = lfirst(lc);

		if (rte->rtekind == RTE_GROUP)
		{
			group = rte;
			s.rti = foreach_current_index(lc) + 1;
		}
		else if (rte->rtekind != RTE_RELATION && rte->rtekind != RTE_JOIN)
			return;
	}
	if (!group || list_length(group->groupexprs) != list_length(q->groupClause) ||
		list_length(q->targetList) + list_length(q->groupClause) > MaxTupleAttributeNumber)
		return;
	s.nkeys = list_length(group->groupexprs);
	s.keys = palloc0_array(GroupCast, s.nkeys);
	foreach(lc, group->groupexprs)
	{
		Node *expr = lfirst(lc);
		GroupCast *key = &s.keys[foreach_current_index(lc)];
		Oid output, input, ioparam;
		bool varlena;
		SortGroupClause *clause = list_nth(q->groupClause, foreach_current_index(lc));
		TargetEntry *target = get_sortgroupclause_tle(clause, q->targetList);

		/* Keep the IO call in a visible output for executor initialization,
		 * including cached plans whose function privileges later change. */
		if (!target || target->resjunk || exprType(expr) != TEXTOID ||
			vexec_collation_class(exprCollation(expr)) != C_COLLATION_OID ||
			get_opcode(clause->eqop) != F_TEXTEQ)
			continue;
		while (IsA(expr, CollateExpr))
			expr = (Node *) ((CollateExpr *) expr)->arg;
		if (!IsA(expr, CoerceViaIO))
			continue;
		key->type = exprType((Node *) ((CoerceViaIO *) expr)->arg);
		if (key->type != INT2OID && key->type != INT4OID && key->type != INT8OID)
			continue;
		getTypeOutputInfo(key->type, &output, &varlena);
		getTypeInputInfo(TEXTOID, &input, &ioparam);
		if (output != (key->type == INT2OID ? F_INT2OUT : key->type == INT4OID ? F_INT4OUT : F_INT8OUT) ||
			input != F_TEXTIN || !permitted(output) || !permitted(input) || !permitted(F_TEXTEQ))
			continue;
		key->cache = lookup_type_cache(key->type,
			TYPECACHE_EQ_OPR | TYPECACHE_LT_OPR | TYPECACHE_HASH_PROC | TYPECACHE_CMP_PROC);
		if (!permitted(get_opcode(key->cache->eq_opr)) ||
			!permitted(get_opcode(key->cache->lt_opr)) ||
			!permitted(key->cache->hash_proc) || !permitted(key->cache->cmp_proc))
			continue;
		key->cast = (CoerceViaIO *) expr;
		ncandidates++;
	}
	if (!ncandidates || contain_volatile_functions((Node *) q) ||
		vexec_missing_execute((Node *) q, NULL) ||
		grouping_function((Node *) q->targetList, NULL) || grouping_function(q->havingQual, NULL))
		return;
	foreach(lc, q->targetList)
		maxref = Max(maxref, lfirst_node(TargetEntry, lc)->ressortgroupref);
	if (maxref > PG_UINT32_MAX - ncandidates)
		return;

	/* Do not alter an original TLE's sortgroupref: ORDER BY/DISTINCT/window
	 * clauses may share it and must continue comparing the text result. */
	q->targetList = (List *) format_group_var((Node *) q->targetList, &s);
	q->havingQual = format_group_var(q->havingQual, &s);
	foreach(lc, q->groupClause)
	{
		int i = foreach_current_index(lc);
		GroupCast *key = &s.keys[i];
		SortGroupClause *clause = copyObject(lfirst(lc));

		if (key->cast)
		{
			Var *v = makeVar(s.rti, i + 1, key->type, -1, InvalidOid, 0);
			TargetEntry *tle = makeTargetEntry((Expr *) v, list_length(q->targetList) + 1, NULL, true);

			key->ref = ++maxref;
			tle->ressortgroupref = key->ref;
			q->targetList = lappend(q->targetList, tle);
			clause->tleSortGroupRef = key->ref;
			clause->eqop = key->cache->eq_opr;
			clause->sortop = key->cache->lt_opr;
			clause->hashable = true;
			lfirst(list_nth_cell(group->groupexprs, i)) = copyObject(key->cast->arg);
		}
		clauses = lappend(clauses, clause);
	}
	q->groupClause = clauses;
}

void
vexec_defer_group_casts(Query *query)
{
	/* An outer query can prune a subquery's formatted output. Start with
	 * the top-level projection, whose original IO calls remain in the plan. */
	if (vexec_enable_agg)
		defer_group_casts(query);
}
