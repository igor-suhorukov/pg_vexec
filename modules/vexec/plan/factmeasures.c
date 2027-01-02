/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Share a fact/date join between three consumers: a distinct intersection,
 * a weighted average over a UNION ALL, and grouped sums and row counts.
 * Materialize one row per item key, including items absent from dimensions. */
#include "postgres.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "parser/parse_relation.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "plan/plan.h"
#include "plan/shape.h"

typedef struct MeasureArm
{
	Var *key;
	Node *amount;
	Query *finals;
	bool invalid;
} MeasureArm;

static bool
simple(Query *q)
{
	return shape_plain(q) && !q->distinctClause && !q->cteList && !q->limitOffset &&
		!q->limitCount && !q->sortClause && !q->windowClause;
}

static bool
direct(Query *q, int count)
{
	ListCell *lc;

	if (!simple(q) || q->setOperations ||
		list_length(q->jointree->fromlist) != count ||
		list_length(q->rtable) != count + q->hasGroupRTE)
		return false;
	foreach(lc, q->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef) ||
			lfirst_node(RangeTblRef, lc)->rtindex != foreach_current_index(lc) + 1)
			return false;
	return true;
}

static bool
arms(Node *n, SetOperation op, int *leaves)
{
	SetOperationStmt *s;

	check_stack_depth();
	if (IsA(n, RangeTblRef))
		return ((RangeTblRef *) n)->rtindex == ++*leaves;
	if (!IsA(n, SetOperationStmt))
		return false;
	s = (SetOperationStmt *) n;
	return s->op == op && s->all == (op == SETOP_UNION) &&
		arms(s->larg, op, leaves) && arms(s->rarg, op, leaves);
}

static Query *
set_input(Query *q, SetOperation op)
{
	Query *found = NULL;
	ListCell *lc;

	foreach(lc, q->rtable)
	{
		RangeTblEntry *r = lfirst(lc);
		Query *s = r->subquery;
		int leaves = 0;

		if (r->rtekind != RTE_SUBQUERY || !s->setOperations)
			continue;
		if (found || r->security_barrier || r->lateral || !simple(s) ||
			!arms(s->setOperations, op, &leaves) || leaves != list_length(s->rtable))
			return NULL;
		foreach_ptr(RangeTblEntry, leaf, s->rtable)
			if (leaf->rtekind != RTE_SUBQUERY || leaf->security_barrier || leaf->lateral)
				return NULL;
		found = s;
	}
	return found;
}

/* The quantity/price expression is safe even for an item which never
 * matches the item dimension. Restrict arithmetic to bounded operands. */
static bool
bounded_operand(Node *n)
{
	Var *v = shape_var(n);

	if (v)
		return v->varno == 1 && v->vartype == NUMERICOID && v->vartypmod >= VARHDRSZ;
	if (IsA(n, FuncExpr))
	{
		FuncExpr *f = (FuncExpr *) n;

		if ((f->funcid == F_NUMERIC_INT8 || f->funcid == F_NUMERIC_INT4 ||
			 f->funcid == F_NUMERIC_INT2) && list_length(f->args) == 1)
		{
			v = shape_var(linitial(f->args));
			return v && v->varno == 1;
		}
	}
	return false;
}

static bool
plain_agg(Aggref *a)
{
	return !a->aggdistinct && !a->aggorder && !a->aggfilter && !a->agglevelsup &&
		!a->aggdirectargs && a->aggkind == 'n';
}

/* Validate every remaining reference before dropping the fact/date inputs.
 * The only fact column still available outside aggregates is the item key. */
static Node *
replace_measure(Node *n, MeasureArm *a)
{
	if (!n)
		return NULL;
	if (IsA(n, Query))
	{
		if (contain_vars_of_level(n, 1))
			a->invalid = true;
		return n;
	}
	if (IsA(n, Var))
	{
		Var *v = (Var *) n;

		if (!v->varlevelsup && v->varno != 1 && v->varno != 3)
			return n;
		if (shape_var(n) && v->varno == 1 && v->varattno == a->key->varattno)
			return (Node *) makeVar(1, 1, v->vartype, v->vartypmod, v->varcollid, 0);
		a->invalid = true;
		return n;
	}
	if (IsA(n, Aggref))
	{
		Aggref *agg = (Aggref *) n;
		int pos = 0;

		if (plain_agg(agg))
		{
			if (agg->aggfnoid == F_COUNT_ && agg->aggstar)
				pos = 1;
			if (agg->aggfnoid == F_SUM_NUMERIC && list_length(agg->args) == 1 &&
				equal(linitial_node(TargetEntry, agg->args)->expr, a->amount))
				pos = 2;
		}
		if (!pos)
			a->invalid = true;
		return pos ? (Node *) copyObject(list_nth_node(TargetEntry, a->finals->targetList, pos - 1)->expr) : n;
	}
	return expression_tree_mutator(n, replace_measure, a);
}

typedef struct FactTerms
{
	Node *edge;
	List *period;
	List *rest;
} FactTerms;

static bool
partition_terms(Query *q, int date, FactTerms *t)
{
	foreach_ptr(Node, term, make_ands_implicit((Expr *) q->jointree->quals))
	{
		Bitmapset *rels = pull_varnos(NULL, term);

		if (bms_is_member(date, rels))
		{
			if (vexec_unsafe_merge_predicate(term, NULL))
				return false;
			if (bms_membership(rels) == BMS_SINGLETON)
				t->period = lappend(t->period, term);
			else
			{
				if (t->edge || !IsA(term, OpExpr) || !bms_is_member(1, rels) ||
					bms_num_members(rels) != 2)
					return false;
				t->edge = term;
			}
		}
		else
			t->rest = lappend(t->rest, term);
	}
	return t->edge && t->period;
}

static Node *
date_to_second(Node *n)
{
	Node *out = copyObject(n);

	ChangeVarNodes(out, 3, 2, 0);
	return out;
}

static bool
same_table(RangeTblEntry *a, RangeTblEntry *b)
{
	return a->relid == b->relid && a->inh == b->inh;
}

static Query *
parse_sql(const char *text)
{
	StringInfoData sql;

	initStringInfo(&sql);
	appendStringInfoString(&sql, text);
	return shape_parse(&sql);
}

static bool
share_arm(Query *presence, Query *wide, Query *month, Aggref *avg, RangeTblEntry *unionref,
		  const char *name, List **producers, Query **weighted)
{
	FactTerms p = {0}, w = {0}, m = {0};
	MeasureArm a = {0};
	Query *input, *shell;
	CommonTableExpr *cte;
	RangeTblEntry *ref;
	StringInfoData sql;
	Node *narrow;
	ListCell *lc;

	if (!direct(presence, 3) || presence->havingQual || presence->hasAggs || presence->groupClause || presence->hasSubLinks ||
		!direct(wide, 2) || wide->havingQual || wide->hasAggs || wide->groupClause || wide->hasSubLinks ||
		!direct(month, 3) || !month->hasGroupRTE || !month->hasAggs ||
		!shape_base_inputs(presence) || !shape_base_inputs(wide) || !shape_base_inputs(month) ||
		!same_table(rt_fetch(1, wide->rtable), rt_fetch(1, presence->rtable)) ||
		!same_table(rt_fetch(1, wide->rtable), rt_fetch(1, month->rtable)) ||
		!same_table(rt_fetch(2, wide->rtable), rt_fetch(3, presence->rtable)) ||
		!same_table(rt_fetch(2, wide->rtable), rt_fetch(3, month->rtable)) ||
		!partition_terms(presence, 3, &p) || !partition_terms(wide, 2, &w) || w.rest ||
		!partition_terms(month, 3, &m) || !equal(w.edge, date_to_second(p.edge)) ||
		!equal(p.edge, m.edge) || !equal(w.period, date_to_second((Node *) p.period)) ||
		list_length(p.rest) != 1 || !IsA(linitial(p.rest), OpExpr))
		return false;
	{
		OpExpr *op = linitial(p.rest);
		Var *l, *r;

		if (list_length(op->args) != 2)
			return false;
		l = shape_var(linitial(op->args));
		r = shape_var(lsecond(op->args));

		if (!l || !r || l->varno == r->varno || (l->varno != 1 && r->varno != 1) ||
			!shape_key_equality(op, l) || l->vartype != r->vartype)
			return false;
		a.key = l->varno == 1 ? l : r;
		if (a.key->vartype != INT4OID && a.key->vartype != INT8OID)
			return false;
	}
	foreach_ptr(TargetEntry, t, presence->targetList)
		if (!shape_var((Node *) t->expr) || t->resjunk)
			return false;
	foreach_ptr(TargetEntry, t, wide->targetList)
	{
		Var *v = shape_var((Node *) t->expr);
		if (!v || t->resjunk || v->varno != 1 ||
			v->vartype != list_nth_oid(castNode(SetOperationStmt, unionref->subquery->setOperations)->colTypes, t->resno - 1))
			return false;
	}
	a.amount = ReplaceVarsFromTargetList((Node *) linitial_node(TargetEntry, avg->args)->expr,
										1, 0, unionref, wide->targetList, 0, REPLACEVARS_REPORT_ERROR, 0, NULL);
	if (!IsA(a.amount, OpExpr) || get_opcode(((OpExpr *) a.amount)->opno) != F_NUMERIC_MUL ||
		!bounded_operand(linitial(((OpExpr *) a.amount)->args)) ||
		!bounded_operand(lsecond(((OpExpr *) a.amount)->args)))
		return false;

	input = shape_rows(wide);
	narrow = date_to_second((Node *) make_ands_explicit(m.period));
	shape_column(input, (Expr *) a.key);
	shape_column(input, (Expr *) a.amount);
	shape_column(input, make_ands_explicit(w.period));
	shape_column(input, (Expr *) narrow);
	input->jointree->quals = (Node *) make_andclause(list_make2(w.edge,
		make_orclause(list_make2(make_ands_explicit(w.period), narrow))));
	/* The producer reads columns originally authorized in different consumers. */
	for (int i = 1; i <= 2; i++)
	{
		RTEPermissionInfo *dest = getRTEPermissionInfo(input->rteperminfos, rt_fetch(i, input->rtable));
		int j = i == 1 ? 1 : 3;
		RTEPermissionInfo *pp = getRTEPermissionInfo(presence->rteperminfos, rt_fetch(j, presence->rtable));
		RTEPermissionInfo *mp = getRTEPermissionInfo(month->rteperminfos, rt_fetch(j, month->rtable));
		dest->selectedCols = bms_union(dest->selectedCols, bms_union(pp->selectedCols, mp->selectedCols));
	}
	initStringInfo(&sql);
	appendStringInfo(&sql, "WITH %s AS MATERIALIZED (SELECT c1,pg_catalog.count(CASE WHEN c3 THEN 1 END) w,"
		"pg_catalog.sum(CASE WHEN c3 THEN c2 END) s,pg_catalog.count(CASE WHEN c3 THEN c2 END) n,"
		"pg_catalog.count(CASE WHEN c4 THEN 1 END) m,pg_catalog.sum(CASE WHEN c4 THEN c2 END) v FROM ", name);
	shape_placeholder(&sql, input);
	appendStringInfo(&sql, " src GROUP BY c1) SELECT * FROM %s", name);
	shell = shape_parse(&sql);
	if (!shell)
		return false;
	cte = linitial(shell->cteList);
	rt_fetch(1, ((Query *) cte->ctequery)->rtable)->subquery = input;
	cte->cterefcount = 3;
	ref = rt_fetch(1, shell->rtable);
	a.finals = parse_sql("SELECT pg_catalog.sum(m)::pg_catalog.int8,pg_catalog.sum(v) FROM "
						 "(SELECT 0 AS k,0 AS w,0 AS s,0 AS n,0::pg_catalog.int8 AS m,0::pg_catalog.numeric AS v) x");
	if (!a.finals)
		return false;
	for (int i = 0; i < 2; i++)
	{
		Query *q = i ? month : presence;
		List *rest = i ? m.rest : p.rest;
		RangeTblEntry *r = copyObject(ref);
		Query *positive = parse_sql(i ?
			"SELECT m OPERATOR(pg_catalog.>) 0 FROM (SELECT 0,0,0,0,0::pg_catalog.int8 m) f" :
			"SELECT w OPERATOR(pg_catalog.>) 0 FROM (SELECT 0,0::pg_catalog.int8 w) f");

		if (!positive)
			return false;
		foreach(lc, rest)
		{
			Node *term = lfirst(lc);
			if (!IsA(term, SubLink) && vexec_unsafe_merge_predicate(term, NULL))
				return false;
		}
		r->ctelevelsup = i ? 2 : 3;
		lfirst(list_head(q->rtable)) = r;
		q->targetList = (List *) replace_measure((Node *) q->targetList, &a);
		q->havingQual = replace_measure(q->havingQual, &a);
		if (q->hasGroupRTE)
		{
			RangeTblEntry *g = llast(q->rtable);
			g->groupexprs = (List *) replace_measure((Node *) g->groupexprs, &a);
		}
		rest = (List *) replace_measure((Node *) rest, &a);
		rest = lappend(rest, linitial_node(TargetEntry, positive->targetList)->expr);
		q->jointree = makeFromExpr(list_make2(shape_ref(1), shape_ref(2)), (Node *) make_ands_explicit(rest));
	}
	if (a.invalid)
		return false;
	*weighted = parse_sql("SELECT s,n FROM (SELECT 0,0,0::pg_catalog.numeric s,0::pg_catalog.int8 n) f");
	if (!*weighted)
		return false;
	ref = copyObject(ref);
	ref->ctelevelsup = 3;
	(*weighted)->rtable = list_make1(ref);
	*producers = lappend(*producers, cte);
	return true;
}

void
vexec_share_fact_measures(Query *root)
{
	Query *trial, *cross, *mean, *u, *p, *m, *result;
	CommonTableExpr *avgcte;
	Aggref *avg;
	List *producers = NIL, *weights = NIL;
	StringInfoData sql;
	int n;
	ListCell *lc;

	if (root->commandType != CMD_SELECT || list_length(root->cteList) != 2 || !root->groupingSets ||
		root->hasModifyingCTE || root->hasRowSecurity || root->hasRecursive || root->rowMarks ||
		contain_volatile_functions((Node *) root))
		return;
	/* Only publish after every branch has matched. */
	trial = copyObject(root);
	foreach_ptr(CommonTableExpr, c, trial->cteList)
		if (!IsA(c->ctequery, Query) || c->cterecursive || c->ctematerialized != CTEMaterializeDefault ||
			strncmp(c->ctename, "__vexec_measure_", 16) == 0)
			return;
	cross = (Query *) linitial_node(CommonTableExpr, trial->cteList)->ctequery;
	avgcte = lsecond(trial->cteList);
	mean = (Query *) avgcte->ctequery;
	if (!direct(mean, 1) || !mean->hasAggs || mean->jointree->quals || mean->havingQual ||
		mean->groupClause || mean->hasSubLinks || list_length(mean->targetList) != 1)
		return;
	avg = (Aggref *) linitial_node(TargetEntry, mean->targetList)->expr;
	if (!IsA(avg, Aggref) || avg->aggfnoid != F_AVG_NUMERIC || !plain_agg(avg) || list_length(avg->args) != 1)
		return;
	p = set_input(cross, SETOP_INTERSECT);
	u = set_input(mean, SETOP_UNION);
	m = set_input(trial, SETOP_UNION);
	if (cross->cteList || cross->hasRowSecurity || !p || !u || !m || (n = list_length(u->rtable)) < 2 || n > 8 ||
		n != list_length(m->rtable) || n != list_length(p->rtable) ||
		vexec_missing_execute((Node *) root, NULL))
		return;
	initStringInfo(&sql);
	appendStringInfoString(&sql, "SELECT CASE WHEN pg_catalog.sum(n) OPERATOR(pg_catalog.>) 0::pg_catalog.numeric "
						   "THEN pg_catalog.sum(s) OPERATOR(pg_catalog./) pg_catalog.sum(n) END FROM (");
	for (int i = 1; i <= n; i++)
	{
		Query *weight;

		if (!share_arm(rt_fetch(i,p->rtable)->subquery, rt_fetch(i,u->rtable)->subquery,
					   rt_fetch(i,m->rtable)->subquery, avg, rt_fetch(1,mean->rtable),
					   psprintf("__vexec_measure_%d",i), &producers, &weight))
			return;
		appendStringInfo(&sql, "%sSELECT 0::pg_catalog.numeric s,0::pg_catalog.int8 n",
						 i == 1 ? "" : " UNION ALL ");
		weights = lappend(weights, weight);
	}
	appendStringInfoString(&sql, ") w");
	result = shape_parse(&sql);
	if (!result)
		return;
	u = rt_fetch(1,result->rtable)->subquery;
	foreach(lc, weights)
		rt_fetch(foreach_current_index(lc) + 1, u->rtable)->subquery = lfirst(lc);
	linitial_node(TargetEntry,result->targetList)->resname = linitial_node(TargetEntry,mean->targetList)->resname;
	avgcte->ctequery = (Node *) result;
	trial->cteList = list_concat(producers, trial->cteList);
	*root = *trial;
}
