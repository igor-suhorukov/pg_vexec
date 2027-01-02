/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Counts of left-only, right-only and common keys consume no payload from
 * a full join. Distinct keys in each input need just two membership bits. */
#include "postgres.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/typcache.h"
#include "plan/plan.h"
#include "plan/shape.h"

static Query *
key_rows(Query *root, RangeTblEntry *r)
{
	Query	   *q,
			   *rows;
	RangeTblEntry *group;
	Bitmapset  *keys = NULL;
	ListCell   *lc;

	if (r->rtekind == RTE_SUBQUERY && !r->lateral && !r->security_barrier)
		q = r->subquery;
	else
	{
		CommonTableExpr *cte = shape_cte(root, r, 0);

		if (!cte || cte->cterefcount != 1)
			return NULL;
		q = castNode(Query, cte->ctequery);
	}
	if (!shape_plain(q) || !q->hasGroupRTE || q->hasAggs || !shape_base_inputs(q) ||
		q->hasSubLinks || q->windowClause || q->havingQual || q->sortClause || q->cteList ||
		q->setOperations || q->distinctClause || q->limitOffset || q->limitCount ||
		list_length(q->targetList) > 8 || contain_vars_of_level((Node *) q, 1) ||
		vexec_unsafe_merge_predicate(q->jointree->quals, NULL))
		return NULL;
	group = llast_node(RangeTblEntry, q->rtable);
	if (group->rtekind != RTE_GROUP)
		return NULL;
	rows = shape_rows(q);
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst(lc);
		Var		   *v = shape_var((Node *) t->expr);
		SortGroupClause *sg = get_sortgroupref_clause_noerr(t->ressortgroupref, q->groupClause);
		Node	   *raw;

		if (t->resjunk || !v || v->varno != list_length(q->rtable) || !sg ||
			(v->vartype != INT2OID && v->vartype != INT4OID && v->vartype != INT8OID) ||
			sg->eqop != lookup_type_cache(v->vartype, TYPECACHE_EQ_OPR)->eq_opr ||
			bms_is_member(v->varattno, keys))
			return NULL;
		raw = list_nth(group->groupexprs, v->varattno - 1);
		if (!shape_var(raw))
			return NULL;
		shape_column(rows, (Expr *) raw);
		keys = bms_add_member(keys, v->varattno);
	}
	return bms_num_members(keys) == list_length(q->groupClause) ? rows : NULL;
}

static bool
full_key_match(JoinExpr *join, Query *left, Query *right)
{
	Bitmapset  *matched = NULL;
	ListCell   *lc;
	int			count = list_length(left->targetList);

	if (count != list_length(right->targetList))
		return false;
	foreach(lc, make_ands_implicit((Expr *) join->quals))
	{
		OpExpr	   *op = lfirst(lc);
		Var		   *a,
				   *b;

		if (!IsA(op, OpExpr) || list_length(op->args) != 2)
			return false;
		a = shape_var(linitial(op->args));
		b = shape_var(lsecond(op->args));
		if (!a || !b || a->varno == b->varno || a->varattno != b->varattno ||
			a->varattno > count || a->vartype != b->vartype || !shape_key_equality(op, a))
			return false;
		matched = bms_add_member(matched, a->varattno);
	}
	return bms_num_members(matched) == count;
}

/* Each condition tests the same key column from both sides. A NULL value
 * of the tested column makes both sides' IS NULL tests true, regardless
 * of the mask. A NULL in a different key column can never match across sides. */
static CaseWhen *
membership_case(TargetEntry *t, int *col, int *mask)
{
	Aggref	   *a = (Aggref *) t->expr;
	CaseExpr   *c;
	CaseWhen   *when;
	Const	   *yes,
			   *no;
	List	   *terms;
	ListCell   *lc;
	int			seen = 0;

	if (!IsA(a, Aggref) || a->aggfnoid != F_SUM_INT4 || a->agglevelsup ||
		a->aggfilter || a->aggdistinct || a->aggorder || list_length(a->args) != 1)
		return NULL;
	c = (CaseExpr *) linitial_node(TargetEntry, a->args)->expr;
	if (!IsA(c, CaseExpr) || c->arg || list_length(c->args) != 1)
		return NULL;
	when = linitial_node(CaseWhen, c->args);
	yes = (Const *) when->result;
	no = (Const *) c->defresult;
	if (!IsA(yes, Const) || !IsA(no, Const) || yes->constisnull || no->constisnull ||
		yes->consttype != INT4OID || no->consttype != INT4OID ||
		DatumGetInt32(yes->constvalue) != 1 || DatumGetInt32(no->constvalue) != 0)
		return NULL;
	terms = make_ands_implicit(when->expr);
	foreach(lc, terms)
	{
		NullTest   *n = lfirst(lc);
		Var		   *v;

		if (!IsA(n, NullTest) || n->argisrow || !IsA(n->arg, Var))
			return NULL;
		v = (Var *) n->arg;
		if (v->varno < 1 || v->varno > 2 || v->varlevelsup || v->varattno <= 0 ||
			(*col && *col != v->varattno) || (seen & v->varno))
			return NULL;
		*col = v->varattno;
		seen |= v->varno;
		if (n->nulltesttype == IS_NOT_NULL)
			*mask |= v->varno;
	}
	return seen == 3 ? when : NULL;
}

/*
 * COUNT(*) needs only the length of each lateral series. For the two
 * argument int4 overload starting at one, NULL and nonpositive bounds
 * contribute zero. Keep the original table and its permission records.
 */
static void
count_series(Query *q)
{
	RangeTblEntry *r;
	RangeTblFunction *rf;
	FuncExpr   *f;
	Const	   *start;
	Var		   *stop;
	TargetEntry *t;
	Aggref	   *count;
	Query	   *replacement;
	CoalesceExpr *result;
	Aggref	   *sum;
	MinMaxExpr *length;
	StringInfoData sql;

	if (!shape_plain(q) || !q->hasAggs || q->hasSubLinks || q->groupClause ||
		q->havingQual || q->windowClause || q->setOperations || q->cteList ||
		q->jointree->quals || list_length(q->rtable) != 3 ||
		list_length(q->targetList) != 1 || list_length(q->jointree->fromlist) != 1 ||
		!shape_base_input(q, rt_fetch(1, q->rtable)))
		return;
	{
		JoinExpr   *j = linitial(q->jointree->fromlist);

		if (!IsA(j, JoinExpr) || j->jointype != JOIN_INNER || j->quals ||
			!IsA(j->larg, RangeTblRef) || ((RangeTblRef *) j->larg)->rtindex != 1 ||
			!IsA(j->rarg, RangeTblRef) || ((RangeTblRef *) j->rarg)->rtindex != 2 ||
			j->rtindex != 3)
			return;
	}
	t = linitial_node(TargetEntry, q->targetList);
	count = (Aggref *) t->expr;
	if (!IsA(count, Aggref) || count->aggfnoid != F_COUNT_ || !count->aggstar ||
		count->aggfilter || count->agglevelsup)
		return;
	r = rt_fetch(2, q->rtable);
	if (r->rtekind != RTE_FUNCTION || !r->lateral || r->securityQuals ||
		list_length(r->functions) != 1)
		return;
	rf = linitial_node(RangeTblFunction, r->functions);
	f = (FuncExpr *) rf->funcexpr;
	if (!IsA(f, FuncExpr) || f->funcid != F_GENERATE_SERIES_INT4_INT4 ||
		!IsA(linitial(f->args), Const) || !IsA(lsecond(f->args), Var))
		return;
	start = linitial_node(Const, f->args);
	stop = lsecond_node(Var, f->args);
	if (start->constisnull || DatumGetInt32(start->constvalue) != 1 ||
		stop->varno != 1 || stop->varattno <= 0 || stop->varlevelsup ||
		vexec_missing_execute((Node *) q, NULL))
		return;

	initStringInfo(&sql);
	appendStringInfoString(&sql, "SELECT coalesce(pg_catalog.sum(greatest("
						   "NULL::pg_catalog.int4,0)),0)");
	replacement = shape_parse(&sql);
	if (!replacement)
		return;
	result = castNode(CoalesceExpr, linitial_node(TargetEntry, replacement->targetList)->expr);
	sum = linitial_node(Aggref, result->args);
	length = castNode(MinMaxExpr, linitial_node(TargetEntry, sum->args)->expr);
	linitial(length->args) = stop;
	t->expr = (Expr *) result;
	q->jointree = makeFromExpr(list_make1(shape_ref(1)), NULL);
	q->rtable = list_make1(rt_fetch(1, q->rtable));
}

void
vexec_count_membership(Query *q)
{
	JoinExpr   *j;
	Query	   *l,
			   *r,
			   *flags,
			   *groups,
			   *stream;
	StringInfoData sql,
				keys;
	List	   *whens = NIL;
	ListCell   *lc;
	int			n;

	if (list_length(q->rtable) == 3 && rt_fetch(2, q->rtable)->rtekind == RTE_FUNCTION)
	{
		count_series(q);
		return;
	}
	if (!shape_plain(q) || !q->hasAggs || q->hasSubLinks || q->groupClause || q->havingQual ||
		q->setOperations || q->windowClause || q->rteperminfos || q->jointree->quals ||
		list_length(q->rtable) != 3 || list_length(q->jointree->fromlist) != 1 ||
		list_length(q->cteList) > 2 || list_length(q->targetList) > 16)
		return;
	j = linitial(q->jointree->fromlist);
	if (!IsA(j, JoinExpr) || j->jointype != JOIN_FULL || !IsA(j->larg, RangeTblRef) ||
		!IsA(j->rarg, RangeTblRef) || ((RangeTblRef *) j->larg)->rtindex != 1 ||
		((RangeTblRef *) j->rarg)->rtindex != 2 || j->rtindex != 3 ||
		list_length(q->cteList) != ((rt_fetch(1, q->rtable)->rtekind == RTE_CTE) +
									(rt_fetch(2, q->rtable)->rtekind == RTE_CTE)))
		return;
	l = key_rows(q, rt_fetch(1, q->rtable));
	r = key_rows(q, rt_fetch(2, q->rtable));
	if (!l || !r || !full_key_match(j, l, r) || vexec_missing_execute((Node *) q, NULL))
		return;
	n = list_length(l->targetList);
	initStringInfo(&sql);
	appendStringInfoString(&sql, "SELECT ");
	foreach(lc, q->targetList)
	{
		int			col = 0,
					mask = 0;
		TargetEntry *t = lfirst(lc);
		CaseWhen   *w = membership_case(t, &col, &mask);

		if (!w || col > n)
			return;
		whens = lappend(whens, w);
		if (lc != list_head(q->targetList))
			appendStringInfoChar(&sql, ',');
		if (mask)
			appendStringInfo(&sql, "(c%d IS NOT NULL AND bits OPERATOR(pg_catalog.=) %d)", col, mask);
		else
			appendStringInfo(&sql, "(c%d IS NULL)", col);
		appendStringInfo(&sql, " AS v%d", t->resno);
	}
	initStringInfo(&keys);
	for (int i = 1; i <= n; i++)
		appendStringInfo(&keys, "%sc%d", i > 1 ? "," : "", i);
	appendStringInfo(&sql, " FROM (SELECT %s,pg_catalog.bit_or(side) bits FROM (SELECT *,1 AS side FROM ", keys.data);
	shape_placeholder(&sql, l);
	appendStringInfoString(&sql, " l UNION ALL SELECT *,2 AS side FROM ");
	shape_placeholder(&sql, r);
	appendStringInfo(&sql, " r) u GROUP BY %s,CASE WHEN ", keys.data);
	for (int i = 1; i <= n; i++)
		appendStringInfo(&sql, "%sc%d IS NULL", i > 1 ? " OR " : "", i);
	appendStringInfoString(&sql, " THEN side ELSE 0 END) g");
	flags = shape_parse(&sql);
	if (!flags)
		return;
	groups = rt_fetch(1, flags->rtable)->subquery;
	stream = rt_fetch(1, groups->rtable)->subquery;
	rt_fetch(1, rt_fetch(1, stream->rtable)->subquery->rtable)->subquery = l;
	rt_fetch(1, rt_fetch(2, stream->rtable)->subquery->rtable)->subquery = r;
	foreach(lc, whens)
	{
		CaseWhen   *w = lfirst(lc);

		w->expr = (Expr *) makeVar(1, foreach_current_index(lc) + 1, BOOLOID, -1, InvalidOid, 0);
	}
	q->jointree = makeFromExpr(list_make1(shape_ref(1)), NULL);
	q->rtable = list_make1(shape_subquery(flags, "__vexec_membership"));
	q->cteList = NIL;
}
