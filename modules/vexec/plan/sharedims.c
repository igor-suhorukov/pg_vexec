/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Distribute only the selective dimension join into UNION ALL arms. The
 * remaining identical dimensions and the exact numeric sum run once. */
#include "postgres.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/typcache.h"
#include "plan/plan.h"
#include "plan/shape.h"

#define MAX_STAR_RELS 12

typedef struct StarArm
{
	Query	   *q;
	int			n,
				fact,
				local;
	Var		   *key,
			   *price;
	Var		   *fk[MAX_STAR_RELS],
			   *dk[MAX_STAR_RELS];
	OpExpr	   *edge[MAX_STAR_RELS];
	List	   *filters[MAX_STAR_RELS];
	int			columns[MAX_STAR_RELS];
} StarArm;

static bool
sum_var(Node *n, Var **value)
{
	Aggref	   *a = (Aggref *) n;

	return IsA(n, Aggref) && a->aggfnoid == F_SUM_NUMERIC && !a->aggfilter &&
		!a->aggdistinct && !a->aggorder && !a->agglevelsup && list_length(a->args) == 1 &&
		(*value = shape_var((Node *) linitial_node(TargetEntry, a->args)->expr)) != NULL;
}

static bool
direct_from(Query *q, int n)
{
	ListCell   *lc;

	if (list_length(q->jointree->fromlist) != n)
		return false;
	foreach(lc, q->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef) ||
			lfirst_node(RangeTblRef, lc)->rtindex != foreach_current_index(lc) + 1)
		return false;
	return true;
}

static bool
plain_select(Query *q)
{
	return shape_plain(q) && !q->windowClause && !q->havingQual && !q->sortClause &&
		!q->limitCount && !q->limitOffset && !q->distinctClause && !q->cteList;
}

/* Identify the dimension supplying a single-column membership filter. */
static Var *
membership_column(SubLink *s)
{
	Query	   *q = castNode(Query, s->subselect);
	OpExpr	   *eq = (OpExpr *) s->testexpr;
	Node	   *qual;
	Var		   *v;

	if (s->subLinkType != ANY_SUBLINK || !plain_select(q) || q->hasSubLinks || q->hasAggs ||
		q->setOperations || !shape_base_inputs(q) || list_length(q->rtable) != 1 ||
		list_length(q->targetList) != 1 || !direct_from(q, 1) ||
		!shape_var((Node *) linitial_node(TargetEntry, q->targetList)->expr) ||
		contain_vars_of_level((Node *) q, 1) || !IsA(eq, OpExpr) || list_length(eq->args) != 2)
		return NULL;
	v = shape_key_var(linitial(eq->args));
	if (!v || !shape_key_equality(eq, v) || !IsA(strip_implicit_coercions(lsecond(eq->args)), Param))
		return NULL;
	qual = q->jointree->quals;
	if (qual && IsA(qual, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *sa = (ScalarArrayOpExpr *) qual;
		Node	   *list;
		Var		   *col;

		if (!sa->useOr || list_length(sa->args) != 2 ||
			!(col = shape_var(strip_implicit_coercions(linitial(sa->args)))) ||
			sa->opno != lookup_type_cache(col->vartype, TYPECACHE_EQ_OPR)->eq_opr)
			return NULL;
		list = lsecond(sa->args);
		if (IsA(list, ArrayCoerceExpr))
		{
			ArrayCoerceExpr *cast = (ArrayCoerceExpr *) list;

			if (exprType((Node *) cast->arg) != VARCHARARRAYOID || cast->resulttype != TEXTARRAYOID ||
				!IsA(cast->elemexpr, RelabelType) ||
				!IsA(((RelabelType *) cast->elemexpr)->arg, CaseTestExpr))
				return NULL;
			list = (Node *) cast->arg;
		}
		if (!IsA(list, Const))
		{
			ListCell   *lc;

			if (!IsA(list, ArrayExpr))
				return NULL;
			foreach(lc, ((ArrayExpr *) list)->elements)
				if (!IsA(strip_implicit_coercions(lfirst(lc)), Const))
				return NULL;
		}
	}
	else if (vexec_unsafe_merge_predicate(qual, NULL))
		return NULL;
	return v;
}

static bool
star_arm(StarArm *a, Query *q)
{
	ListCell   *lc;
	Var		   *project;
	RangeTblEntry *g;
	Bitmapset  *restricted[MAX_STAR_RELS] = {0};
	int			selected = 1;

	if (!plain_select(q) || q->setOperations || !q->hasGroupRTE || !shape_base_inputs(q) ||
		list_length(q->targetList) != 2 || list_length(q->groupClause) != 1 ||
		list_length(q->rtable) > MAX_STAR_RELS || !direct_from(q, list_length(q->rtable) - 1) ||
		contain_vars_of_level((Node *) q, 1) || contain_volatile_functions((Node *) q))
		return false;
	a->q = q;
	a->n = list_length(q->rtable) - 1;
	g = llast_node(RangeTblEntry, q->rtable);
	project = shape_var((Node *) linitial_node(TargetEntry, q->targetList)->expr);
	if (g->rtekind != RTE_GROUP || !project || project->varno != a->n + 1 ||
		!shape_type((Node *) project) || list_length(g->groupexprs) != 1 ||
		!(a->key = shape_var(linitial(g->groupexprs))) ||
		!sum_var((Node *) lsecond_node(TargetEntry, q->targetList)->expr, &a->price))
		return false;
	a->fact = a->price->varno;
	if (a->key->varno == a->fact)
		return false;
	foreach(lc, make_ands_implicit((Expr *) q->jointree->quals))
	{
		Node	   *term = lfirst(lc);
		Var		   *dim = NULL;

		if (IsA(term, SubLink))
			dim = membership_column((SubLink *) term);
		else if (IsA(term, OpExpr) && !vexec_unsafe_merge_predicate(term, NULL))
		{
			OpExpr	   *op = (OpExpr *) term;
			Var		   *l = shape_var(linitial(op->args)),
					   *r = shape_var(lsecond(op->args));

			if (l && r)
			{
				Var		   *fk = l->varno == a->fact ? l : r,
						   *dk = fk == l ? r : l;
				int			d = dk->varno;

				if (fk->varno != a->fact || d == a->fact || a->edge[d] ||
					!shape_key_equality(op, fk) || fk->vartype != dk->vartype || !shape_type((Node *) fk))
					return false;
				a->edge[d] = op;
				a->fk[d] = fk;
				a->dk[d] = dk;
				continue;
			}
			dim = l ? l : r;
			if (dim && shape_integer_equality(op, dim, lsecond(op->args)))
				restricted[dim->varno] = bms_add_member(restricted[dim->varno], dim->varattno);
		}
		if (!dim || dim->varno == a->fact)
			return false;
		a->filters[dim->varno] = lappend(a->filters[dim->varno], term);
	}
	for (int d = 1; d <= a->n; d++)
	{
		int			score = bms_num_members(restricted[d]);

		if (d != a->fact && !a->edge[d])
			return false;

		/*
		 * Two independently constrained integer columns identify the local
		 * dimension; a tie leaves the original join order to the planner.
		 */
		if (d != a->key->varno && score >= 2 && score >= selected)
		{
			a->local = score == selected ? 0 : d;
			selected = score;
		}
	}
	return a->local && a->n >= 3;
}

static bool
same_dimensions(StarArm *a, StarArm *b)
{
	if (a->n != b->n || a->fact != b->fact || a->local != b->local || !equal(a->key, b->key))
		return false;
	for (int d = 1; d <= a->n; d++)
	{
		RangeTblEntry *ar,
				   *br;

		if (d == a->fact)
			continue;
		ar = rt_fetch(d, a->q->rtable);
		br = rt_fetch(d, b->q->rtable);
		if (!equal(ar, br) || !equal(getRTEPermissionInfo(a->q->rteperminfos, ar),
									 getRTEPermissionInfo(b->q->rteperminfos, br)) ||
			!equal(a->filters[d], b->filters[d]) || !equal(a->dk[d], b->dk[d]) ||
			a->edge[d]->opno != b->edge[d]->opno || a->edge[d]->inputcollid != b->edge[d]->inputcollid)
			return false;
	}
	return true;
}

static Query *
filtered_rows(StarArm *a)
{
	Query	   *q = shape_rows(a->q);
	List	   *quals = list_copy(a->filters[a->local]);

	q->jointree = makeFromExpr(list_make2(shape_ref(a->fact), shape_ref(a->local)),
							   (Node *) make_ands_explicit(lappend(quals, a->edge[a->local])));
	for (int d = 1; d <= a->n; d++)
		if (d != a->fact && d != a->local)
		{
			shape_column(q, (Expr *) a->fk[d]);
			a->columns[d] = list_length(q->targetList);
		}
	shape_column(q, (Expr *) a->price);
	q->hasSubLinks = checkExprHasSubLink((Node *) q->jointree);
	return q;
}

static bool
union_tree(Node *n, int *leaf)
{
	if (IsA(n, RangeTblRef))
		return ((RangeTblRef *) n)->rtindex == ++*leaf;
	if (IsA(n, SetOperationStmt))
	{
		SetOperationStmt *s = (SetOperationStmt *) n;

		return s->op == SETOP_UNION && s->all && union_tree(s->larg, leaf) && union_tree(s->rarg, leaf);
	}
	return false;
}

void
vexec_share_dimensions(Query *q)
{
	Query	   *u,
			   *combined,
			   *joined;
	RangeTblEntry *outer;
	StarArm		first = {0};
	Var		   *k,
			   *v;
	List	   *inputs = NIL,
			   *quals = NIL,
			   *from;
	ListCell   *lc;
	StringInfoData sql;
	int			leaves = 0;

	if (list_length(q->cteList) < 2 || list_length(q->cteList) > 8 || !shape_plain(q) ||
		!q->hasGroupRTE || list_length(q->rtable) != 2 || !direct_from(q, 1) ||
		q->jointree->quals || q->setOperations || q->hasSubLinks || q->havingQual || q->windowClause ||
		list_length(q->groupClause) != 1 || list_length(q->targetList) != 2)
		return;
	outer = rt_fetch(1, q->rtable);
	if (outer->rtekind != RTE_SUBQUERY || outer->lateral || outer->security_barrier)
		return;
	k = shape_var((Node *) linitial_node(TargetEntry, q->targetList)->expr);
	if (!k || k->varno != 2 || k->varattno != 1 ||
		!(k = shape_var(linitial(rt_fetch(2, q->rtable)->groupexprs))) || k->varno != 1 || k->varattno != 1 ||
		!sum_var((Node *) lsecond_node(TargetEntry, q->targetList)->expr, &v) || v->varno != 1 || v->varattno != 2)
		return;
	u = outer->subquery;
	if (!plain_select(u) || !u->setOperations || !union_tree(u->setOperations, &leaves) ||
		leaves != list_length(q->cteList) || leaves != list_length(u->rtable))
		return;
	initStringInfo(&sql);
	foreach(lc, u->rtable)
	{
		RangeTblEntry *r = lfirst(lc);
		Query	   *leaf,
				   *rows;
		CommonTableExpr *c;
		StarArm		arm = {0};
		ListCell   *tc;

		if (r->rtekind != RTE_SUBQUERY || r->security_barrier)
			return;
		leaf = r->subquery;
		if (!plain_select(leaf) || leaf->hasAggs || leaf->setOperations || leaf->jointree->quals ||
			list_length(leaf->rtable) != 1 || !direct_from(leaf, 1) || list_length(leaf->targetList) != 2)
			return;
		foreach(tc, leaf->targetList)
		{
			TargetEntry *t = lfirst(tc);
			Var		   *col = shape_var((Node *) t->expr);

			if (t->resjunk || !col || col->varno != 1 || col->varattno != t->resno)
				return;
		}
		c = shape_cte(q, rt_fetch(1, leaf->rtable), 2);
		if (!c || c->cterefcount != 1 || !star_arm(&arm, (Query *) c->ctequery) ||
			(inputs && !same_dimensions(&first, &arm)))
			return;
		rows = filtered_rows(&arm);
		if (!inputs)
			first = arm;
		else
			appendStringInfoString(&sql, " UNION ALL ");
		appendStringInfoString(&sql, "SELECT * FROM ");
		shape_placeholder(&sql, rows);
		appendStringInfoString(&sql, " branch");
		inputs = lappend(inputs, rows);
	}
	if (vexec_missing_execute((Node *) q, NULL))
		return;
	combined = shape_parse(&sql);
	if (!combined)
		return;
	foreach(lc, inputs)
	{
		Query	   *branch = rt_fetch(foreach_current_index(lc) + 1, combined->rtable)->subquery;

		rt_fetch(1, branch->rtable)->subquery = lfirst(lc);
	}
	joined = shape_rows(first.q);
	lfirst(list_nth_cell(joined->rtable, first.fact - 1)) = shape_subquery(combined, "__vexec_sales_stream");
	from = list_make1(shape_ref(first.fact));
	for (int d = 1; d <= first.n; d++)
	{
		OpExpr	   *edge;
		Var		   *fk;

		if (d == first.fact || d == first.local)
			continue;
		from = lappend(from, shape_ref(d));
		edge = copyObject(first.edge[d]);
		fk = linitial_node(Var, edge->args)->varno == first.fact ? linitial(edge->args) : lsecond(edge->args);
		fk->varattno = fk->varattnosyn = first.columns[d];
		quals = list_concat(quals, list_copy(first.filters[d]));
		quals = lappend(quals, edge);
	}
	joined->jointree = makeFromExpr(from, (Node *) make_ands_explicit(quals));
	joined->hasSubLinks = checkExprHasSubLink((Node *) joined->jointree);
	shape_column(joined, (Expr *) first.key);
	shape_column(joined, (Expr *) makeVar(first.fact, list_length(combined->targetList), NUMERICOID, -1, InvalidOid, 0));
	outer->subquery = joined;
	q->cteList = NIL;
}
