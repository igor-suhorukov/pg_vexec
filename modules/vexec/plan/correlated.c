/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Reuse correlated aggregates across probes with the same keys. */
#include "postgres.h"

#include "access/table.h"
#include "access/transam.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "catalog/pg_proc_d.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "parser/parse_agg.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_oper.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/numeric.h"
#include "utils/rel.h"
#include "utils/typcache.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"
#include "plan/shape.h"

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
	if (extra)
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

/* COUNT(*) over two complementary witnesses can count the qualifying rows
 * per key once. All surviving uses of the fact must depend only on k or x. */
static bool
weighted_qual(Node *n, int fact, AttrNumber key, AttrNumber value)
{
	OpExpr *op = (OpExpr *) n;
	ListCell *lc;

	if (!IsA(op, OpExpr) || op->opno >= FirstNormalObjectId || list_length(op->args) != 2 ||
		op->opresulttype != BOOLOID || !func_strict(get_opcode(op->opno)))
		return false;
	foreach(lc, op->args)
	{
		Node *arg = lfirst(lc);

		if (IsA(arg, RelabelType))
			arg = (Node *) ((RelabelType *) arg)->arg;
		if (IsA(arg, Const))
			continue;
		if (!column(arg, 0) ||
			(((Var *) arg)->varno == fact && ((Var *) arg)->varattno != key &&
			 ((Var *) arg)->varattno != value))
			return false;
	}
	return true;
}

static Query *
analyze_builtin(const char *sql)
{
	ParseState *state = make_parsestate(NULL);
	Query *query;

	state->p_sourcetext = sql;
	query = transformStmt(state, linitial_node(RawStmt, raw_parser(sql, RAW_PARSE_DEFAULT))->stmt);
	free_parsestate(state);
	return query;
}

static void
count_witnesses(Query *root, List *quals)
{
	VexecWitness yes = {0}, no = {0};
	Node *pos = NULL, *neg = NULL, *late;
	TargetEntry *count = NULL, *key, *supplier, *weight;
	List *keep = NIL, *targets;
	ListCell *lc;
	Query *input, *grouped, *total;
	RangeTblEntry *fact;
	Relation rel;
	Oid user = GetUserId();
	Oid extra[] = {F_COUNT_ANY, F_SUM_INT8, F_INT8_NUMERIC};
	int factno;
	bool matched = false;
	const char *ktype, *vtype;

	if (!root->groupClause || root->groupingSets || root->havingQual || root->windowClause ||
		root->hasTargetSRFs || root->distinctClause || root->constraintDeps ||
		checkExprHasSubLink(root->limitCount) || checkExprHasSubLink(root->limitOffset))
		return;
	foreach(lc, quals)
	{
		Node *n = lfirst(lc);

		if (IsA(n, SubLink))
		{
			if (pos || !vexec_match_witness(root, n, false, &yes))
				return;
			pos = n;
		}
		else if (is_notclause(n))
		{
			if (neg || !vexec_match_witness(root, (Node *) get_notclausearg((Expr *) n), true, &no))
				return;
			neg = n;
		}
	}
	if (!pos || !neg || yes.outerkey->varno != no.outerkey->varno ||
		yes.key->varattno != no.key->varattno || yes.value->varattno != no.value->varattno)
		return;
	factno = yes.outerkey->varno;
	fact = rt_fetch(factno, root->rtable);
	foreach(lc, root->rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);

		if (rte->rtekind == RTE_GROUP)
		{
			ListCell *gc;

			foreach(gc, rte->groupexprs)
				if (!column(lfirst(gc), 0) || ((Var *) lfirst(gc))->varno == factno)
					return;
		}
		else if (!plain_table(rte))
			return;
	}
	foreach(lc, root->targetList)
	{
		TargetEntry *t = lfirst_node(TargetEntry, lc);
		Aggref *agg = (Aggref *) t->expr;

		if (column((Node *) t->expr, 0) && ((Var *) t->expr)->varno != factno)
			continue;
		if (!IsA(agg, Aggref) || count || agg->aggfnoid != F_COUNT_ || !agg->aggstar ||
			agg->aggdistinct || agg->aggorder || agg->aggfilter || agg->agglevelsup)
			return;
		count = t;
	}
	if (!count)
		return;
	late = (Node *) copyObject(no.condition);
	ChangeVarNodes(late, 1, factno, 0);
	foreach(lc, quals)
	{
		Node *n = lfirst(lc);

		if (n == pos || n == neg)
			continue;
		if (equal(late, n))
			matched = true;
		else if (weighted_qual(n, factno, yes.key->varattno, yes.value->varattno))
			keep = lappend(keep, n);
		else
			return;
	}
	if (!matched)
		return;
	for (unsigned i = 0; i < lengthof(extra); i++)
		if (object_aclcheck(ProcedureRelationId, extra[i], user, ACL_EXECUTE) != ACLCHECK_OK)
			return;
	if (object_aclcheck(ProcedureRelationId, lookup_type_cache(yes.value->vartype,
			TYPECACHE_EQ_OPR_FINFO)->eq_opr_finfo.fn_oid, user, ACL_EXECUTE) != ACLCHECK_OK ||
		object_aclcheck(ProcedureRelationId, F_COUNT_, user, ACL_EXECUTE) != ACLCHECK_OK)
		return;

	ktype = yes.key->vartype == INT8OID ? "int8" : yes.key->vartype == INT4OID ? "int4" : "int2";
	vtype = yes.value->vartype == INT8OID ? "int8" : yes.value->vartype == INT4OID ? "int4" : "int2";
	grouped = analyze_builtin(psprintf(
		"SELECT k,pg_catalog.min(CASE WHEN late THEN x END),"
		"pg_catalog.count(CASE WHEN late THEN x END) FROM "
		"(SELECT 0::pg_catalog.%s k,0::pg_catalog.%s x,false late) src "
		"WHERE k IS NOT NULL GROUP BY k HAVING pg_catalog.min(x) OPERATOR(pg_catalog.<>) pg_catalog.max(x) "
		"AND pg_catalog.min(CASE WHEN late THEN x END) OPERATOR(pg_catalog.=) "
		"pg_catalog.max(CASE WHEN late THEN x END)", ktype, vtype));
	input = scan_query(root, factno);
	/* Each replaced scan can have a different set of column privileges. */
	for (int i = 0; i < 2; i++)
	{
		SubLink *link = (SubLink *) (i ? (Node *) get_notclausearg((Expr *) neg) : pos);
		Query *q = castNode(Query, link->subselect);
		RTEPermissionInfo *p = linitial_node(RTEPermissionInfo, input->rteperminfos);

		p->selectedCols = bms_union(p->selectedCols,
			getRTEPermissionInfo(q->rteperminfos, rt_fetch(1, q->rtable))->selectedCols);
	}
	input->targetList = list_make3(makeTargetEntry((Expr *) yes.key, 1, pstrdup("k"), false),
		makeTargetEntry((Expr *) yes.value, 2, pstrdup("x"), false),
		makeTargetEntry((Expr *) no.condition, 3, pstrdup("late"), false));
	rt_fetch(1, grouped->rtable)->subquery = input;
	key = linitial_node(TargetEntry, grouped->targetList);
	supplier = lsecond_node(TargetEntry, grouped->targetList);
	weight = lthird_node(TargetEntry, grouped->targetList);
	rel = table_open(fact->relid, NoLock);
	targets = scan_targets(rel, NULL);
	table_close(rel, NoLock);
	key->resno = yes.key->varattno;
	supplier->resno = yes.value->varattno;
	lfirst(list_nth_cell(targets, key->resno - 1)) = key;
	lfirst(list_nth_cell(targets, supplier->resno - 1)) = supplier;
	weight->resno = list_length(targets) + 1;
	weight->resname = pstrdup("witness_count");
	grouped->targetList = lappend(targets, weight);
	replace_scan(root, factno, grouped, weight->resname);
	total = analyze_builtin("SELECT pg_catalog.sum(n)::pg_catalog.int8 "
							"FROM (SELECT 0::pg_catalog.int8 AS n) src");
	count->expr = linitial_node(TargetEntry, total->targetList)->expr;
	{
		FuncExpr *cast = castNode(FuncExpr, count->expr);
		Aggref *sum = linitial_node(Aggref, cast->args);

		linitial_node(TargetEntry, sum->args)->expr = (Expr *) makeVarFromTargetEntry(factno, weight);
	}
	root->jointree->quals = (Node *) make_ands_explicit(keep);
	root->hasSubLinks = checkExprHasSubLink((Node *) root);
}

typedef struct GroupedSumUse
{
	int fact;
	AttrNumber key;
	AttrNumber value;
	SubLink *membership;
	List *arguments;
} GroupedSumUse;

static bool
uses_detail_rows(Node *n, GroupedSumUse *use)
{
	if (!n || n == (Node *) use->membership)
		return false;
	if (IsA(n, Query) || IsA(n, SubLink))
		return true;
	if (IsA(n, Aggref))
	{
		Aggref *a = (Aggref *) n;
		if (a->aggfnoid == F_SUM_NUMERIC && !a->aggfilter && !a->aggorder &&
			!a->aggdistinct && !a->agglevelsup && list_length(a->args) == 1)
		{
			Var *v = (Var *) linitial_node(TargetEntry, a->args)->expr;
			if (column((Node *) v, 0) && v->varno == use->fact && v->varattno == use->value)
			{
				use->arguments = lappend(use->arguments, v);
				return false;
			}
		}
		/* Every upper aggregate must consume exactly one whole group state. */
		return true;
	}
	if (IsA(n, Var))
	{
		Var *v = (Var *) n;
		return v->varlevelsup || (v->varno == use->fact && v->varattno != use->key);
	}
	return expression_tree_walker(n, uses_detail_rows, use);
}

static bool
reuse_grouped_sum(Query *q, List *quals, SubLink *link)
{
	Query *sub;
	RangeTblEntry *input, *fact;
	TargetEntry *key, *payload;
	Var *innerkey, *value, *probe;
	Aggref *sum;
	OpExpr *having;
	RTEPermissionInfo *perm;
	ListCell *lc;
	Relation rel;
	List *targets;
	GroupedSumUse use = {0};

	if (link->subLinkType != ANY_SUBLINK || !integer_equality(link->testexpr) ||
		!column(linitial(((OpExpr *) link->testexpr)->args), 0) ||
		!IsA(lsecond(((OpExpr *) link->testexpr)->args), Param) ||
		!q->groupClause || q->groupingSets || q->constraintDeps || q->hasTargetSRFs ||
		contain_volatile_functions((Node *) q))
		return false;
	probe = linitial(((OpExpr *) link->testexpr)->args);
	sub = castNode(Query, link->subselect);
	if (!sub->hasAggs || !sub->hasGroupRTE || sub->hasRowSecurity || sub->hasSubLinks ||
		sub->hasTargetSRFs || sub->windowClause || sub->groupingSets || sub->distinctClause ||
		sub->cteList || sub->setOperations || sub->rowMarks || sub->limitCount || sub->limitOffset ||
		sub->sortClause || list_length(sub->groupClause) != 1 || list_length(sub->targetList) != 1 ||
		list_length(sub->rtable) != 2 || !sub->jointree || sub->jointree->quals ||
		list_length(sub->jointree->fromlist) != 1 || !IsA(sub->havingQual, OpExpr))
		return false;
	input = rt_fetch(1, sub->rtable);
	if (!plain_table(input) || rt_fetch(2, sub->rtable)->rtekind != RTE_GROUP ||
		list_length(rt_fetch(2, sub->rtable)->groupexprs) != 1)
		return false;
	key = linitial_node(TargetEntry, sub->targetList);
	innerkey = linitial(rt_fetch(2, sub->rtable)->groupexprs);
	if (!column((Node *) innerkey, 0) || innerkey->varno != 1 ||
		!column((Node *) key->expr, 0) || ((Var *) key->expr)->varno != 2 ||
		((Var *) key->expr)->varattno != 1 || !key->ressortgroupref)
		return false;
	having = (OpExpr *) sub->havingQual;
	if (having->opno >= FirstNormalObjectId || list_length(having->args) != 2 ||
		!IsA(linitial(having->args), Aggref) ||
		!IsA(strip_implicit_coercions(lsecond(having->args)), Const))
		return false;
	sum = linitial_node(Aggref, having->args);
	if (sum->aggfnoid != F_SUM_NUMERIC || sum->aggfilter || sum->aggdistinct ||
		sum->aggorder || sum->agglevelsup || list_length(sum->args) != 1)
		return false;
	value = (Var *) linitial_node(TargetEntry, sum->args)->expr;
	if (!column((Node *) value, 0) || value->varno != 1 || value->vartypmod < VARHDRSZ)
		return false;
	foreach(lc, quals)
	{
		OpExpr *op = lfirst(lc);
		Var *a, *b, *v;
		if (!integer_equality((Node *) op) || op->opno != ((OpExpr *) link->testexpr)->opno)
			continue;
		a = linitial(op->args);
		b = lsecond(op->args);
		v = equal(a, probe) ? b : equal(b, probe) ? a : NULL;
		if (!column((Node *) v, 0) || v->varno == probe->varno || v->varattno != innerkey->varattno)
			continue;
		fact = rt_fetch(v->varno, q->rtable);
		if (plain_table(fact) && fact->relid == input->relid && fact->inh == input->inh)
		{
			use.fact = v->varno;
			break;
		}
	}
	if (!use.fact)
		return false;
	fact = rt_fetch(use.fact, q->rtable);
	perm = getRTEPermissionInfo(q->rteperminfos, fact);
	if (perm->checkAsUser != getRTEPermissionInfo(sub->rteperminfos, input)->checkAsUser)
		return false;
	use.key = innerkey->varattno;
	use.value = value->varattno;
	use.membership = link;
	if (use.key == use.value || query_tree_walker(q, uses_detail_rows, &use, 0) || !use.arguments)
		return false;
	rel = table_open(fact->relid, NoLock);
	targets = scan_targets(rel, NULL);
	table_close(rel, NoLock);
	payload = makeTargetEntry((Expr *) copyObject(sum), use.value, pstrdup("group_sum"), false);
	key->resno = use.key;
	lfirst(list_nth_cell(targets, use.key - 1)) = key;
	lfirst(list_nth_cell(targets, use.value - 1)) = payload;
	sub->targetList = targets;
	{
		RTEPermissionInfo *required = getRTEPermissionInfo(sub->rteperminfos, input);
		required->selectedCols = bms_union(required->selectedCols, perm->selectedCols);
	}
	replace_scan(q, use.fact, sub, NULL);
	foreach(lc, use.arguments)
		lfirst_node(Var, lc)->vartypmod = -1;
	q->jointree->quals = (Node *) make_ands_explicit(list_delete_ptr(quals, link));
	q->hasSubLinks = checkExprHasSubLink((Node *) q);
	return true;
}

void
vexec_rewrite_correlated(Query *root)
{
	List *quals;
	ListCell *lc;

	if (root->commandType != CMD_SELECT || !root->hasSubLinks || root->hasRowSecurity ||
		root->cteList || root->setOperations || root->rowMarks || !root->jointree)
		return;
	foreach(lc, root->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef))
			return;
	quals = make_ands_implicit((Expr *) root->jointree->quals);
	foreach(lc, quals)
		if (IsA(lfirst(lc), SubLink) && reuse_grouped_sum(root, quals, lfirst(lc)))
			return;
	if (root->groupClause)
		count_witnesses(root, quals);
	if (list_length(root->rtable) != 2 || list_length(root->jointree->fromlist) != 2)
		return;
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

/* Binary relabels preserve the type presented to the comparison operator. */
static Var *
scalar_key(Node *n, Index level)
{
	while (n && IsA(n, RelabelType))
		n = (Node *) ((RelabelType *) n)->arg;
	return column(n, level) ? (Var *) n : NULL;
}

/* These filters can be applied to groups whose keys no outer row requests. */
static bool
scalar_filter(Node *n)
{
	OpExpr *op;
	Node *a, *b;

	if (IsA(n, BoolExpr) && ((BoolExpr *) n)->boolop == AND_EXPR)
	{
		ListCell *lc;

		check_stack_depth();
		foreach(lc, ((BoolExpr *) n)->args)
			if (!scalar_filter(lfirst(lc)))
				return false;
		return true;
	}
	if (!IsA(n, OpExpr))
		return false;
	op = (OpExpr *) n;
	if (op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
		return false;

	if (!integer_equality((Node *) op))
		switch (get_opcode(op->opno))
		{
			case F_TEXTEQ:
			case F_DATE_EQ:
			case F_DATE_LT:
			case F_DATE_LE:
			case F_DATE_GT:
			case F_DATE_GE:
				break;
			default:
				return false;
		}
	a = linitial(op->args);
	b = lsecond(op->args);
	return (scalar_key(a, 0) || IsA(a, Const)) &&
		(scalar_key(b, 0) || IsA(b, Const));
}

/* Allow a small numeric multiplier on either side of the scalar aggregate. */
static Node *
scaled_operand(Node *n, int *argno)
{
	OpExpr *op;
	Const *factor;
	Datum limit;

	*argno = -1;
	if (!IsA(n, OpExpr))
		return n;
	op = (OpExpr *) n;
	if (op->opno >= FirstNormalObjectId || get_opcode(op->opno) != F_NUMERIC_MUL ||
		list_length(op->args) != 2)
		return NULL;
	*argno = IsA(linitial(op->args), Const) ? 1 : 0;
	factor = (Const *) list_nth(op->args, 1 - *argno);
	if (!IsA(factor, Const) || factor->consttype != NUMERICOID ||
		factor->constisnull || numeric_is_nan(DatumGetNumeric(factor->constvalue)) ||
		numeric_is_inf(DatumGetNumeric(factor->constvalue)) ||
		DatumGetInt32(DirectFunctionCall1(numeric_scale, factor->constvalue)) > 16)
		return NULL;
	limit = DirectFunctionCall1(int4_numeric, Int32GetDatum(16));
	if (DatumGetInt32(DirectFunctionCall2(numeric_cmp, factor->constvalue, limit)) > 0 ||
		DatumGetInt32(DirectFunctionCall2(numeric_cmp, factor->constvalue,
										 DirectFunctionCall1(int4_numeric, Int32GetDatum(0)))) < 0)
		return NULL;
	return list_nth(op->args, *argno);
}

static OpExpr *
scalar_comparison(OpExpr *op, Expr *outer, TargetEntry *output)
{
	Param *param = makeNode(Param);
	OpExpr *result = copyObject(op);

	param->paramkind = PARAM_SUBLINK;
	param->paramid = output->resno;
	param->paramtype = exprType((Node *) output->expr);
	param->paramtypmod = exprTypmod((Node *) output->expr);
	param->paramcollid = exprCollation((Node *) output->expr);
	param->location = -1;
	result->args = list_make2(outer, param);
	return result;
}

/* A materialized producer's SUM of a bounded numeric remains bounded.
 * Keep the original CTE reference so its permissions and sharing survive. */
static Oid
materialized_sum_source(Query *root, Query *sub, Var *value)
{
	CommonTableExpr *cte;
	Query *producer;
	TargetEntry *output;
	Aggref *sum;
	Var *input;
	RangeTblEntry *source;

	cte = shape_cte(root, linitial_node(RangeTblEntry, sub->rtable), 1);
	if (!cte || cte->cterefcount < 2)
		return InvalidOid;
	producer = castNode(Query, cte->ctequery);
	if (producer->hasRowSecurity || producer->setOperations)
		return InvalidOid;
	output = get_tle_by_resno(producer->targetList, value->varattno);
	if (!output || output->resjunk || !IsA(output->expr, Aggref))
		return InvalidOid;
	sum = castNode(Aggref, output->expr);
	if (sum->aggfnoid != F_SUM_NUMERIC || sum->agglevelsup ||
		list_length(sum->args) != 1)
		return InvalidOid;
	input = (Var *) linitial_node(TargetEntry, sum->args)->expr;
	if (!column((Node *) input, 0) || input->vartype != NUMERICOID ||
		input->vartypmod < VARHDRSZ)
		return InvalidOid;
	source = rt_fetch(input->varno, producer->rtable);
	return plain_table(source) ? source->relid : InvalidOid;
}

/* A strict comparison in WHERE rejects the NULL from an empty scalar
 * aggregate. Joining to one group per key has the same effect, including
 * NULL keys and ties in the aggregate value. */
static SubLink *
group_scalar_aggregate(Query *root, OpExpr *compare)
{
	Query *sub;
	Node *right, *arg;
	Aggref *agg;
	Var *value;
	TargetEntry *result;
	List *filters = NIL, *keys = NIL, *tests = NIL, *groups = NIL;
	ListCell *lc;
	int outer_scale, inner_scale;
	Index inner_rel = 0;
	ParseState *state;
	SubLink *link;
	Relation rel;
	bool indexed_or_small;
	const GpCoreApi *core;
	Oid cte_source = InvalidOid;

	if (compare->opno >= FirstNormalObjectId || list_length(compare->args) != 2 ||
		!column(strip_implicit_coercions(linitial(compare->args)), 0))
		return NULL;
	switch (get_opcode(compare->opno))
	{
		case F_NUMERIC_EQ:
		case F_NUMERIC_LT:
		case F_NUMERIC_LE:
		case F_NUMERIC_GT:
		case F_NUMERIC_GE:
			break;
		default:
			return NULL;
	}
	right = scaled_operand(lsecond(compare->args), &outer_scale);
	if (!right || !IsA(right, SubLink) || ((SubLink *) right)->subLinkType != EXPR_SUBLINK)
		return NULL;
	sub = castNode(Query, ((SubLink *) right)->subselect);
	if (!sub->hasAggs || sub->hasSubLinks || sub->hasRowSecurity ||
		sub->hasTargetSRFs || sub->cteList || sub->groupClause || sub->groupingSets ||
		sub->havingQual || sub->windowClause || sub->sortClause || sub->distinctClause ||
		sub->limitCount || sub->limitOffset || sub->setOperations || sub->rowMarks ||
		list_length(sub->targetList) != 1 || !sub->jointree)
		return NULL;
	result = linitial_node(TargetEntry, sub->targetList);
	arg = scaled_operand((Node *) result->expr, &inner_scale);
	if (!arg || !IsA(arg, Aggref) || (inner_scale >= 0 && outer_scale >= 0))
		return NULL;
	agg = (Aggref *) arg;
	if (agg->agglevelsup || agg->aggdistinct || agg->aggorder || agg->aggfilter ||
		list_length(agg->args) != 1)
		return NULL;
	value = (Var *) linitial_node(TargetEntry, agg->args)->expr;
	if (!column((Node *) value, 0) || value->vartype != NUMERICOID)
		return NULL;
	if (agg->aggfnoid != F_SUM_NUMERIC && agg->aggfnoid != F_AVG_NUMERIC &&
		agg->aggfnoid != F_MIN_NUMERIC && agg->aggfnoid != F_MAX_NUMERIC)
		return NULL;
	if (list_length(sub->rtable) == 1 && value->varno == 1)
		cte_source = materialized_sum_source(root, sub, value);
	if (!OidIsValid(cte_source) && value->vartypmod < VARHDRSZ &&
		(agg->aggfnoid == F_SUM_NUMERIC || agg->aggfnoid == F_AVG_NUMERIC ||
		 inner_scale >= 0 || outer_scale >= 0))
		return NULL;
	foreach(lc, sub->rtable)
		if (!OidIsValid(cte_source) && !plain_table(lfirst_node(RangeTblEntry, lc)))
			return NULL;
	foreach(lc, sub->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef))
			return NULL;

	foreach(lc, make_ands_implicit((Expr *) sub->jointree->quals))
	{
		Node *qual = lfirst(lc);
		OpExpr *op;
		Expr *a, *b;
		Var *key;
		TargetEntry *tle;
		SortGroupClause *group;
		int resno;

		if (scalar_filter(qual))
		{
			filters = lappend(filters, qual);
			continue;
		}
		if (!IsA(qual, OpExpr))
			return NULL;
		op = (OpExpr *) qual;
		if (op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
			return NULL;
		a = linitial(op->args);
		b = lsecond(op->args);
		if (scalar_key((Node *) a, 1))
		{
			Expr *swap = a;

			a = b;
			b = swap;
		}
		if (!scalar_key((Node *) b, 1))
			return NULL;
		key = scalar_key((Node *) a, 0);
		if (!key || list_length(keys) == 2 ||
			(inner_rel && key->varno != inner_rel) ||
			exprType((Node *) a) != exprType((Node *) b) ||
			exprCollation((Node *) a) != exprCollation((Node *) b) ||
			op->inputcollid != exprCollation((Node *) a) ||
			(!integer_equality((Node *) op) && get_opcode(op->opno) != F_TEXTEQ))
			return NULL;
		inner_rel = key->varno;
		resno = list_length(keys) + 2;
		tle = makeTargetEntry(copyObject(a), resno, psprintf("key%d", resno - 1), false);
		tle->ressortgroupref = resno;
		group = makeNode(SortGroupClause);
		group->tleSortGroupRef = resno;
		get_sort_group_operators(exprType((Node *) a), true, true, false,
								 &group->sortop, &group->eqop, NULL, &group->hashable);
		if (group->eqop != op->opno)
			return NULL;
		b = copyObject(b);
		IncrementVarSublevelsUp((Node *) b, -1, 1);
		keys = lappend(keys, tle);
		groups = lappend(groups, group);
		tests = lappend(tests, scalar_comparison(op, b, tle));
	}
	if (!inner_rel || contain_volatile_functions((Node *) root))
		return NULL;
	/* Preserve indexed scalar probes and avoid grouping a small build. */
	rel = table_open(OidIsValid(cte_source) ? cte_source : rt_fetch(inner_rel, sub->rtable)->relid, NoLock);
	indexed_or_small = (!OidIsValid(cte_source) && rel->rd_rel->relhasindex) ||
		rel->rd_rel->reltuples < 8192;
	table_close(rel, NoLock);
	if (indexed_or_small)
		return NULL;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return NULL;

	sub = copyObject(sub);
	sub->jointree->quals = (Node *) make_ands_explicit(copyObject(filters));
	result = linitial_node(TargetEntry, sub->targetList);
	if (outer_scale >= 0)
	{
		OpExpr *mul = copyObject((OpExpr *) lsecond(compare->args));

		lfirst(list_nth_cell(mul->args, outer_scale)) = result->expr;
		result->expr = (Expr *) mul;
	}
	sub->targetList = list_concat(sub->targetList, keys);
	sub->groupClause = groups;
	state = make_parsestate(NULL);
	state->p_rtable = sub->rtable;
	state->p_hasAggs = true;
	parseCheckAggregates(state, sub);
	free_parsestate(state);
	result = linitial_node(TargetEntry, sub->targetList);

	link = makeNode(SubLink);
	link->subLinkType = ANY_SUBLINK;
	link->subselect = (Node *) sub;
	link->testexpr = (Node *) make_ands_explicit(lappend(tests,
									  scalar_comparison(compare, linitial(compare->args), result)));
	link->location = -1;
	return link;
}

void
vexec_rewrite_scalar_aggregates(Query *root)
{
	List *quals;
	ListCell *lc;
	bool changed = false;

	if (root->commandType != CMD_SELECT || !root->hasSubLinks ||
		root->hasRowSecurity || root->hasModifyingCTE || root->rowMarks || !root->jointree)
		return;
	check_stack_depth();
	foreach(lc, root->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef))
			return;
	quals = make_ands_implicit((Expr *) root->jointree->quals);
	foreach(lc, quals)
	{
		Node *n = lfirst(lc);

		if (IsA(n, OpExpr))
		{
			SubLink *link = group_scalar_aggregate(root, (OpExpr *) n);

			if (link)
			{
				lfirst(lc) = link;
				changed = true;
			}
		}
		else if (IsA(n, SubLink) && ((SubLink *) n)->subLinkType == ANY_SUBLINK)
			vexec_rewrite_scalar_aggregates(castNode(Query, ((SubLink *) n)->subselect));
	}
	if (changed)
		root->jointree->quals = (Node *) make_ands_explicit(quals);
}
