/* SPDX-License-Identifier: Apache-2.0 */
/* A self join on (a.k = b.k AND a.x <> b.x) used only for key membership. */
#include "postgres.h"

#include "access/transam.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_proc_d.h"
#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "parser/parsetree.h"
#include "parser/parse_relation.h"
#include "rewrite/rewriteManip.h"
#include "utils/acl.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "plan/plan.h"

static bool
plain_select(Query *q)
{
	return q->commandType == CMD_SELECT && !q->hasAggs && !q->hasWindowFuncs &&
		!q->hasTargetSRFs && !q->hasSubLinks && !q->hasRowSecurity &&
		!q->rowMarks && !q->cteList && !q->setOperations && !q->sortClause &&
		!q->groupClause && !q->groupingSets && !q->havingQual &&
		!q->distinctClause && !q->limitOffset && !q->limitCount &&
		q->jointree && list_length(q->rtable) == list_length(q->jointree->fromlist);
}

static bool
local_column(Node *n)
{
	Var *v = (Var *) n;

	return IsA(n, Var) && v->varlevelsup == 0 && v->varattno > 0 && !v->varnullingrels;
}

/* Only built-in integer comparisons. Their equality and ordering agree. */
static bool
comparison(Node *n, bool equal)
{
	OpExpr *op = (OpExpr *) n;
	Oid fn;

	if (!n || !IsA(n, OpExpr) || op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
		return false;
	fn = get_opcode(op->opno);
	return equal ? (fn == F_INT2EQ || fn == F_INT4EQ || fn == F_INT8EQ) :
		(fn == F_INT2NE || fn == F_INT4NE || fn == F_INT8NE);
}

static bool
base_table(RangeTblEntry *rte)
{
	return rte->rtekind == RTE_RELATION && rte->relkind == RELKIND_RELATION &&
		!rte->tablesample && !rte->securityQuals && !(rte->inh && has_subclass(rte->relid));
}

/* Certify one use: IN (SELECT key FROM cte), optionally joined to a
 * base table by that key. No other column or row multiplicity is visible. */
static bool
membership_use(Node *n, CommonTableExpr *cte)
{
	SubLink *link = (SubLink *) n;
	Query *q;
	int ref = 0;
	Var *output;
	ListCell *lc;

	if (!IsA(n, SubLink) || link->subLinkType != ANY_SUBLINK ||
		!comparison(link->testexpr, true) ||
		!local_column(linitial(((OpExpr *) link->testexpr)->args)) ||
		!IsA(lsecond(((OpExpr *) link->testexpr)->args), Param))
		return false;
	q = castNode(Query, link->subselect);
	if (!plain_select(q) || list_length(q->targetList) != 1 ||
		list_length(q->rtable) > 2)
		return false;
	foreach(lc, q->jointree->fromlist)
	{
		RangeTblRef *r = lfirst(lc);
		RangeTblEntry *rte;

		if (!IsA(r, RangeTblRef))
			return false;
		rte = rt_fetch(r->rtindex, q->rtable);
		if (rte->rtekind == RTE_CTE && rte->ctelevelsup == 1 &&
			strcmp(rte->ctename, cte->ctename) == 0 && !ref)
			ref = r->rtindex;
		else if (!base_table(rte))
			return false;
	}
	output = (Var *) linitial_node(TargetEntry, q->targetList)->expr;
	if (!ref || !local_column((Node *) output))
		return false;
	if (list_length(q->rtable) == 1)
		return !q->jointree->quals && output->varno == ref && output->varattno == 1;
	if (comparison(q->jointree->quals, true))
	{
		OpExpr *op = (OpExpr *) q->jointree->quals;
		Var *a = linitial(op->args);
		Var *b = lsecond(op->args);

		if (local_column((Node *) a) && local_column((Node *) b) && a->varno != b->varno)
			return (a->varno == ref ? a : b)->varattno == 1 &&
				(output->varno != ref || output->varattno == 1);
	}
	return false;
}

static const char *
integer_type(Var *v)
{
	return v->vartype == INT2OID ? "int2" : v->vartype == INT4OID ? "int4" : "int8";
}

/* Grouping introduces two aggregates and eliminates the explicit key
 * comparison. Keep the original query when their privileges differ. */
static bool
group_permitted(Var *key, Var *value)
{
	Oid user = GetUserId();
	Oid eq = key->vartype == INT2OID ? F_INT2EQ : key->vartype == INT4OID ? F_INT4EQ : F_INT8EQ;
	Oid minfn = value->vartype == INT2OID ? F_MIN_INT2 : value->vartype == INT4OID ? F_MIN_INT4 : F_MIN_INT8;
	Oid maxfn = value->vartype == INT2OID ? F_MAX_INT2 : value->vartype == INT4OID ? F_MAX_INT4 : F_MAX_INT8;

	return object_aclcheck(NamespaceRelationId, PG_CATALOG_NAMESPACE, user, ACL_USAGE) == ACLCHECK_OK &&
		object_aclcheck(ProcedureRelationId, eq, user, ACL_EXECUTE) == ACLCHECK_OK &&
		object_aclcheck(ProcedureRelationId, minfn, user, ACL_EXECUTE) == ACLCHECK_OK &&
		object_aclcheck(ProcedureRelationId, maxfn, user, ACL_EXECUTE) == ACLCHECK_OK;
}

static Query *
warehouse_groups(Var *key, Var *value)
{
	/* Let parse analysis construct this server's grouping RTE and Aggrefs. */
	char *sql = psprintf("SELECT k FROM (SELECT 0::pg_catalog.%s AS k, 0::pg_catalog.%s AS x) src "
				   "WHERE k IS NOT NULL GROUP BY k HAVING pg_catalog.min(x) "
				   "OPERATOR(pg_catalog.<>) pg_catalog.max(x)", integer_type(key), integer_type(value));
	ParseState *state = make_parsestate(NULL);
	Query *grouped;

	state->p_sourcetext = sql;
	grouped = transformStmt(state, linitial_node(RawStmt, raw_parser(sql, RAW_PARSE_DEFAULT))->stmt);
	free_parsestate(state);
	return grouped;
}

static void
group_self_join(CommonTableExpr *cte)
{
	Query *q = castNode(Query, cte->ctequery);
	RangeTblEntry *left, *right;
	List *quals;
	Var *key = NULL, *value = NULL;
	ListCell *lc;
	Query *grouped;
	TargetEntry *first;

	if (!plain_select(q) || list_length(q->rtable) != 2 || !q->targetList)
		return;
	foreach(lc, q->jointree->fromlist)
		if (!IsA(lfirst(lc), RangeTblRef))
			return;
	left = rt_fetch(1, q->rtable);
	right = rt_fetch(2, q->rtable);
	if (!base_table(left) || !base_table(right) || left->relid != right->relid ||
		left->inh != right->inh ||
		!equal(getRTEPermissionInfo(q->rteperminfos, left),
			   getRTEPermissionInfo(q->rteperminfos, right)))
		return;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	if (list_length(quals) != 2)
		return;
	foreach(lc, quals)
	{
		OpExpr *op = lfirst(lc);
		Var *a, *b;
		bool eq = comparison((Node *) op, true);

		if (!eq && !comparison((Node *) op, false))
			return;
		a = linitial(op->args);
		b = lsecond(op->args);
		if (!local_column((Node *) a) || !local_column((Node *) b) ||
			a->varno == b->varno || a->varattno != b->varattno || a->vartype != b->vartype)
			return;
		if (eq)
			key = a->varno == 1 ? a : b;
		else
			value = a->varno == 1 ? a : b;
	}
	if (!key || !value || key->varattno == value->varattno || !group_permitted(key, value))
		return;
	first = linitial_node(TargetEntry, q->targetList);
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst_node(TargetEntry, lc);
		Var *v = (Var *) t->expr;

		if (t->resjunk || !local_column((Node *) v) ||
			(v->varattno != key->varattno && v->varattno != value->varattno) ||
			(t == first && v->varattno != key->varattno))
			return;
	}

	grouped = warehouse_groups(key, value);
	linitial_node(TargetEntry, grouped->targetList)->resname = first->resname;
	for_each_from(lc, q->targetList, 1)
	{
		TargetEntry *t = copyObject(lfirst_node(TargetEntry, lc));
		Var *v = (Var *) t->expr;

		t->expr = (Expr *) makeNullConst(v->vartype, v->vartypmod, v->varcollid);
		grouped->targetList = lappend(grouped->targetList, t);
	}
	q->rteperminfos = list_make1(getRTEPermissionInfo(q->rteperminfos, left));
	left->perminfoindex = 1;
	q->rtable = list_make1(left);
	q->jointree = makeFromExpr(list_make1(makeNode(RangeTblRef)), NULL);
	linitial_node(RangeTblRef, q->jointree->fromlist)->rtindex = 1;
	q->targetList = list_make2(makeTargetEntry((Expr *) key, 1, pstrdup("k"), false),
							   makeTargetEntry((Expr *) value, 2, pstrdup("x"), false));
	rt_fetch(1, grouped->rtable)->subquery = q;
	cte->ctequery = (Node *) grouped;
}

bool
vexec_match_witness(Query *root, Node *qual, bool conditional, VexecWitness *w)
{
	SubLink *link;
	Query *q;
	RangeTblEntry *inner, *outer;
	Var *key = NULL, *value = NULL, *outerkey = NULL, *outervalue = NULL;
	OpExpr *eqop = NULL;
	List *tests;
	ListCell *lc;

	if (!IsA(qual, SubLink) || ((SubLink *) qual)->subLinkType != EXISTS_SUBLINK)
		return false;
	link = (SubLink *) qual;
	q = castNode(Query, link->subselect);
	if (!plain_select(q) || list_length(q->rtable) != 1 ||
		!IsA(linitial(q->jointree->fromlist), RangeTblRef))
		return false;
	inner = rt_fetch(1, q->rtable);
	if (!base_table(inner) || !inner->perminfoindex)
		return false;
	tests = make_ands_implicit((Expr *) q->jointree->quals);
	if (list_length(tests) != (conditional ? 3 : 2))
		return false;
	foreach(lc, tests)
	{
		OpExpr *op = lfirst(lc);
		Var *a, *b;
		bool eq = comparison((Node *) op, true);

		if (conditional && IsA(op, OpExpr) && op->opno < FirstNormalObjectId &&
			list_length(op->args) == 2 && get_opcode(op->opno) == F_DATE_GT &&
			local_column(linitial(op->args)) && local_column(lsecond(op->args)))
		{
			w->condition = op;
			continue;
		}
		if (!eq && !comparison((Node *) op, false))
			return false;
		a = linitial(op->args);
		b = lsecond(op->args);
		if (!IsA(a, Var) || !IsA(b, Var))
			return false;
		if (a->varlevelsup == 1)
		{
			Var *tmp = a;
			a = b;
			b = tmp;
		}
		if (!local_column((Node *) a) || a->varno != 1 || b->varlevelsup != 1 ||
			b->varnullingrels || a->varattno != b->varattno || a->vartype != b->vartype)
			return false;
		if (eq)
		{
			key = a;
			outerkey = b;
			eqop = op;
		}
		else
		{
			value = a;
			outervalue = b;
		}
	}
	if (!key || !value || key->varattno == value->varattno ||
		outerkey->varno != outervalue->varno || !group_permitted(key, value))
		return false;
	outer = rt_fetch(outerkey->varno, root->rtable);
	if (!base_table(outer) || !outer->perminfoindex || outer->relid != inner->relid ||
		outer->inh != inner->inh ||
		getRTEPermissionInfo(root->rteperminfos, outer)->checkAsUser !=
		getRTEPermissionInfo(q->rteperminfos, inner)->checkAsUser)
		return false;
	foreach(lc, q->targetList)
	{
		Expr *e = lfirst_node(TargetEntry, lc)->expr;

		if (!local_column((Node *) e) && !IsA(e, Const))
			return false;
	}

	if (conditional && !w->condition)
		return false;
	w->key = key;
	w->value = value;
	w->outerkey = outerkey;
	w->outervalue = outervalue;
	w->eqop = eqop->opno;
	return true;
}

/* A positive WHERE EXISTS can use the same group test when the outer row
 * belongs to the very table being grouped. Its own NULL value cannot be
 * an inequality witness, even if its group has two other distinct values. */
static Node *
group_correlated_exists(Query *root, Node *qual)
{
	VexecWitness w = {0};
	SubLink *link;
	Query *q, *grouped;
	Var *outerkey, *outervalue;
	NullTest *nonnull;
	Param *param;

	if (!vexec_match_witness(root, qual, false, &w))
		return qual;
	link = (SubLink *) qual;
	q = castNode(Query, link->subselect);
	grouped = warehouse_groups(w.key, w.value);
	q->jointree->quals = NULL;
	q->targetList = list_make2(makeTargetEntry((Expr *) w.key, 1, pstrdup("k"), false),
							   makeTargetEntry((Expr *) w.value, 2, pstrdup("x"), false));
	rt_fetch(1, grouped->rtable)->subquery = q;
	outerkey = copyObject(w.outerkey);
	outerkey->varlevelsup = 0;
	outervalue = copyObject(w.outervalue);
	outervalue->varlevelsup = 0;
	nonnull = makeNode(NullTest);
	nonnull->arg = (Expr *) outervalue;
	nonnull->nulltesttype = IS_NOT_NULL;
	nonnull->location = -1;
	param = makeNode(Param);
	param->paramkind = PARAM_SUBLINK;
	param->paramid = 1;
	param->paramtype = w.key->vartype;
	param->paramtypmod = -1;
	param->location = -1;
	link->subLinkType = ANY_SUBLINK;
	link->testexpr = (Node *) make_opclause(w.eqop, BOOLOID, false,
										   (Expr *) outerkey, (Expr *) param, InvalidOid, InvalidOid);
	link->subselect = (Node *) grouped;
	return make_and_qual((Node *) nonnull, (Node *) link);
}

typedef struct AntiMatch
{
	Query *query;
	JoinExpr *join;
	NullTest *test;
	int right;
} AntiMatch;

/* Descend only through inner joins. A nullable ancestor could manufacture
 * the NULL that the filter tests independently of this particular join. */
static Node **
nullable_input(Node **slot, Index right)
{
	if (IsA(*slot, JoinExpr))
	{
		JoinExpr *j = (JoinExpr *) *slot;
		if (j->alias || j->usingClause || j->isNatural)
			return NULL;
		if (j->jointype == JOIN_LEFT && IsA(j->rarg, RangeTblRef) &&
			((RangeTblRef *) j->rarg)->rtindex == right)
			return slot;
		if (j->jointype == JOIN_INNER)
		{
			Node **found = nullable_input(&j->larg, right);
			return found ? found : nullable_input(&j->rarg, right);
		}
	}
	return NULL;
}

static bool
uses_nullable_input(Node *n, AntiMatch *m)
{
	if (!n || n == (Node *) m->test)
		return false;
	if (n == (Node *) m->join)
		return uses_nullable_input(m->join->larg, m);
	if (IsA(n, Query))
		return true;
	if (IsA(n, Var))
	{
		Var *v = (Var *) n;
		return v->varlevelsup || v->varno == m->right ||
			rt_fetch(v->varno, m->query->rtable)->rtekind == RTE_JOIN;
	}
	return expression_tree_walker(n, uses_nullable_input, m);
}

/* Make the remaining inner joins a FROM list. Their old join aliases
 * include nullable columns that no longer have a binding after conversion. */
static bool
remaining_from(Node *n, JoinExpr *removed, List **from, List **quals)
{
	if (n == (Node *) removed)
		return remaining_from(removed->larg, removed, from, quals);
	if (IsA(n, RangeTblRef))
	{
		*from = lappend(*from, n);
		return true;
	}
	if (IsA(n, JoinExpr))
	{
		JoinExpr *j = (JoinExpr *) n;
		if (j->jointype != JOIN_INNER || j->usingClause || j->alias || j->isNatural)
			return false;
		*quals = list_concat(*quals, make_ands_implicit((Expr *) j->quals));
		return remaining_from(j->larg, removed, from, quals) &&
			remaining_from(j->rarg, removed, from, quals);
	}
	return false;
}

static void
rewrite_absent_match(Query *q)
{
	List *quals;
	ListCell *lc;
	if (q->commandType != CMD_SELECT || q->hasRowSecurity || q->hasSubLinks ||
		q->rowMarks || q->cteList || q->setOperations || !q->jointree ||
		list_length(q->jointree->fromlist) != 1)
		return;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	foreach(lc, quals)
	{
		NullTest *test = lfirst(lc);
		Var *key;
		Node **slot;
		JoinExpr *j;
		AntiMatch match;
		List *pairs, *conditions = NIL, *from = NIL, *edges = NIL;
		List *rtable = NIL, *perms = NIL;
		ListCell *jc;
		bool rejects_null = false;
		RangeTblEntry *r;
		RangeTblRef *ref;
		Query *sub;
		SubLink *exists;

		if (!IsA(test, NullTest) || test->nulltesttype != IS_NULL || test->argisrow || !IsA(test->arg, Var))
			continue;
		key = (Var *) test->arg;
		if (key->varlevelsup || key->varattno <= 0 || !key->varnullingrels)
			continue;
		slot = nullable_input((Node **) &linitial(q->jointree->fromlist), key->varno);
		if (!slot)
			continue;
		j = (JoinExpr *) *slot;
		r = rt_fetch(key->varno, q->rtable);
		if (!base_table(r) || !r->perminfoindex || r->lateral ||
			!bms_equal(key->varnullingrels, bms_make_singleton(j->rtindex)))
			continue;
		match = (AntiMatch) {q, j, test, key->varno};
		if (contain_volatile_functions((Node *) q) ||
			query_tree_walker(q, uses_nullable_input, &match, QTW_IGNORE_JOINALIASES) ||
			!remaining_from(linitial(q->jointree->fromlist), j, &from, &edges))
			continue;
		pairs = make_ands_implicit((Expr *) j->quals);
		foreach(jc, pairs)
		{
			OpExpr *op = lfirst(jc);
			Var *a, *b;
			if (!comparison((Node *) op, true) || !local_column(linitial(op->args)) ||
				!local_column(lsecond(op->args)))
				break;
			op = copyObject(op);
			a = linitial(op->args);
			b = lsecond(op->args);
			if ((a->varno == key->varno) == (b->varno == key->varno))
				break;
			if (b->varno == key->varno)
			{
				Var *tmp = a;
				a = b;
				b = tmp;
			}
			rejects_null |= a->varattno == key->varattno;
			a->varno = a->varnosyn = 1;
			a->varattnosyn = a->varattno;
			b->varlevelsup = 1;
			conditions = lappend(conditions, op);
		}
		if (!rejects_null || list_length(conditions) != list_length(pairs))
			continue;
		sub = makeNode(Query);
		sub->commandType = CMD_SELECT;
		sub->querySource = QSRC_ORIGINAL;
		sub->canSetTag = true;
		sub->rteperminfos = list_make1(copyObject(getRTEPermissionInfo(q->rteperminfos, r)));
		r = copyObject(r);
		r->perminfoindex = 1;
		sub->rtable = list_make1(r);
		ref = makeNode(RangeTblRef);
		ref->rtindex = 1;
		sub->jointree = makeFromExpr(list_make1(ref), (Node *) make_ands_explicit(conditions));
		sub->targetList = list_make1(makeTargetEntry((Expr *) makeBoolConst(true, false), 1, NULL, false));
		exists = makeNode(SubLink);
		exists->subLinkType = EXISTS_SUBLINK;
		exists->subselect = (Node *) sub;
		exists->location = -1;
		lfirst(lc) = make_notclause((Expr *) exists);
		q->jointree = makeFromExpr(from, (Node *) make_ands_explicit(list_concat(quals, edges)));
		foreach(jc, q->rtable)
		{
			RangeTblEntry *entry = lfirst_node(RangeTblEntry, jc);
			int old = foreach_current_index(jc) + 1;
			if (entry->rtekind == RTE_JOIN || old == key->varno)
				continue;
			rtable = lappend(rtable, entry);
			if (entry->perminfoindex)
			{
				perms = lappend(perms, getRTEPermissionInfo(q->rteperminfos, entry));
				entry->perminfoindex = list_length(perms);
			}
			if (old != list_length(rtable))
				ChangeVarNodes((Node *) q, old, list_length(rtable), 0);
		}
		q->rtable = rtable;
		q->rteperminfos = perms;
		q->hasSubLinks = true;
		return;
	}
}

void
vexec_rewrite_membership(Query *root)
{
	List *quals;
	ListCell *lc;

	if (root->commandType == CMD_SELECT && !root->hasRowSecurity && !root->hasRecursive &&
		!root->hasModifyingCTE)
	{
		rewrite_absent_match(root);
		foreach(lc, root->cteList)
		{
			CommonTableExpr *cte = lfirst_node(CommonTableExpr, lc);
			if (IsA(cte->ctequery, Query))
				rewrite_absent_match((Query *) cte->ctequery);
		}
	}
	if (root->hasRowSecurity || root->commandType != CMD_SELECT || !root->hasSubLinks ||
		root->hasRecursive || !root->jointree)
		return;
	quals = make_ands_implicit((Expr *) root->jointree->quals);
	foreach(lc, root->cteList)
	{
		CommonTableExpr *cte = lfirst_node(CommonTableExpr, lc);
		int uses = 0;
		ListCell *qc;

		if (!cte->cterefcount || !IsA(cte->ctequery, Query))
			continue;
		foreach(qc, quals)
			if (membership_use(lfirst(qc), cte))
				uses++;
		if (uses == cte->cterefcount)
			group_self_join(cte);
	}
	foreach(lc, quals)
	{
		Node *old = lfirst(lc);
		Node *replacement = group_correlated_exists(root, old);

		if (replacement != old)
		{
			lfirst(lc) = replacement;
			root->jointree->quals = (Node *) make_ands_explicit(quals);
		}
	}
}
