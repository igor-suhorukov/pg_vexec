/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Bound join search for a reused wide inner join by materializing a
 * selective fact/return pair and its two restrictions on the same key. */
#include "postgres.h"

#include "access/table.h"
#include "access/transam.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_statistic.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/tlist.h"
#include "parser/parse_oper.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "utils/array.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"
#include "plan/shape.h"
#include "plan/feedback.h"

#define MAX_JOIN_INPUTS 32

typedef struct FactJoin
{
	int domain;
	int fact;
	int item;
	int returns;
	AttrNumber key;
	Bitmapset *members;
	int input_index[MAX_JOIN_INPUTS + 1];
	int result_index;
	Query *input;
} FactJoin;

static bool
join_keys(Node *n, Var **left, Var **right)
{
	OpExpr *op = (OpExpr *) n;
	Oid func;

	if (!IsA(n, OpExpr) || op->opno >= FirstNormalObjectId || list_length(op->args) != 2 ||
		!IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Var))
		return false;
	func = get_opcode(op->opno);
	if (func != F_INT4EQ && func != F_INT8EQ && func != F_INT2EQ)
		return false;
	*left = linitial(op->args);
	*right = lsecond(op->args);
	return (*left)->varattno > 0 && (*right)->varattno > 0 &&
		!(*left)->varlevelsup && !(*right)->varlevelsup && (*left)->varno != (*right)->varno;
}

/* A single-use grouped relation that exports its grouping key. */
static AttrNumber
domain_key(Query *root, RangeTblEntry *rte)
{
	ListCell *lc;

	if (rte->ctelevelsup != 1 || rte->self_reference)
		return 0;
	foreach(lc, root->cteList)
	{
		CommonTableExpr *cte = lfirst_node(CommonTableExpr, lc);
		Query *q;
		TargetEntry *t;

		if (strcmp(cte->ctename, rte->ctename) != 0)
			continue;
		q = castNode(Query, cte->ctequery);
		if (cte->cterefcount != 1 || !q->hasAggs || !q->havingQual ||
			q->groupingSets || list_length(q->groupClause) != 1 || q->rowMarks ||
			q->hasRowSecurity || q->hasSubLinks || contain_volatile_functions((Node *) q))
			return 0;
		t = get_sortgroupclause_tle(linitial_node(SortGroupClause, q->groupClause), q->targetList);
		return t->resjunk ? 0 : t->resno;
	}
	return 0;
}

/* An equality or a short IN list on an analyzed dimension column.
 * Use its estimated distinct count to avoid fencing an unrestricted star. */
static bool
selective_filter(Query *q, Node *n, int id, double rows, int ratio)
{
	List *args;
	Oid opno;
	Node *arg;
	Var *v;
	int values = 1;
	HeapTuple stats;
	double distinct;

	if (IsA(n, OpExpr))
	{
		OpExpr *op = (OpExpr *) n;

		opno = op->opno;
		args = op->args;
		if (list_length(args) != 2 || !IsA(lsecond(args), Const) ||
			((Const *) lsecond(args))->constisnull)
			return false;
	}
	else if (IsA(n, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *op = (ScalarArrayOpExpr *) n;
		Node *array;

		opno = op->opno;
		args = op->args;
		if (!op->useOr || list_length(args) != 2)
			return false;
		array = lsecond(args);
		/* varchar IN (...) resolves to text equality and a binary relabel
		 * of each element. Its array still has the same cardinality. */
		if (IsA(array, ArrayCoerceExpr) && IsA(((ArrayCoerceExpr *) array)->elemexpr, RelabelType))
			array = (Node *) ((ArrayCoerceExpr *) array)->arg;
		if (IsA(array, ArrayExpr))
		{
			List *elems = ((ArrayExpr *) array)->elements;
			ListCell *lc;

			foreach(lc, elems)
				if (!IsA(lfirst(lc), Const))
					return false;
			values = list_length(elems);
		}
		else if (IsA(array, Const) && !((Const *) array)->constisnull)
		{
			ArrayType *a = DatumGetArrayTypeP(((Const *) array)->constvalue);

			values = ArrayGetNItems(ARR_NDIM(a), ARR_DIMS(a));
		}
		else
			return false;
	}
	else
		return false;
	arg = linitial(args);
	if (opno >= FirstNormalObjectId)
		return false;
	if (opno != lookup_type_cache(exprType(arg), TYPECACHE_EQ_OPR)->eq_opr)
	{
		/* An integer literal commonly has a narrower type than the column. */
		Oid fn = get_opcode(opno);
		if (fn != F_INT84EQ && fn != F_INT48EQ && fn != F_INT82EQ &&
			fn != F_INT28EQ && fn != F_INT42EQ && fn != F_INT24EQ)
			return false;
	}
	if (IsA(arg, RelabelType))
		arg = (Node *) ((RelabelType *) arg)->arg;
	if (!IsA(arg, Var) || ((Var *) arg)->varattno <= 0 ||
		rt_fetch(id, q->rtable)->rtekind != RTE_RELATION)
		return false;
	v = (Var *) arg;
	stats = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(rt_fetch(id, q->rtable)->relid),
						   Int16GetDatum(v->varattno), BoolGetDatum(false));
	if (!HeapTupleIsValid(stats))
		return false;
	distinct = ((Form_pg_statistic) GETSTRUCT(stats))->stadistinct;
	ReleaseSysCache(stats);
	if (distinct < 0)
		distinct *= -rows;
	return values > 0 && distinct >= ratio * (double) values;
}

/* Use only a fact with a smaller composite-key partner, a filtered
 * dimension and a grouped input, both restricting the fact's same key. */
static bool
find_join(Query *root, Query *q, List *quals, FactJoin *j)
{
	AttrNumber domain_att = 0;
	double rows[MAX_JOIN_INPUTS + 1] = {0};
	Bitmapset *filtered = NULL;
	Bitmapset *same_key = NULL, *other_key = NULL;
	ListCell *lc;

	foreach(lc, q->jointree->fromlist)
	{
		RangeTblRef *ref = lfirst(lc);
		RangeTblEntry *r;
		Relation rel;
		int id;

		if (!IsA(ref, RangeTblRef))
			return false;
		id = ref->rtindex;
		r = rt_fetch(id, q->rtable);
		if (r->rtekind == RTE_CTE && !j->domain)
		{
			domain_att = domain_key(root, r);
			if (!domain_att)
				return false;
			j->domain = id;
			continue;
		}
		if (r->rtekind != RTE_RELATION || r->relkind != RELKIND_RELATION ||
			!r->perminfoindex || r->lateral || r->tablesample || r->securityQuals ||
			(r->inh && has_subclass(r->relid)))
			return false;
		rel = table_open(r->relid, NoLock);
		rows[id] = rel->rd_rel->reltuples;
		table_close(rel, NoLock);
	}
	if (!j->domain)
		return false;
	foreach(lc, quals)
	{
		Node *n = lfirst(lc);
		Var *a, *b;
		int id;

		if (join_keys(n, &a, &b) && (a->varno == j->domain || b->varno == j->domain))
		{
			Var *domain = a->varno == j->domain ? a : b;
			Var *fact = domain == a ? b : a;

			if (domain->varattno != domain_att || j->fact)
				return false;
			j->fact = fact->varno;
			j->key = fact->varattno;
		}
		else if (bms_get_singleton_member(pull_varnos(NULL, n), &id) && selective_filter(q, n, id, rows[id], 4))
			filtered = bms_add_member(filtered, id);
	}
	if (!j->fact || rows[j->fact] <= 0)
		return false;
	foreach(lc, quals)
	{
		Var *a, *b, *fact, *other;

		if (!join_keys(lfirst(lc), &a, &b) || (a->varno != j->fact && b->varno != j->fact))
			continue;
		fact = a->varno == j->fact ? a : b;
		other = fact == a ? b : a;
		if (other->varno == j->domain)
			continue;
		if (fact->varattno == j->key)
			same_key = bms_add_member(same_key, other->varno);
		else
			other_key = bms_add_member(other_key, other->varno);
	}
	if (!bms_get_singleton_member(bms_intersect(same_key, other_key), &j->returns) ||
		!bms_get_singleton_member(bms_intersect(bms_difference(same_key, other_key), filtered), &j->item))
		return false;
	if (rows[j->returns] <= 0 || rows[j->returns] > rows[j->fact] / 2 ||
		rows[j->item] <= 0 || rows[j->item] > rows[j->fact] / 4)
		return false;
	j->members = bms_add_member(bms_make_singleton(j->fact), j->returns);
	j->members = bms_add_member(bms_add_member(j->members, j->item), j->domain);
	return true;
}

static Node *
project_member(Node *n, FactJoin *j)
{
	if (n && IsA(n, Var))
	{
		Var *v = (Var *) n;
		Var *input;
		TargetEntry *t;

		if (!bms_is_member(v->varno, j->members))
		{
			/* A grouping Var can retain the source column as its syntactic
			 * reference; the grouped expression itself is remapped below. */
			Var *result = copyObject(v);

			if (bms_is_member(result->varnosyn, j->members))
			{
				result->varnosyn = result->varno;
				result->varattnosyn = result->varattno;
			}
			return (Node *) result;
		}
		input = copyObject(v);
		input->varno = input->varnosyn = j->input_index[v->varno];
		input->varattnosyn = input->varattno;
		t = tlist_member((Expr *) input, j->input->targetList);
		if (!t)
		{
			int att = list_length(j->input->targetList) + 1;

			t = makeTargetEntry((Expr *) input, att, psprintf("c%d", att), false);
			j->input->targetList = lappend(j->input->targetList, t);
		}
		return (Node *) makeVarFromTargetEntry(j->result_index, t);
	}
	return expression_tree_mutator(n, project_member, j);
}

static bool
special_var(Node *n, void *context)
{
	if (!n)
		return false;
	if (IsA(n, Var))
		return ((Var *) n)->varlevelsup || ((Var *) n)->varattno <= 0;
	return expression_tree_walker(n, special_var, context);
}

static CommonTableExpr *
split_join(Query *root, CommonTableExpr *parent)
{
	Query *q = castNode(Query, parent->ctequery);
	FactJoin j = {0};
	CommonTableExpr *cte;
	Query *input;
	List *quals, *inside = NIL, *outside = NIL, *from = NIL;
	List *rtable = NIL, *permissions = NIL;
	RangeTblEntry *result;
	RangeTblRef *ref;
	ListCell *lc;

	if (parent->cterefcount < 2 || parent->ctematerialized == CTEMaterializeNever ||
		q->commandType != CMD_SELECT || q->hasSubLinks || q->hasRowSecurity ||
		!q->hasAggs || !q->groupClause || q->groupingSets || q->constraintDeps ||
		q->windowClause || q->rowMarks || q->hasTargetSRFs || q->setOperations || q->cteList ||
		!q->jointree || list_length(q->jointree->fromlist) < 12 ||
		list_length(q->rtable) > MAX_JOIN_INPUTS ||
		query_tree_walker(q, special_var, NULL, QTW_IGNORE_RC_SUBQUERIES) ||
		contain_volatile_functions((Node *) q))
		return NULL;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	if (!find_join(root, q, quals, &j))
		return NULL;
	cte = makeNode(CommonTableExpr);
	cte->ctename = pstrdup("__vexec_fact_join");
	foreach(lc, root->cteList)
		if (strcmp(lfirst_node(CommonTableExpr, lc)->ctename, cte->ctename) == 0)
			return NULL;
	input = j.input = makeNode(Query);
	input->commandType = CMD_SELECT;
	input->querySource = QSRC_ORIGINAL;
	input->canSetTag = true;
	input->jointree = makeFromExpr(NIL, NULL);
	/* Keep the member indexes in ascending order so rebasing a predicate
	 * with ChangeVarNodes never remaps an already translated variable. */
	for (int i = -1; (i = bms_next_member(j.members, i)) >= 0;)
	{
		RangeTblEntry *r = copyObject(rt_fetch(i, q->rtable));

		if (r->rtekind == RTE_RELATION)
		{
			input->rteperminfos = lappend(input->rteperminfos,
				copyObject(getRTEPermissionInfo(q->rteperminfos, r)));
			r->perminfoindex = list_length(input->rteperminfos);
		}
		input->rtable = lappend(input->rtable, r);
		ref = makeNode(RangeTblRef);
		ref->rtindex = j.input_index[i] = list_length(input->rtable);
		input->jointree->fromlist = lappend(input->jointree->fromlist, ref);
	}
	foreach(lc, quals)
	{
		Node *n = lfirst(lc);
		Bitmapset *used = pull_varnos(NULL, n);

		if (used && bms_is_subset(used, j.members))
			inside = lappend(inside, copyObject(n));
		else
			outside = lappend(outside, n);
	}
	for (int i = -1; (i = bms_next_member(j.members, i)) >= 0;)
		ChangeVarNodes((Node *) inside, i, j.input_index[i], 0);
	input->jointree->quals = (Node *) make_ands_explicit(inside);
	j.result_index = list_length(q->rtable) + 1;
	foreach(lc, q->jointree->fromlist)
		if (!bms_is_member(lfirst_node(RangeTblRef, lc)->rtindex, j.members))
			from = lappend(from, lfirst(lc));
	ref = makeNode(RangeTblRef);
	ref->rtindex = j.result_index;
	q->jointree = makeFromExpr(lcons(ref, from), (Node *) make_ands_explicit(outside));
	q = query_tree_mutator(q, project_member, &j, QTW_IGNORE_RC_SUBQUERIES);
	parent->ctequery = (Node *) q;
	cte->ctematerialized = CTEMaterializeAlways;
	cte->ctequery = (Node *) input;
	cte->cterefcount = 1;
	cte->location = -1;
	if (!input->targetList)
		input->targetList = list_make1(makeTargetEntry((Expr *) makeBoolConst(true, false),
													  1, pstrdup("matched"), false));
	foreach(lc, input->targetList)
	{
		TargetEntry *t = lfirst_node(TargetEntry, lc);

		cte->ctecolnames = lappend(cte->ctecolnames, makeString(t->resname));
		cte->ctecoltypes = lappend_oid(cte->ctecoltypes, exprType((Node *) t->expr));
		cte->ctecoltypmods = lappend_int(cte->ctecoltypmods, exprTypmod((Node *) t->expr));
		cte->ctecolcollations = lappend_oid(cte->ctecolcollations, exprCollation((Node *) t->expr));
	}
	result = makeNode(RangeTblEntry);
	result->rtekind = RTE_CTE;
	result->ctename = cte->ctename;
	result->ctelevelsup = 1;
	result->coltypes = cte->ctecoltypes;
	result->coltypmods = cte->ctecoltypmods;
	result->colcollations = cte->ctecolcollations;
	result->eref = makeAlias(cte->ctename, copyObject(cte->ctecolnames));
	result->inFromCl = true;
	q->rtable = lappend(q->rtable, result);

	/* Move, rather than duplicate, the four range entries and their ACLs.
	 * In particular the grouped domain still has exactly one CTE reference. */
	foreach(lc, q->rtable)
	{
		int old = foreach_current_index(lc) + 1;
		RangeTblEntry *r = lfirst_node(RangeTblEntry, lc);

		if (bms_is_member(old, j.members))
			continue;
		rtable = lappend(rtable, r);
		if (r->perminfoindex)
		{
			permissions = lappend(permissions, getRTEPermissionInfo(q->rteperminfos, r));
			r->perminfoindex = list_length(permissions);
		}
		if (old != list_length(rtable))
			ChangeVarNodes((Node *) q, old, list_length(rtable), 0);
	}
	q->rtable = rtable;
	q->rteperminfos = permissions;
	return cte;
}

/* Two aliases of a calendar or other dimension can join fact streams on
 * a coarser attribute than their individual dimension keys. Restrict the
 * other alias to the actual coarse keys of the filtered alias. This also
 * handles periods crossing the boundary of the filtered attribute. */
static int
fact_neighbor(List *edges, int dim, AttrNumber coarse)
{
	int fact = 0;
	ListCell *lc;

	foreach(lc, edges)
	{
		Var *a, *b, *v;
		if (!join_keys(lfirst(lc), &a, &b) || (a->varno != dim && b->varno != dim))
			continue;
		v = a->varno == dim ? a : b;
		if (v->varattno == coarse)
			continue;
		if (fact && fact != (v == a ? b : a)->varno)
			return 0;
		fact = (v == a ? b : a)->varno;
	}
	return fact;
}

static bool
inner_edges(Node *n, List **edges)
{
	JoinExpr *j;
	if (IsA(n, RangeTblRef))
		return true;
	if (!IsA(n, JoinExpr))
		return false;
	j = (JoinExpr *) n;
	if (j->jointype != JOIN_INNER || !inner_edges(j->larg, edges) || !inner_edges(j->rarg, edges))
		return false;
	*edges = list_concat(*edges, make_ands_implicit((Expr *) j->quals));
	return true;
}

static void
restrict_dimension_peer(Query *q)
{
	List *edges = NIL, *quals;
	ListCell *lc;
	Node *tree;

	if (!q->hasAggs || q->hasRowSecurity || q->hasSubLinks || q->setOperations ||
		q->cteList || q->rowMarks || !q->jointree || list_length(q->jointree->fromlist) != 1)
		return;
	tree = linitial(q->jointree->fromlist);
	while (IsA(tree, JoinExpr) && ((JoinExpr *) tree)->jointype == JOIN_LEFT)
		tree = ((JoinExpr *) tree)->larg;
	if (!inner_edges(tree, &edges) || list_length(edges) < 3)
		return;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	foreach(lc, quals)
	{
		Var *a, *b;
		RangeTblEntry *r, *peer;
		ListCell *fc;
		int left, right;
		bool linked = false;

		if (!join_keys(lfirst(lc), &a, &b) || a->varattno != b->varattno ||
			a->varnullingrels || b->varnullingrels)
			continue;
		r = rt_fetch(a->varno, q->rtable);
		peer = rt_fetch(b->varno, q->rtable);
		if (r->rtekind != RTE_RELATION || peer->rtekind != RTE_RELATION ||
			r->relkind != RELKIND_RELATION || r->relid != peer->relid || !r->perminfoindex || !peer->perminfoindex ||
			r->inh != peer->inh || (r->inh && has_subclass(r->relid)) ||
			r->tablesample || peer->tablesample || r->securityQuals || peer->securityQuals)
			continue;
		left = fact_neighbor(edges, a->varno, a->varattno);
		right = fact_neighbor(edges, b->varno, b->varattno);
		if (!left || !right || left == right)
			continue;
		foreach(fc, edges)
		{
			Var *x, *y;
			if (join_keys(lfirst(fc), &x, &y) &&
				((x->varno == left && y->varno == right) || (y->varno == left && x->varno == right)))
				linked = true;
		}
		if (!linked)
			continue;
		foreach(fc, quals)
		{
			Node *n = lfirst(fc);
			int id;
			Var *src, *dst, *key;
			Relation rel;
			bool selective;
			Query *domain;
			RangeTblRef *ref;
			RangeTblEntry *input;
			SubLink *link;
			Param *param;
			Node *filter;

			if (!bms_get_singleton_member(pull_varnos(NULL, n), &id) ||
				(id != a->varno && id != b->varno))
				continue;
			rel = table_open(r->relid, NoLock);
			selective = selective_filter(q, n, id, rel->rd_rel->reltuples, 4);
			table_close(rel, NoLock);
			if (!selective || contain_volatile_functions(n))
				continue;
			src = id == a->varno ? a : b;
			dst = id == a->varno ? b : a;
			domain = makeNode(Query);
			domain->commandType = CMD_SELECT;
			domain->querySource = QSRC_ORIGINAL;
			domain->canSetTag = true;
			input = copyObject(rt_fetch(id, q->rtable));
			domain->rteperminfos = list_make1(copyObject(getRTEPermissionInfo(q->rteperminfos, input)));
			input->perminfoindex = 1;
			domain->rtable = list_make1(input);
			ref = makeNode(RangeTblRef);
			ref->rtindex = 1;
			filter = copyObject(n);
			ChangeVarNodes(filter, id, 1, 0);
			domain->jointree = makeFromExpr(list_make1(ref), filter);
			key = copyObject(src);
			key->varno = key->varnosyn = 1;
			key->varattnosyn = key->varattno;
			domain->targetList = list_make1(makeTargetEntry((Expr *) key, 1, pstrdup("k"), false));
			param = makeNode(Param);
			param->paramkind = PARAM_SUBLINK;
			param->paramid = 1;
			param->paramtype = key->vartype;
			param->paramtypmod = key->vartypmod;
			param->location = -1;
			link = makeNode(SubLink);
			link->subLinkType = ANY_SUBLINK;
			link->subselect = (Node *) domain;
			link->testexpr = (Node *) make_opclause(lfirst_node(OpExpr, lc)->opno, BOOLOID,
											false, (Expr *) copyObject(dst), (Expr *) param, InvalidOid, InvalidOid);
			link->location = -1;
			q->jointree->quals = (Node *) make_ands_explicit(lappend(quals, link));
			q->hasSubLinks = true;
			return;
		}
	}
}

/* A selective dimension behind a filtered order/header can reject most
 * detail rows. Make the aggregate depend on the join only if building the
 * detail groups first could exhaust work_mem. On an inner equijoin the
 * key comparison is true for every surviving row, including with NULLs. */
static void
aggregate_after_join(Query *q)
{
	List *quals;
	ListCell *lc;
	Aggref *sum = NULL;
	TargetEntry *arg;
	int fact;
	double rows[MAX_JOIN_INPUTS + 1] = {0};
	Bitmapset *restricted = NULL, *selective = NULL;
	RangeTblEntry *group;
	Node *match = NULL;

	if (!q->hasAggs || !q->hasGroupRTE || q->hasSubLinks || q->hasRowSecurity ||
		q->cteList || q->setOperations || q->groupingSets || q->havingQual ||
		q->windowClause || q->rowMarks || !q->limitCount || !q->sortClause ||
		!q->jointree || list_length(q->jointree->fromlist) < 3 ||
		list_length(q->rtable) > MAX_JOIN_INPUTS)
		return;
	foreach(lc, q->targetList)
	{
		Expr *e = lfirst_node(TargetEntry, lc)->expr;

		if (IsA(e, Var))
			continue;
		if (sum || !IsA(e, Aggref))
			return;
		sum = (Aggref *) e;
	}
	if (!sum || sum->aggfnoid != F_SUM_NUMERIC || list_length(sum->args) != 1 ||
		sum->agglevelsup || sum->aggdistinct || sum->aggorder || sum->aggfilter)
		return;
	arg = linitial_node(TargetEntry, sum->args);
	if (!IsA(arg->expr, OpExpr) ||
		!bms_get_singleton_member(pull_varnos(NULL, (Node *) arg->expr), &fact))
		return;
	group = llast_node(RangeTblEntry, q->rtable);
	if (group->rtekind != RTE_GROUP)
		return;
	foreach(lc, q->jointree->fromlist)
	{
		RangeTblRef *ref = lfirst(lc);
		RangeTblEntry *r;
		Relation rel;

		if (!IsA(ref, RangeTblRef))
			return;
		r = rt_fetch(ref->rtindex, q->rtable);
		if (r->rtekind != RTE_RELATION || r->relkind != RELKIND_RELATION ||
			r->tablesample || r->securityQuals || (r->inh && has_subclass(r->relid)))
			return;
		rel = table_open(r->relid, NoLock);
		rows[ref->rtindex] = rel->rd_rel->reltuples;
		table_close(rel, NoLock);
	}
	if (rows[fact] * sizeof(Datum) <= work_mem * 1024.0)
		return;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	foreach(lc, quals)
	{
		Node *n = lfirst(lc);
		int id;

		if (IsA(n, OpExpr) && bms_get_singleton_member(pull_varnos(NULL, n), &id))
		{
			restricted = bms_add_member(restricted, id);
			if (selective_filter(q, n, id, rows[id], 4))
				selective = bms_add_member(selective, id);
		}
	}
	foreach(lc, quals)
	{
		Var *a, *b, *key;
		int header;
		ListCell *jc;

		if (!join_keys(lfirst(lc), &a, &b) || (a->varno != fact && b->varno != fact))
			continue;
		key = a->varno == fact ? a : b;
		header = key == a ? b->varno : a->varno;
		if (!list_member(group->groupexprs, key) || !bms_is_member(header, restricted) ||
			rows[header] <= 0 || rows[fact] < 2 * rows[header])
			continue;
		foreach(jc, quals)
		{
			Var *l, *r;
			int dim;

			if (!join_keys(lfirst(jc), &l, &r) || (l->varno != header && r->varno != header))
				continue;
			dim = l->varno == header ? r->varno : l->varno;
			if (dim != fact && bms_is_member(dim, selective) && rows[dim] > 0 &&
				rows[dim] < rows[header])
				match = lfirst(lc);
		}
	}
	if (match)
	{
		CaseExpr *e = makeNode(CaseExpr);
		CaseWhen *w = makeNode(CaseWhen);

		w->expr = (Expr *) copyObject(match);
		w->result = arg->expr;
		w->location = -1;
		e->args = list_make1(w);
		e->casetype = NUMERICOID;
		e->defresult = (Expr *) makeNullConst(NUMERICOID, -1, InvalidOid);
		e->location = -1;
		arg->expr = (Expr *) e;
	}
}

void
vexec_split_fact_join(Query *root)
{
	ListCell *lc;

	if (root->commandType == CMD_SELECT)
	{
		aggregate_after_join(root);
		restrict_dimension_peer(root);
	}
	if (root->commandType != CMD_SELECT || root->hasRecursive || root->hasModifyingCTE ||
		root->hasRowSecurity || list_length(root->cteList) < 2)
		return;
	foreach(lc, root->cteList)
	{
		CommonTableExpr *cte = split_join(root, lfirst_node(CommonTableExpr, lc));

		if (cte)
		{
			root->cteList = list_insert_nth(root->cteList, foreach_current_index(lc), cte);
			return;
		}
	}
}

/*
 * In a duplicate-insensitive aggregate, a bridge B joined to a filtered
 * dimension D can contribute just the set of matching keys. A single key
 * may have equality edges to several facts. Keep ALL these edges, so no
 * inference about transitive clauses, nullability or foreign keys is needed.
 */
static bool
set_target(TargetEntry *tle)
{
	Aggref *a;
	Node *arg;

	if (tle->resjunk || !IsA(tle->expr, Aggref))
		return false;
	a = (Aggref *) tle->expr;
	if (a->agglevelsup || a->aggfilter || a->aggorder || a->aggdirectargs ||
		list_length(a->args) != 1)
		return false;
	arg = (Node *) linitial_node(TargetEntry, a->args)->expr;
	if (!shape_var(arg) || !shape_type(arg))
		return false;
	switch (a->aggfnoid)
	{
		case F_MIN_INT2: case F_MIN_INT4: case F_MIN_INT8:
		case F_MAX_INT2: case F_MAX_INT4: case F_MAX_INT8:
		case F_MIN_TEXT: case F_MAX_TEXT: case F_MIN_DATE: case F_MAX_DATE:
			return true;
		case F_COUNT_ANY:
			return a->aggdistinct != NIL;
		default:
			return false;
	}
}

static bool
unsafe_restriction(Node *n, void *context)
{
	if (!n || IsA(n, Const))
		return false;
	if (IsA(n, Var))
		return !shape_var(n) || !shape_type(n);
	if (IsA(n, OpExpr))
	{
		OpExpr *op = (OpExpr *) n;

		if (op->opno >= FirstNormalObjectId || list_length(op->args) != 2 ||
			(op->opresulttype != BOOLOID) ||
			(get_opcode(op->opno) != F_TEXTLIKE && get_opcode(op->opno) != F_TEXTNLIKE &&
			 get_op_index_interpretation(op->opno) == NIL))
			return true;
	}
	else if (!IsA(n, BoolExpr) && !IsA(n, RelabelType) && !IsA(n, NullTest))
		return true;
	return expression_tree_walker(n, unsafe_restriction, context);
}

/* Number the two inputs in ascending order, so ChangeVarNodes cannot
 * accidentally renumber a Var twice. Retain the original column grants. */
static Query *
filtered_keys(Query *q, int dim, Var *key, List *quals)
{
	Query *keys = makeNode(Query);
	SortGroupClause *sort = makeNode(SortGroupClause);
	int ids[2] = {Min(key->varno, dim), Max(key->varno, dim)};

	keys->commandType = CMD_SELECT;
	keys->querySource = QSRC_ORIGINAL;
	keys->canSetTag = true;
	keys->jointree = makeFromExpr(list_make2(shape_ref(1), shape_ref(2)),
								 (Node *) make_ands_explicit(copyObject(quals)));
	shape_column(keys, (Expr *) key);
	for (int i = 0; i < 2; ++i)
	{
		RangeTblEntry *r = copyObject(rt_fetch(ids[i], q->rtable));
		RTEPermissionInfo *perm = getRTEPermissionInfo(q->rteperminfos, r);

		r->perminfoindex = i + 1;
		keys->rtable = lappend(keys->rtable, r);
		keys->rteperminfos = lappend(keys->rteperminfos, copyObject(perm));
		ChangeVarNodes((Node *) keys->jointree->quals, ids[i], i + 1, 0);
		ChangeVarNodes((Node *) keys->targetList, ids[i], i + 1, 0);
	}
	sort->tleSortGroupRef = 1;
	get_sort_group_operators(key->vartype, true, true, false,
							 &sort->sortop, &sort->eqop, NULL, &sort->hashable);
	linitial_node(TargetEntry, keys->targetList)->ressortgroupref = 1;
	keys->distinctClause = list_make1(sort);
	return keys;
}

/*
 * For MIN/MAX over one leaf of an inner join, only the existence of
 * a match matters. Reduce the remaining graph to distinct joining keys,
 * then the bridge to distinct leaf keys. Keep every equality, including
 * cycles: if B.x = D.x AND B.x = E.x, retain D.x = E.x inside the first
 * set and join B.x to the projected D.x outside. Both are strict.
 */
static Query *
distinct_keys(Query *q, List *from, List *quals, Var *key)
{
	Query *rows = shape_rows(q);
	SortGroupClause *sort = makeNode(SortGroupClause);

	rows->jointree = makeFromExpr(from, (Node *) make_ands_explicit(quals));
	shape_column(rows, (Expr *) key);
	sort->tleSortGroupRef = 1;
	get_sort_group_operators(key->vartype, true, true, false,
							 &sort->sortop, &sort->eqop, NULL, &sort->hashable);
	linitial_node(TargetEntry, rows->targetList)->ressortgroupref = 1;
	rows->distinctClause = list_make1(sort);
	return rows;
}

static OpExpr *
key_link(OpExpr *op, Var *replace, Index subquery)
{
	OpExpr *link = copyObject(op);
	Var *key = replace == linitial(op->args) ? linitial(link->args) : lsecond(link->args);

	key->varno = key->varnosyn = subquery;
	key->varattno = key->varattnosyn = 1;
	return link;
}

/* A custom plan can see the constant text in a dimension equality or
 * leaf LIKE. Fold only the parameter, never a user expression. Work on
 * the private qual list so a declined rewrite leaves the query intact. */
static List *
bridge_bindings(List *quals, PlannerGlobal *glob)
{
	PlannerInfo root = {.glob = glob};
	List	   *bindings = NIL;
	ListCell   *lc;

	if (!glob->boundParams || glob->boundParams->paramFetch ||
		glob->boundParams->paramCompile)
		return NIL;
	foreach(lc, quals)
	{
		OpExpr	   *op = lfirst(lc);
		Node	   *value;

		if (!IsA(op, OpExpr) || list_length(op->args) != 2 ||
			!IsA(lsecond(op->args), Param) ||
			lsecond_node(Param, op->args)->paramtype != TEXTOID)
			continue;
		value = eval_const_expressions(&root, lsecond(op->args));
		if (!IsA(value, Const) || ((Const *) value)->constisnull)
			continue;
		op = copyObject(op);
		lsecond(op->args) = value;
		lfirst(lc) = op;
		bindings = lappend(bindings, value);
	}
	return bindings;
}

static void
reduce_bridge(Query *q, List *quals, List *from, Bitmapset *outputs,
			  VexecPlanState *ps, PlannerGlobal *glob)
{
	int leaf;
	int sub = list_length(q->rtable) + 1;
	Var *fk = NULL, *key = NULL, *source = NULL;
	OpExpr *edge = NULL, *join = NULL;
	List *inner = NIL, *outer = NIL, *rest = NIL;
	List *bindings;
	double rows[MAX_JOIN_INPUTS] = {0};
	bool selective = false;
	Query *domain, *matches;

	if (!bms_get_singleton_member(outputs, &leaf))
		return;
	/* vexec_inner_from accepted only unaliased INNER JOIN ... ON. Its
	 * join entries occupy range table slots but are not extra inputs.
	 * Preserve the numbering and permission records in both copies. */
	foreach_ptr(RangeTblEntry, r, q->rtable)
		if (r->rtekind != RTE_JOIN && !shape_base_input(q, r))
			return;
	foreach_ptr(TargetEntry, tle, q->targetList)
		if (((Aggref *) tle->expr)->aggfnoid == F_COUNT_ANY)
			return;
	foreach_ptr(RangeTblRef, ref, from)
	{
		RangeTblEntry *r = rt_fetch(ref->rtindex, q->rtable);
		Relation rel;

		if (r->rtekind != RTE_RELATION || (r->inh && has_subclass(r->relid)) ||
			get_rel_relam(r->relid) != HEAP_TABLE_AM_OID)
			return;
		rel = table_open(r->relid, NoLock);
		rows[ref->rtindex] = rel->rd_rel->reltuples;
		table_close(rel, NoLock);
	}
	bindings = bridge_bindings(quals, glob);
	foreach_ptr(Node, n, quals)
	{
		Var *a, *b;

		if (unsafe_restriction(n, NULL) || !IsA(n, OpExpr))
			return;
		if (bms_is_member(leaf, pull_varnos(NULL, n)))
		{
			if (join_keys(n, &a, &b))
			{
				if (edge || a->varno == b->varno)
					return;
				edge = (OpExpr *) n;
				fk = a->varno == leaf ? b : a;
			}
			else if (bms_equal(outputs, pull_varnos(NULL, n)) &&
					 (get_opcode(((OpExpr *) n)->opno) == F_TEXTLIKE ||
					  get_opcode(((OpExpr *) n)->opno) == F_TEXTNLIKE))
				outer = lappend(outer, n);
			else
				return;
		}
	}
	if (!fk || rows[leaf] < 100000 || !vexec_repeated_key(q, fk, rows[fk->varno], 4))
		return;
	foreach_ptr(Node, n, quals)
	{
		Bitmapset *rels = pull_varnos(NULL, n);
		Var *a, *b;
		int dim;

		if (bms_is_member(leaf, rels))
			continue;
		if (bms_is_member(fk->varno, rels))
		{
			Var *v, *other;
			OpExpr *op;

			if (!join_keys(n, &a, &b) || a->varno == b->varno)
				return;
			v = a->varno == fk->varno ? a : b;
			other = v == a ? b : a;
			if (!key)
			{
				key = v;
				source = other;
				join = (OpExpr *) n;
				continue;
			}
			if (v->varattno != key->varattno)
				return;
			op = copyObject((OpExpr *) n);
			op->args = list_make2(copyObject(source), copyObject(other));
			n = (Node *) op;
		}
		else if (!join_keys(n, &a, &b))
		{
			/* A narrow range on a fact key favors direct index probes. */
			if (!bms_get_singleton_member(rels, &dim) ||
				get_opcode(((OpExpr *) n)->opno) != F_TEXTEQ)
				return;
			if (selective_filter(q, n, dim, rows[dim], 256))
				selective = true;
		}
		inner = lappend(inner, n);
	}
	if (!selective || !key || key->varattno == fk->varattno ||
		!vexec_repeated_key(q, key, rows[key->varno], 8))
		return;
	foreach_ptr(RangeTblRef, ref, from)
		if (ref->rtindex != leaf && ref->rtindex != fk->varno)
			rest = lappend(rest, ref);

	/* Key the sample on the original tree, before either DISTINCT. */
	if (!vexec_enable_robust_transfer && !vexec_bridge_plan(q, bindings, ps, leaf))
		return;
	domain = distinct_keys(q, rest, inner, source);
	matches = distinct_keys(q, list_make2(shape_ref(fk->varno), shape_ref(sub)),
							list_make1(key_link(join, source, sub)), fk);
	matches->rtable = lappend(matches->rtable, shape_subquery(domain, "vexec_domain"));
	q->rtable = lappend(q->rtable, shape_subquery(matches, "vexec_matches"));
	outer = lappend(outer, key_link(edge, fk, sub));
	q->jointree = makeFromExpr(list_make2(shape_ref(leaf), shape_ref(sub)),
							   (Node *) make_ands_explicit(outer));
}

void
vexec_filter_bridge(Query *q, VexecPlanState *ps, PlannerGlobal *glob)
{
	List *from = NIL, *quals, *keep = NIL, *outer = NIL;
	Node *filter = NULL, *link = NULL;
	Bitmapset *outputs;
	Var *fk = NULL, *key = NULL;
	int dim = 0;
	int keyrel = list_length(q->rtable) + 1;
	double rows[MAX_JOIN_INPUTS] = {0};
	bool fanout = false;
	const GpCoreApi *core;

	if (!vexec_enable_join_filter || !q->hasAggs || keyrel < 5 || keyrel > MAX_JOIN_INPUTS ||
		!shape_plain(q) || q->groupClause || q->hasGroupRTE || q->havingQual || q->hasSubLinks ||
		q->cteList || q->setOperations || q->windowClause || q->distinctClause ||
		q->limitCount || q->limitOffset || q->sortClause)
		return;
	foreach_ptr(TargetEntry, tle, q->targetList)
		if (!set_target(tle))
			return;
	/* Appending ON clauses must not mutate the original WHERE list when
	 * we keep the original tree for the first execution or decline it. */
	quals = list_copy(make_ands_implicit((Expr *) q->jointree->quals));
	foreach_ptr(Node, n, q->jointree->fromlist)
		if (!vexec_inner_from(n, NULL, &from, &quals))
			return;
	foreach_ptr(Node, n, quals)
	{
		if (IsA(n, ScalarArrayOpExpr))
		{
			if (filter || !bms_get_singleton_member(pull_varnos(NULL, n), &dim))
				return;
			filter = n;
		}
	}
	if (list_length(from) < 4 || (!filter &&
		(vexec_mode != VEXEC_MODE_AUTO ||
		 (!vexec_enable_robust_transfer && !vexec_enable_bridge_feedback))))
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	outputs = pull_varnos(NULL, (Node *) q->targetList);
	if (!filter)
	{
		reduce_bridge(q, quals, from, outputs, ps, glob);
		return;
	}
	if (bms_is_member(dim, outputs))
		return;
	foreach_ptr(RangeTblRef, ref, from)
	{
		RangeTblEntry *r = rt_fetch(ref->rtindex, q->rtable);

		if (r->rtekind != RTE_RELATION || r->relkind != RELKIND_RELATION || r->tablesample ||
			r->securityQuals || r->lateral || !r->perminfoindex || (r->inh && has_subclass(r->relid)) ||
			get_rel_relam(r->relid) != HEAP_TABLE_AM_OID)
			return;
		{
			Relation rel = table_open(r->relid, NoLock);

			rows[ref->rtindex] = rel->rd_rel->reltuples;
			table_close(rel, NoLock);
		}
	}
	if (rows[dim] <= 0 || !selective_filter(q, filter, dim, rows[dim], 256))
		return;
	foreach_ptr(Node, n, quals)
	{
		Var *a, *b;

		if (n == filter)
			continue;
		if (unsafe_restriction(n, NULL))
			return;
		if (bms_is_member(dim, pull_varnos(NULL, n)))
		{
			if (link || !join_keys(n, &a, &b))
				return;
			fk = a->varno == dim ? b : a;
			link = n;
		}
	}
	if (!fk || bms_is_member(fk->varno, outputs))
		return;
	foreach_ptr(Node, n, quals)
	{
		if (n == filter || n == link)
			continue;
		if (bms_is_member(fk->varno, pull_varnos(NULL, n)))
		{
			Var *a, *b, *v;
			OpExpr *op;

			if (!join_keys(n, &a, &b))
				return;
			v = a->varno == fk->varno ? a : b;
			if (v->varattno == fk->varattno || (key && key->varattno != v->varattno))
				return;
			key = v;
			v = v == a ? b : a;
			if (!fanout && vexec_repeated_key(q, v, rows[v->varno], 8))
				fanout = true;
			op = copyObject((OpExpr *) n);
			v = a == key ? linitial_node(Var, op->args) : lsecond_node(Var, op->args);
			v->varno = v->varnosyn = keyrel;
			v->varattno = v->varattnosyn = 1;
			n = (Node *) op;
		}
		outer = lappend(outer, n);
	}
	/* Deduplication costs more than direct probes for low fanout joins.
	 * Demand a many-to-many edge before fencing the join order. */
	if (!key || !fanout || !vexec_repeated_key(q, key, rows[key->varno], 8))
		return;
	foreach_ptr(RangeTblRef, ref, from)
	{
		if (ref->rtindex == key->varno)
			keep = lappend(keep, shape_ref(keyrel));
		else if (ref->rtindex != dim)
			keep = lappend(keep, ref);
	}
	q->rtable = lappend(q->rtable, shape_subquery(filtered_keys(q, dim, key, list_make2(filter, link)),
												 "vexec_matching_keys"));
	q->jointree = makeFromExpr(keep, (Node *) make_ands_explicit(outer));
}
