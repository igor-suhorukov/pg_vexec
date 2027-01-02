/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Assemble the exact input expected by an ordinary substitution. The
 * report's filters, rollup, windows and ordering stay above UNION ALL. */
#include "postgres.h"

#include "access/table.h"
#include "catalog/pg_am_d.h"
#include "nodes/makefuncs.h"
#include "parser/parse_relation.h"
#include "utils/rel.h"

#include "matview.h"

static RangeTblRef *
range_ref(int index)
{
	RangeTblRef *ref = makeNode(RangeTblRef);

	ref->rtindex = index;
	return ref;
}

static Query *
select_query(void)
{
	Query	   *q = makeNode(Query);

	q->commandType = CMD_SELECT;
	q->querySource = QSRC_ORIGINAL;
	q->jointree = makeFromExpr(NIL, NULL);
	return q;
}

Query *
vexec_matview_split(Query *rw, Relation view, Oid source, List *split)
{
	Query	   *current = vexec_matview_definition(view);
	Query	   *saved = select_query();
	Query	   *both = select_query();
	SetOperationStmt *op = makeNode(SetOperationStmt);
	BooleanTest *keep = makeNode(BooleanTest);
	ParseState *ps;
	ChangedKeys keys = {0};
	Relation	base;

	if (!current || view->rd_rel->relam != HEAP_TABLE_AM_OID)
		return NULL;
	keys.values = palloc_array(int64, list_length((List *) lfourth(split)));
	foreach_ptr(Const, value, (List *) lfourth(split))
	{
		if (value->constisnull)
			keys.has_null = true;
		else
			keys.values[keys.count++] = DatumGetInt64(value->constvalue);
	}
	base = table_open(source, NoLock);
	/* This branch goes directly to the planner. A virtual column would
	 * first need expansion by the rule rewriter. */
	if (RelationGetDescr(base)->constr && RelationGetDescr(base)->constr->has_generated_virtual)
	{
		table_close(base, NoLock);
		return NULL;
	}
	current->jointree->quals = make_and_qual(current->jointree->quals,
		(Node *) vexec_matview_predicate(base, intVal(lsecond(split)), &keys));
	table_close(base, NoLock);

	/* NOT (k = ANY (...)) loses NULL groups when only non-NULL keys
	 * changed. IS NOT TRUE is the exact complement of the WHERE test. */
	keep->arg = vexec_matview_predicate(view, intVal(lthird(split)), &keys);
	keep->booltesttype = IS_NOT_TRUE;
	keep->location = -1;
	saved->jointree = makeFromExpr(list_make1(range_ref(1)), (Node *) keep);
	saved->rtable = list_make1(linitial(rw->rtable));
	saved->rteperminfos = rw->rteperminfos;
	op->op = SETOP_UNION;
	op->all = true;
	op->larg = (Node *) range_ref(1);
	op->rarg = (Node *) range_ref(2);
	for (int i = 0; i < RelationGetDescr(view)->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(RelationGetDescr(view), i);
		Var		   *v = makeVar(1, i + 1, a->atttypid, a->atttypmod, a->attcollation, 0);
		TargetEntry *te = makeTargetEntry((Expr *) v, i + 1, pstrdup(NameStr(a->attname)), false);

		saved->targetList = lappend(saved->targetList, te);
		both->targetList = lappend(both->targetList, copyObject(te));
		op->colTypes = lappend_oid(op->colTypes, a->atttypid);
		op->colTypmods = lappend_int(op->colTypmods, a->atttypmod);
		op->colCollations = lappend_oid(op->colCollations, a->attcollation);
	}
	ps = make_parsestate(NULL);
	addRangeTableEntryForSubquery(ps, saved, makeAlias("unchanged", NIL), false, false);
	addRangeTableEntryForSubquery(ps, current, makeAlias("recomputed", NIL), false, false);
	both->rtable = ps->p_rtable;
	both->setOperations = (Node *) op;
	free_parsestate(ps);

	ps = make_parsestate(NULL);
	addRangeTableEntryForSubquery(ps, both, makeAlias("combined", NIL), false, true);
	linitial(rw->rtable) = linitial(ps->p_rtable);
	rw->rteperminfos = NIL;
	free_parsestate(ps);
	return rw;
}
