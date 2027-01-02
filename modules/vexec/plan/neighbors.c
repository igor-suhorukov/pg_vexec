/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* A grouped producer has one row per partition and ordering tuple. Its
 * consecutive ranks are therefore adjacent rows, even across calendar gaps. */
#include "postgres.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/typcache.h"
#include "plan/plan.h"
#include "plan/shape.h"

typedef struct Neighbors
{
	int			rank,
				center,
				prev,
				next;
	Bitmapset  *partition;
	StringInfoData window;
} Neighbors;

static bool
rank_order(Query *q, Neighbors *s)
{
	WindowFunc *rank = NULL;
	WindowClause *w = NULL;
	ListCell   *lc;
	Bitmapset  *covered = NULL;

	if (!shape_plain(q) || !q->hasGroupRTE || !q->hasWindowFuncs || !shape_base_inputs(q) ||
		q->cteList || q->setOperations || q->hasSubLinks || q->distinctClause ||
		q->limitCount || q->limitOffset || contain_volatile_functions((Node *) q) ||
		contain_vars_of_level((Node *) q, 1))
		return false;
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst(lc);

		if (t->resjunk || !shape_type((Node *) t->expr))
			return false;
		if (IsA(t->expr, WindowFunc) && ((WindowFunc *) t->expr)->winfnoid == F_RANK_)
		{
			if (rank)
				return false;
			rank = (WindowFunc *) t->expr;
			s->rank = t->resno;
		}
	}
	if (!rank)
		return false;
	foreach(lc, q->windowClause)
		if (lfirst_node(WindowClause, lc)->winref == rank->winref)
		w = lfirst(lc);
	if (!w || !w->orderClause || !w->partitionClause)
		return false;

	initStringInfo(&s->window);
	for (int order = 0; order < 2; order++)
	{
		List	   *keys = order ? w->orderClause : w->partitionClause;

		appendStringInfoString(&s->window, order ? " ORDER BY " : "PARTITION BY ");
		foreach(lc, keys)
		{
			SortGroupClause *sg = lfirst(lc);
			TargetEntry *t = get_sortgroupclause_tle(sg, q->targetList);
			TypeCacheEntry *typ = lookup_type_cache(exprType((Node *) t->expr),
													TYPECACHE_EQ_OPR | TYPECACHE_LT_OPR | TYPECACHE_GT_OPR);
			SortGroupClause *group = get_sortgroupref_clause_noerr(sg->tleSortGroupRef, q->groupClause);

			if (!group || group->eqop != sg->eqop || sg->eqop != typ->eq_opr ||
				!shape_var((Node *) t->expr))
				return false;
			covered = bms_add_member(covered, sg->tleSortGroupRef);
			appendStringInfo(&s->window, "%sc%d", lc == list_head(keys) ? "" : ",", t->resno);
			if (order)
			{
				if (sg->sortop != typ->lt_opr && sg->sortop != typ->gt_opr)
					return false;
				appendStringInfo(&s->window, " %s NULLS %s", sg->sortop == typ->lt_opr ? "ASC" : "DESC",
								 sg->nulls_first ? "FIRST" : "LAST");
			}
			else
				s->partition = bms_add_member(s->partition, t->resno);
		}
	}
	return bms_num_members(covered) == list_length(q->groupClause);
}

static bool
offset_match(OpExpr *eq, Neighbors *s)
{
	Var		   *v,
			   *neighbor;
	Const	   *one;
	OpExpr	   *offset;
	Node	   *l = linitial(eq->args),
			   *r = lsecond(eq->args);
	int		   *side;
	Oid			fn;

	if (get_opcode(eq->opno) != F_INT8EQ)
		return false;
	v = shape_var(IsA(l, Var) ? l : r);
	offset = (OpExpr *) (IsA(l, Var) ? r : l);
	if (!v || v->varattno != s->rank || !IsA(offset, OpExpr) || list_length(offset->args) != 2)
		return false;
	fn = get_opcode(offset->opno);
	if (fn != F_INT84PL && fn != F_INT84MI && fn != F_INT8PL && fn != F_INT8MI)
		return false;
	neighbor = shape_var(linitial(offset->args));
	one = lsecond(offset->args);
	if (!neighbor || neighbor->varattno != s->rank || neighbor->varno == v->varno ||
		!IsA(one, Const) || one->constisnull ||
		!((one->consttype == INT4OID && DatumGetInt32(one->constvalue) == 1) ||
		  (one->consttype == INT8OID && DatumGetInt64(one->constvalue) == 1)))
		return false;
	side = (fn == F_INT84PL || fn == F_INT8PL) ? &s->prev : &s->next;
	if (*side || (s->center && s->center != v->varno))
		return false;
	s->center = v->varno;
	*side = neighbor->varno;
	return true;
}

static bool
neighbor_quals(Node *quals, Neighbors *s)
{
	List	   *terms = make_ands_implicit((Expr *) quals);
	List	   *pairs = NIL;
	Bitmapset  *prev = NULL,
			   *next = NULL;
	ListCell   *lc;

	foreach(lc, terms)
	{
		OpExpr	   *op = lfirst(lc);

		if (!IsA(op, OpExpr) || list_length(op->args) != 2)
			return false;
		if (!offset_match(op, s))
			pairs = lappend(pairs, op);
	}
	if (!s->center || !s->prev || !s->next || s->prev == s->next)
		return false;
	foreach(lc, pairs)
	{
		OpExpr	   *op = lfirst(lc);
		Var		   *a = shape_key_var(linitial(op->args)),
				   *b = shape_key_var(lsecond(op->args));
		int			other;

		if (!a || !b || a->varattno != b->varattno || !shape_key_equality(op, a) ||
			!bms_is_member(a->varattno, s->partition))
			return false;
		other = a->varno == s->center ? b->varno : b->varno == s->center ? a->varno : 0;
		if (other == s->prev)
			prev = bms_add_member(prev, a->varattno);
		else if (other == s->next)
			next = bms_add_member(next, a->varattno);
		else
			return false;
	}
	return bms_equal(s->partition, prev) && bms_equal(s->partition, next);
}

static bool
fold_neighbors(Query *root, Query *q, int levels)
{
	Neighbors	s = {0};
	CommonTableExpr *src = NULL;
	Query	   *producer,
			   *wrapped,
			   *window;
	StringInfoData sql;
	ListCell   *lc;
	int			key = -1;

	if (!shape_plain(q) || q->hasSubLinks || q->hasAggs || q->windowClause || q->setOperations ||
		q->groupClause || q->havingQual || q->rteperminfos || list_length(q->rtable) != 3 ||
		list_length(q->jointree->fromlist) != 3 || list_length(q->targetList) > MaxTupleAttributeNumber - 2)
		return false;
	foreach(lc, q->jointree->fromlist)
	{
		int			i = foreach_current_index(lc) + 1;
		CommonTableExpr *c = shape_cte(root, rt_fetch(i, q->rtable), levels);

		if (!c || c->cterefcount != 3 || (src && src != c) ||
			!IsA(lfirst(lc), RangeTblRef) || lfirst_node(RangeTblRef, lc)->rtindex != i)
			return false;
		src = c;
	}
	producer = castNode(Query, src->ctequery);
	if (!rank_order(producer, &s) || !neighbor_quals(q->jointree->quals, &s) ||
		vexec_missing_execute((Node *) producer, NULL) || vexec_missing_execute((Node *) q, NULL))
		return false;
	initStringInfo(&sql);
	appendStringInfoString(&sql, "SELECT * FROM (SELECT ");
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst(lc);
		Var		   *v = shape_var((Node *) t->expr);

		if (!v || v->varno > 3 || v->varattno > list_length(producer->targetList))
			return false;
		if (lc != list_head(q->targetList))
			appendStringInfoChar(&sql, ',');
		if (v->varno == s.center)
			appendStringInfo(&sql, "c%d", v->varattno);
		else
			appendStringInfo(&sql, "pg_catalog.%s(c%d) OVER w", v->varno == s.prev ? "lag" : "lead", v->varattno);
		appendStringInfo(&sql, " AS v%d", t->resno);
	}
	appendStringInfoString(&sql, ",pg_catalog.lag(1) OVER w AS before,pg_catalog.lead(1) OVER w AS after FROM ");
	shape_placeholder(&sql, producer);
	appendStringInfoString(&sql, " src WHERE ");
	while ((key = bms_next_member(s.partition, key)) >= 0)
		appendStringInfo(&sql, "%sc%d IS NOT NULL", key == bms_next_member(s.partition, -1) ? "" : " AND ", key);
	appendStringInfo(&sql, " WINDOW w AS (%s)) neighbors WHERE before IS NOT NULL AND after IS NOT NULL", s.window.data);
	wrapped = shape_parse(&sql);
	if (!wrapped)
		return false;
	window = rt_fetch(1, wrapped->rtable)->subquery;
	rt_fetch(1, window->rtable)->subquery = producer;
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst(lc);

		t->expr = (Expr *) makeVar(1, t->resno, exprType((Node *) t->expr),
								   exprTypmod((Node *) t->expr), exprCollation((Node *) t->expr), 0);
	}
	q->jointree = makeFromExpr(list_make1(shape_ref(1)), NULL);
	q->rtable = list_make1(shape_subquery(wrapped, "__vexec_neighbors"));
	root->cteList = list_delete_ptr(root->cteList, src);
	return true;
}

void
vexec_adjacent_ranks(Query *q)
{
	ListCell   *lc;

	if (!q->cteList || !shape_plain(q))
		return;
	if (fold_neighbors(q, q, 0))
		return;
	foreach(lc, q->cteList)
	{
		CommonTableExpr *c = lfirst(lc);

		if (IsA(c->ctequery, Query) && !c->cterecursive && fold_neighbors(q, (Query *) c->ctequery, 1))
			return;
	}
}
