/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Share the scan and inner joins of independent scalar COUNT(*) branches. */
#include "postgres.h"

#include "catalog/pg_inherits.h"
#include "catalog/pg_proc_d.h"
#include "miscadmin.h"
#include "utils/acl.h"
#include "common/int.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "plan/plan.h"

/* These comparisons may be evaluated on a larger set of input rows. */
static bool
comparison_type(Oid type)
{
	switch (type)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case BOOLOID:
		case DATEOID:
		case NUMERICOID:
		case TEXTOID:
		case VARCHAROID:
		case BPCHAROID:
			return true;
		default:
			return false;
	}
}

bool
vexec_unsafe_merge_predicate(Node *n, void *context)
{
	if (!n)
		return false;
	switch (nodeTag(n))
	{
		case T_Var:
			return ((Var *) n)->varlevelsup || ((Var *) n)->varattno <= 0;
		case T_Const:
			return false;
		case T_BoolExpr:
		case T_NullTest:
		case T_BooleanTest:
		case T_RelabelType:
			break;
		case T_FuncExpr:
			/* Comparisons against a numeric column coerce integer bounds. */
			if (((FuncExpr *) n)->funcid != F_NUMERIC_INT4 &&
				((FuncExpr *) n)->funcid != F_NUMERIC_INT8 &&
				((FuncExpr *) n)->funcid != F_NUMERIC_INT2)
				return true;
			break;
		case T_OpExpr:
			{
				OpExpr *op = (OpExpr *) n;
				Node *a, *b;

				if (op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
					return true;
				a = linitial(op->args);
				b = lsecond(op->args);
				if (get_opcode(op->opno) == F_INT4PL && IsA(a, Const) && IsA(b, Const))
				{
					Const *l = (Const *) a, *r = (Const *) b;
					int32 sum;

					return !l->constisnull && !r->constisnull &&
						pg_add_s32_overflow(DatumGetInt32(l->constvalue), DatumGetInt32(r->constvalue), &sum);
				}
				if (!comparison_type(exprType(a)) || !comparison_type(exprType(b)) ||
					(OidIsValid(exprCollation(a)) && !OidIsValid(op->inputcollid)) ||
					get_op_index_interpretation(op->opno) == NIL)
					return true;
				break;
			}
		default:
			return true;
	}
	return expression_tree_walker(n, vexec_unsafe_merge_predicate, context);
}

static bool
safe_from(Node *n)
{
	if (IsA(n, RangeTblRef))
		return true;
	if (IsA(n, JoinExpr))
	{
		JoinExpr *j = (JoinExpr *) n;

		return j->jointype == JOIN_INNER && !vexec_unsafe_merge_predicate(j->quals, NULL) &&
			safe_from(j->larg) && safe_from(j->rarg);
	}
	return false;
}

static bool
count_branch(Query *q)
{
	TargetEntry *t;
	Aggref *a;
	ListCell *lc;

	if (q->commandType != CMD_SELECT || !q->hasAggs || q->hasSubLinks || q->hasRowSecurity ||
		q->hasTargetSRFs || q->groupClause || q->groupingSets || q->havingQual || q->windowClause ||
		q->distinctClause || q->sortClause || q->limitCount || q->limitOffset || q->rowMarks ||
		q->cteList || q->setOperations || !q->jointree || !q->jointree->fromlist ||
		list_length(q->targetList) != 1 || contain_vars_of_level((Node *) q, 1))
		return false;
	t = linitial_node(TargetEntry, q->targetList);
	if (t->resjunk || !IsA(t->expr, Aggref))
		return false;
	a = (Aggref *) t->expr;
	if (a->aggfnoid != F_COUNT_ || !a->aggstar || a->agglevelsup || a->aggfilter ||
		a->aggorder || a->args || a->aggdistinct)
		return false;
	foreach(lc, q->rtable)
	{
		RangeTblEntry *r = lfirst_node(RangeTblEntry, lc);

		if (r->rtekind == RTE_JOIN && r->jointype == JOIN_INNER)
			continue;
		if (r->rtekind != RTE_RELATION || r->relkind != RELKIND_RELATION ||
			r->tablesample || r->securityQuals || r->lateral || !r->perminfoindex ||
			(r->inh && has_subclass(r->relid)))
			return false;
	}
	foreach(lc, q->jointree->fromlist)
		if (!safe_from(lfirst(lc)))
			return false;
	return !contain_volatile_functions((Node *) q) &&
		!vexec_unsafe_merge_predicate(q->jointree->quals, NULL);
}

void
vexec_merge_counts(Query *q, bool use_filter)
{
	Query *first = NULL;
	List *branches = NIL, *common = NIL, *alternatives = NIL, *outputs = NIL, *names = NIL;
	bool unrestricted = false;
	ListCell *lc;
	RangeTblEntry *merged;

	if (q->commandType != CMD_SELECT || q->hasSubLinks || q->hasAggs || q->hasRowSecurity ||
		q->cteList || q->setOperations || q->windowClause || q->groupClause || q->havingQual ||
		q->rowMarks || !q->jointree || q->jointree->quals || q->rteperminfos ||
		list_length(q->rtable) < 2 || list_length(q->rtable) > MaxTupleAttributeNumber ||
		list_length(q->rtable) != list_length(q->jointree->fromlist))
		return;
	foreach(lc, q->jointree->fromlist)
	{
		int index = foreach_current_index(lc) + 1;
		RangeTblEntry *r = rt_fetch(index, q->rtable);
		Query *sub = r->subquery;
		List *quals;

		if (!IsA(lfirst(lc), RangeTblRef) || lfirst_node(RangeTblRef, lc)->rtindex != index ||
			r->rtekind != RTE_SUBQUERY || r->lateral || r->security_barrier || !count_branch(sub))
			return;
		quals = make_ands_implicit((Expr *) sub->jointree->quals);
		if (!first)
		{
			first = sub;
			common = quals;
		}
		else
		{
			/* Equality includes each table's permissions and selected columns.
			 * Never combine branches executed under different view owners. */
			if (!equal(first->rtable, sub->rtable) || !equal(first->rteperminfos, sub->rteperminfos) ||
				!equal(first->jointree->fromlist, sub->jointree->fromlist))
				return;
			common = list_intersection(common, quals);
		}
		branches = lappend(branches, quals);
	}
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst_node(TargetEntry, lc);
		Var *v = (Var *) t->expr;

		if (!IsA(v, Var) || v->varlevelsup || v->varattno != 1 || v->varno < 1 ||
			v->varno > list_length(branches) || v->varnullingrels)
			return;
	}
	/* LIMIT/OFFSET can contain outer references or subqueries. */
	if (q->limitCount || q->limitOffset)
		return;
	if (!use_filter &&
		(object_aclcheck(ProcedureRelationId, F_COUNT_, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK ||
		 object_aclcheck(ProcedureRelationId, F_COUNT_ANY, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK))
		return;
	foreach(lc, branches)
	{
		List *own = list_difference(lfirst(lc), common);
		TargetEntry *t = copyObject(linitial_node(TargetEntry, first->targetList));
		Aggref *count = (Aggref *) t->expr;

		if (own)
		{
			Expr *predicate = make_ands_explicit(own);

			alternatives = list_append_unique(alternatives, copyObject(predicate));
			if (use_filter)
				count->aggfilter = predicate;
			else
			{
				/* ORCA accepts COUNT(CASE WHEN p THEN 1 END). */
				CaseExpr *arg = makeNode(CaseExpr);
				CaseWhen *when = makeNode(CaseWhen);

				when->expr = predicate;
				when->result = (Expr *) makeConst(INT4OID, -1, InvalidOid, 4, Int32GetDatum(1), false, true);
				when->location = -1;
				arg->casetype = INT4OID;
				arg->args = list_make1(when);
				arg->defresult = (Expr *) makeNullConst(INT4OID, -1, InvalidOid);
				arg->location = -1;
				count->aggstar = false;
				count->aggfnoid = F_COUNT_ANY;
				count->aggargtypes = list_make1_oid(INT4OID);
				count->args = list_make1(makeTargetEntry((Expr *) arg, 1, NULL, false));
			}
		}
		else
			unrestricted = true;
		t->resno = list_length(outputs) + 1;
		t->resname = psprintf("count%d", t->resno);
		names = lappend(names, makeString(t->resname));
		outputs = lappend(outputs, t);
	}
	if (!unrestricted)
		common = lappend(list_copy(common), list_length(alternatives) == 1 ?
						 linitial(alternatives) : (Node *) make_orclause(alternatives));
	first->jointree->quals = (Node *) make_ands_explicit(common);
	first->targetList = outputs;
	merged = linitial_node(RangeTblEntry, q->rtable);
	merged->alias = NULL;
	merged->eref = makeAlias("__vexec_counts", names);
	q->rtable = list_make1(merged);
	q->jointree->fromlist = list_make1(linitial(q->jointree->fromlist));
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst_node(TargetEntry, lc);
		Var *v = copyObject((Var *) t->expr);

		v->varattno = v->varattnosyn = v->varno;
		v->varno = v->varnosyn = 1;
		t->expr = (Expr *) v;
	}
}
