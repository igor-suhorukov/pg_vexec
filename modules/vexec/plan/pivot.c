/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Fold self-joins of a grouped CTE when each alias selects a single
 * bucket per shared key. A count of matching input rows preserves bucket
 * presence independently of the nullable measure. */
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

#define MAX_PIVOT_REFS 16
#define MAX_PIVOT_COLS 8

typedef struct PivotInput
{
	CommonTableExpr *cte;
	Query	   *rows;
	int			key,
				measure,
				ncols;
} PivotInput;

typedef struct PivotRefs
{
	int			n,
				groups;
	PivotInput	input[MAX_PIVOT_REFS];
	int			group[MAX_PIVOT_REFS],
				output[MAX_PIVOT_REFS];
	Const	   *fixed[MAX_PIVOT_REFS][MAX_PIVOT_COLS];
	bool		invalid;
} PivotRefs;

static bool
pivot_input(PivotInput *p)
{
	Query	   *q = castNode(Query, p->cte->ctequery);
	RangeTblEntry *g;
	ListCell   *lc;
	Bitmapset  *keys = NULL;

	if (!shape_plain(q) || !q->hasGroupRTE || !shape_base_inputs(q) ||
		q->windowClause || q->cteList || q->hasSubLinks || q->distinctClause || q->limitCount ||
		q->limitOffset || q->havingQual || q->setOperations || q->sortClause ||
		list_length(q->targetList) > MAX_PIVOT_COLS || contain_vars_of_level((Node *) q, 1) ||
		vexec_unsafe_merge_predicate(q->jointree->quals, NULL))
		return false;
	g = llast_node(RangeTblEntry, q->rtable);
	if (g->rtekind != RTE_GROUP)
		return false;
	p->rows = shape_rows(q);
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst(lc);
		Var		   *v = shape_var((Node *) t->expr);
		Expr	   *raw;

		if (t->resjunk || !shape_type((Node *) t->expr))
			return false;
		if (v && v->varno == list_length(q->rtable))
		{
			SortGroupClause *sg = get_sortgroupref_clause_noerr(t->ressortgroupref, q->groupClause);

			if (!sg || sg->eqop != lookup_type_cache(v->vartype, TYPECACHE_EQ_OPR)->eq_opr ||
				bms_is_member(v->varattno, keys))
				return false;
			keys = bms_add_member(keys, v->varattno);
			raw = list_nth(g->groupexprs, v->varattno - 1);
		}
		else if (IsA(t->expr, Aggref))
		{
			Aggref	   *a = (Aggref *) t->expr;

			if (p->measure || a->aggfnoid != F_SUM_NUMERIC || a->agglevelsup || a->aggfilter ||
				a->aggorder || a->aggdistinct || list_length(a->args) != 1)
				return false;
			p->measure = t->resno;
			raw = linitial_node(TargetEntry, a->args)->expr;
		}
		else
			return false;
		if (!shape_var((Node *) raw))
			return false;
		shape_column(p->rows, raw);
	}
	p->ncols = list_length(q->targetList);
	return p->measure && bms_num_members(keys) == list_length(q->groupClause) &&
		bms_num_members(keys) >= 2;
}

static void
bucket_condition(StringInfo sql, PivotRefs *r, int i)
{
	bool		first = true;

	for (int col = 0; col < MAX_PIVOT_COLS; col++)
	{
		Const	   *c = r->fixed[i][col];

		if (c)
		{
			int64		n = c->consttype == INT8OID ? DatumGetInt64(c->constvalue) :
				c->consttype == INT4OID ? DatumGetInt32(c->constvalue) : DatumGetInt16(c->constvalue);

			appendStringInfo(sql, "%sc%d OPERATOR(pg_catalog.=) ('" INT64_FORMAT "'::pg_catalog.%s)",
							 first ? "" : " AND ", col + 1, n,
							 c->consttype == INT8OID ? "int8" : c->consttype == INT4OID ? "int4" : "int2");
			first = false;
		}
	}
}

static Query *
pivot_query(PivotRefs *r, int id)
{
	PivotInput *p = &r->input[id];
	StringInfoData sql;
	List	   *conditions = NIL;
	ListCell   *lc;
	Query	   *result;

	initStringInfo(&sql);
	appendStringInfo(&sql, "SELECT c%d AS k", p->key);
	for (int i = 0; i < r->n; i++)
	{
		StringInfoData cond;

		if (r->group[i] != id)
			continue;
		initStringInfo(&cond);
		bucket_condition(&cond, r, i);
		conditions = lappend(conditions, cond.data);
		r->output[i] = 1 + list_length(conditions);
		appendStringInfo(&sql, ",pg_catalog.sum(CASE WHEN %s THEN c%d END) AS v%d",
						 cond.data, p->measure, r->output[i]);
	}
	appendStringInfoString(&sql, " FROM ");
	shape_placeholder(&sql, p->rows);
	appendStringInfoString(&sql, " src WHERE ");
	foreach(lc, conditions)
		appendStringInfo(&sql, "%s(%s)", lc == list_head(conditions) ? "" : " OR ", (char *) lfirst(lc));
	appendStringInfo(&sql, " GROUP BY c%d HAVING ", p->key);
	foreach(lc, conditions)
		appendStringInfo(&sql, "%spg_catalog.count(CASE WHEN %s THEN 1 END) OPERATOR(pg_catalog.>) 0",
						 lc == list_head(conditions) ? "" : " AND ", (char *) lfirst(lc));
	result = shape_parse(&sql);
	if (result)
		rt_fetch(1, result->rtable)->subquery = p->rows;
	return result;
}

static Node *
pivot_vars(Node *n, PivotRefs *r)
{
	if (n && IsA(n, Var))
	{
		Var		   *v = shape_var(n);
		int			i,
					col;

		if (!v || v->varno < 1 || v->varno > r->n || v->varattno > MAX_PIVOT_COLS)
		{
			r->invalid = true;
			return n;
		}
		i = v->varno - 1;
		col = v->varattno;
		if (r->fixed[i][col - 1])
			return (Node *) copyObject(r->fixed[i][col - 1]);
		return (Node *) makeVar(r->group[i] + 1, col == r->input[r->group[i]].key ? 1 : r->output[i],
								v->vartype, v->vartypmod, v->varcollid, 0);
	}
	return expression_tree_mutator(n, pivot_vars, r);
}

void
vexec_pivot_groups(Query *q)
{
	PivotRefs	r = {0};
	ListCell   *lc;
	List	   *quals,
			   *rels = NIL,
			   *from = NIL,
			   *targets;
	Node	   *qual;
	int			connected[MAX_PIVOT_REFS];

	r.n = list_length(q->rtable);
	if (!q->cteList || !shape_plain(q) || q->hasSubLinks || q->hasAggs || q->setOperations ||
		q->windowClause || q->havingQual || q->groupClause || q->rteperminfos ||
		r.n < 2 || r.n > MAX_PIVOT_REFS || list_length(q->jointree->fromlist) != r.n ||
		contain_volatile_functions((Node *) q) || contain_vars_of_level((Node *) q, 1))
		return;
	foreach(lc, q->jointree->fromlist)
	{
		int			i = foreach_current_index(lc);
		CommonTableExpr *c = shape_cte(q, rt_fetch(i + 1, q->rtable), 0);
		int			id = 0;

		if (!IsA(lfirst(lc), RangeTblRef) || lfirst_node(RangeTblRef, lc)->rtindex != i + 1 ||
			!c || c->cterefcount < 2)
			return;
		while (id < r.groups && r.input[id].cte != c)
			id++;
		if (id == r.groups)
		{
			r.input[id].cte = c;
			if (!pivot_input(&r.input[id]))
				return;
			r.groups++;
		}
		r.group[i] = id;
		connected[i] = i;
	}
	if (r.groups != list_length(q->cteList) || vexec_missing_execute((Node *) q, NULL))
		return;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	foreach(lc, quals)
	{
		OpExpr	   *op = lfirst(lc);
		Var		   *a,
				   *b;
		Node	   *right;
		int			i;

		if (!IsA(op, OpExpr) || list_length(op->args) != 2)
			continue;
		a = shape_key_var(linitial(op->args));
		right = lsecond(op->args);
		if (!a || a->varno < 1 || a->varno > r.n || a->varattno > MAX_PIVOT_COLS)
			continue;
		i = a->varno - 1;
		if (IsA(right, Const))
		{
			Const	   *c = shape_integer_equality(op, a, right);

			if (!c)
				continue;
			if (r.fixed[i][a->varattno - 1] && !equal(r.fixed[i][a->varattno - 1], c))
				return;
			r.fixed[i][a->varattno - 1] = c;
		}
		else if (shape_key_equality(op, a) && (b = shape_key_var(right)) && b->varno >= 1 && b->varno <= r.n &&
				 r.group[b->varno - 1] == r.group[i] && b->varattno == a->varattno)
		{
			PivotInput *p = &r.input[r.group[i]];
			int			other = connected[b->varno - 1],
						value = connected[i];

			if (p->key && p->key != a->varattno)
				return;
			p->key = a->varattno;
			for (int j = 0; j < r.n; j++)
				if (connected[j] == other)
					connected[j] = value;
		}
	}
	for (int i = 0; i < r.n; i++)
	{
		PivotInput *p = &r.input[r.group[i]];

		if (!p->key || p->key == p->measure)
			return;
		for (int col = 1; col <= p->ncols; col++)
			if ((r.fixed[i][col - 1] != NULL) != (col != p->key && col != p->measure))
				return;
		for (int j = 0; j < i; j++)
			if (r.group[i] == r.group[j] && connected[i] != connected[j])
				return;
	}
	for (int id = 0; id < r.groups; id++)
	{
		Query	   *pivot = pivot_query(&r, id);

		if (!pivot)
			return;
		rels = lappend(rels, shape_subquery(pivot, "__vexec_group_pivot"));
		from = lappend(from, shape_ref(id + 1));
	}
	targets = (List *) pivot_vars((Node *) q->targetList, &r);
	qual = pivot_vars(q->jointree->quals, &r);
	if (r.invalid)
		return;
	q->targetList = targets;
	q->jointree = makeFromExpr(from, qual);
	q->rtable = rels;
	q->cteList = NIL;
}
