/* SPDX-License-Identifier: Apache-2.0 */
/* Restrict a correlated whole-key average to the dimension keys in demand. */
#include "postgres.h"

#include "access/table.h"
#include "access/transam.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_oper.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/typcache.h"

#include "plan/plan.h"

static bool
plain_table(RangeTblEntry *rte)
{
	return rte->rtekind == RTE_RELATION && rte->relkind == RELKIND_RELATION &&
		rte->perminfoindex && !rte->tablesample && !rte->securityQuals &&
		!rte->lateral && !(rte->inh && has_subclass(rte->relid));
}

static bool
column(Node *n, Index levelsup)
{
	return n && IsA(n, Var) && ((Var *) n)->varlevelsup == levelsup &&
		((Var *) n)->varattno > 0 && !((Var *) n)->varnullingrels;
}

static bool
integer_equality(Node *n)
{
	OpExpr *op = (OpExpr *) n;
	Oid fn;

	if (!n || !IsA(n, OpExpr) || op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
		return false;
	fn = get_opcode(op->opno);
	return fn == F_INT2EQ || fn == F_INT4EQ || fn == F_INT8EQ;
}

static Var *
at_input(Var *v, int index)
{
	Var *result = copyObject(v);

	result->varno = result->varnosyn = index;
	result->varattnosyn = v->varattno;
	result->varlevelsup = 0;
	return result;
}

static Query *
scan_query(Query *owner, int index)
{
	Query *q = makeNode(Query);
	RangeTblEntry *rte = copyObject(rt_fetch(index, owner->rtable));
	RangeTblRef *ref = makeNode(RangeTblRef);

	q->commandType = CMD_SELECT;
	q->querySource = QSRC_ORIGINAL;
	q->canSetTag = true;
	q->rteperminfos = list_make1(copyObject(getRTEPermissionInfo(owner->rteperminfos, rte)));
	ref->rtindex = rte->perminfoindex = 1;
	q->rtable = list_make1(rte);
	q->jointree = makeFromExpr(list_make1(ref), NULL);
	return q;
}

static SubLink *
key_membership(Query *keys, Var *key, Oid eqop)
{
	SubLink *link = makeNode(SubLink);
	Param *p = makeNode(Param);

	p->paramkind = PARAM_SUBLINK;
	p->paramid = 1;
	p->paramtype = key->vartype;
	p->paramtypmod = -1;
	p->location = -1;
	link->subLinkType = ANY_SUBLINK;
	link->testexpr = (Node *) make_opclause(eqop, BOOLOID, false, (Expr *) key,
										  (Expr *) p, InvalidOid, InvalidOid);
	link->subselect = (Node *) keys;
	link->location = -1;
	return link;
}

/* Keep attribute numbers stable above the new subquery, including holes left
 * by DROP COLUMN. Only project columns the original query read. */
static List *
scan_targets(Relation rel, Bitmapset *selected)
{
	TupleDesc desc = RelationGetDescr(rel);
	List *targets = NIL;

	for (int i = 1; i <= desc->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i - 1);
		Expr *e;

		if (a->attisdropped)
			e = (Expr *) makeNullConst(INT4OID, -1, InvalidOid);
		else if (bms_is_member(i - FirstLowInvalidHeapAttributeNumber, selected))
			e = (Expr *) makeVar(1, i, a->atttypid, a->atttypmod, a->attcollation, 0);
		else
			e = (Expr *) makeNullConst(a->atttypid, a->atttypmod, a->attcollation);
		targets = lappend(targets, makeTargetEntry(e, i, pstrdup(NameStr(a->attname)), false));
	}
	return targets;
}

static void
replace_scan(Query *root, int index, Query *sub, const char *extra)
{
	RangeTblEntry *old = rt_fetch(index, root->rtable);
	RangeTblEntry *rte = makeNode(RangeTblEntry);

	rte->rtekind = RTE_SUBQUERY;
	rte->subquery = sub;
	rte->alias = old->alias;
	rte->eref = copyObject(old->eref);
	rte->eref->colnames = lappend(rte->eref->colnames, makeString(pstrdup(extra)));
	rte->inFromCl = true;
	lfirst(list_nth_cell(root->rtable, index - 1)) = rte;
}

static bool
only_user_columns(RTEPermissionInfo *perm)
{
	int first = bms_next_member(perm->selectedCols, -1);

	return first > -FirstLowInvalidHeapAttributeNumber;
}

/* Only duplicate a simple built-in dimension restriction. */
static bool
dimension_filter(Node *n, Index dim)
{
	OpExpr *op = (OpExpr *) n;
	Node *a, *b;

	if (!IsA(n, OpExpr) || op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
		return false;
	a = linitial(op->args);
	b = lsecond(op->args);
	if (IsA(a, RelabelType))
		a = (Node *) ((RelabelType *) a)->arg;
	return column(a, 0) && ((Var *) a)->varno == dim && IsA(b, Const) &&
		!((Const *) b)->constisnull &&
		op->opno == lookup_type_cache(exprType(linitial(op->args)), TYPECACHE_EQ_OPR)->eq_opr;
}

static void
partition_average(Query *root, List *quals, OpExpr *predicate, SubLink *link)
{
	Query *sub = castNode(Query, link->subselect);
	Expr *threshold;
	Aggref *avg;
	Var *quantity, *factkey, *dimkey;
	RangeTblEntry *inner, *fact, *dim;
	OpExpr *correlation;
	Query *windowed, *keys;
	Relation rel, dimension;
	WindowClause *wc;
	WindowFunc *wf;
	SortGroupClause *sort;
	TargetEntry *out;
	RTEPermissionInfo *perm;
	List *filters = NIL;
	ListCell *lc;
	int factno, dimno, output;
	bool joined = false;

	if (!sub->hasAggs || sub->hasSubLinks || sub->hasRowSecurity || sub->cteList ||
		sub->groupClause || sub->groupingSets || sub->havingQual || sub->windowClause ||
		sub->sortClause || sub->distinctClause || sub->limitCount || sub->limitOffset ||
		sub->setOperations || sub->rowMarks || sub->hasTargetSRFs ||
		list_length(sub->targetList) != 1 || list_length(sub->rtable) != 1 ||
		!sub->jointree || list_length(sub->jointree->fromlist) != 1 ||
		!IsA(linitial(sub->jointree->fromlist), RangeTblRef) ||
		!integer_equality(sub->jointree->quals))
		return;
	correlation = (OpExpr *) sub->jointree->quals;
	factkey = linitial(correlation->args);
	dimkey = lsecond(correlation->args);
	if (column((Node *) factkey, 1))
	{
		Var *tmp = dimkey;
		dimkey = factkey;
		factkey = tmp;
	}
	if (!column((Node *) factkey, 0) || !column((Node *) dimkey, 1) || factkey->varno != 1)
		return;
	threshold = linitial_node(TargetEntry, sub->targetList)->expr;
	if (IsA(threshold, OpExpr))
	{
		OpExpr *mul = (OpExpr *) threshold;

		if (mul->opno >= FirstNormalObjectId || get_opcode(mul->opno) != F_NUMERIC_MUL ||
			list_length(mul->args) != 2 || !IsA(linitial(mul->args), Const))
			return;
		threshold = lsecond(mul->args);
	}
	if (!IsA(threshold, Aggref))
		return;
	avg = (Aggref *) threshold;
	if ((avg->aggfnoid != F_AVG_NUMERIC && avg->aggfnoid != F_AVG_INT4 &&
		 avg->aggfnoid != F_AVG_INT8 && avg->aggfnoid != F_AVG_INT2) ||
		avg->agglevelsup || avg->aggdistinct || avg->aggorder || avg->aggfilter ||
		list_length(avg->args) != 1)
		return;
	quantity = (Var *) linitial_node(TargetEntry, avg->args)->expr;
	if (!column((Node *) quantity, 0) || quantity->varno != 1)
		return;
	dimno = dimkey->varno;
	factno = dimno == 1 ? 2 : 1;
	inner = rt_fetch(1, sub->rtable);
	fact = rt_fetch(factno, root->rtable);
	dim = rt_fetch(dimno, root->rtable);
	if (!plain_table(fact) || !plain_table(dim) || !plain_table(inner) ||
		fact->relid != inner->relid || fact->inh != inner->inh)
		return;
	perm = getRTEPermissionInfo(root->rteperminfos, fact);
	if (!only_user_columns(perm) || perm->checkAsUser !=
		getRTEPermissionInfo(sub->rteperminfos, inner)->checkAsUser)
		return;
	foreach(lc, quals)
	{
		Node *n = lfirst(lc);

		if (n == (Node *) predicate)
			continue;
		if (integer_equality(n))
		{
			OpExpr *eq = (OpExpr *) n;
			Var *a = linitial(eq->args), *b = lsecond(eq->args);

			if (column((Node *) a, 0) && column((Node *) b, 0))
			{
				if (a->varno == dimno)
				{
					Var *tmp = a;

					a = b;
					b = tmp;
				}
				if (a->varno != factno || b->varno != dimno || a->varattno != factkey->varattno ||
					b->varattno != dimkey->varattno || eq->opno != correlation->opno)
					return;
				joined = true;
				continue;
			}
		}
		if (!dimension_filter(n, dimno))
			return;
		filters = lappend(filters, copyObject(n));
	}
	if (!joined || !filters)
		return;
	rel = table_open(fact->relid, NoLock);
	dimension = table_open(dim->relid, NoLock);
	if (dimension->rd_rel->reltuples <= 0 ||
		rel->rd_rel->reltuples < 2 * dimension->rd_rel->reltuples)
	{
		table_close(dimension, NoLock);
		table_close(rel, NoLock);
		return;
	}
	table_close(dimension, NoLock);

	keys = scan_query(root, dimno);
	ChangeVarNodes((Node *) filters, dimno, 1, 0);
	keys->jointree->quals = (Node *) make_ands_explicit(filters);
	keys->targetList = list_make1(makeTargetEntry((Expr *) at_input(dimkey, 1), 1, pstrdup("k"), false));
	windowed = scan_query(root, factno);
	/* Keep the inner scan's original SELECT privileges as well. */
	linitial_node(RTEPermissionInfo, windowed->rteperminfos)->selectedCols =
		bms_union(perm->selectedCols, getRTEPermissionInfo(sub->rteperminfos, inner)->selectedCols);
	windowed->jointree->quals = (Node *) key_membership(keys, at_input(factkey, 1), correlation->opno);
	windowed->hasSubLinks = true;
	windowed->targetList = scan_targets(rel, perm->selectedCols);
	table_close(rel, NoLock);

	sort = makeNode(SortGroupClause);
	sort->tleSortGroupRef = 1;
	get_sort_group_operators(factkey->vartype, true, true, false, &sort->sortop, &sort->eqop, NULL, &sort->hashable);
	list_nth_node(TargetEntry, windowed->targetList, factkey->varattno - 1)->ressortgroupref = 1;
	wc = makeNode(WindowClause);
	wc->winref = 1;
	wc->partitionClause = list_make1(sort);
	wc->frameOptions = FRAMEOPTION_DEFAULTS;
	windowed->windowClause = list_make1(wc);
	windowed->hasWindowFuncs = true;
	wf = makeNode(WindowFunc);
	wf->winref = 1;
	wf->winagg = true;
	wf->winfnoid = avg->aggfnoid;
	wf->wintype = avg->aggtype;
	wf->args = list_make1(at_input(quantity, 1));
	wf->location = -1;
	output = list_length(windowed->targetList) + 1;
	out = makeTargetEntry((Expr *) wf, output, pstrdup("partition_average"), false);
	windowed->targetList = lappend(windowed->targetList, out);
	replace_scan(root, factno, windowed, out->resname);
	threshold = linitial_node(TargetEntry, sub->targetList)->expr;
	if (IsA(threshold, OpExpr))
		lsecond(((OpExpr *) threshold)->args) = makeVarFromTargetEntry(factno, out);
	else
		threshold = (Expr *) makeVarFromTargetEntry(factno, out);
	lsecond(predicate->args) = threshold;
	root->hasSubLinks = checkExprHasSubLink((Node *) root);
}

void
vexec_rewrite_correlated(Query *root)
{
	List *quals;
	ListCell *lc;

	if (root->commandType != CMD_SELECT || !root->hasSubLinks || root->hasRowSecurity ||
		root->cteList || root->setOperations || root->rowMarks || !root->jointree ||
		list_length(root->rtable) != 2 || list_length(root->jointree->fromlist) != 2)
		return;
	foreach(lc, root->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef))
			return;
	quals = make_ands_implicit((Expr *) root->jointree->quals);
	foreach(lc, quals)
	{
		OpExpr *op = lfirst(lc);
		SubLink *link;

		if (!IsA(op, OpExpr) || list_length(op->args) != 2 ||
			!IsA(lsecond(op->args), SubLink) || !column(strip_implicit_coercions(linitial(op->args)), 0))
			continue;
		link = lsecond(op->args);
		if (link->subLinkType == EXPR_SUBLINK)
			partition_average(root, quals, op, link);
	}
}
