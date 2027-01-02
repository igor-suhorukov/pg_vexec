/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "parser/parse_relation.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/ruleutils.h"
#include "utils/typcache.h"

#include "plan/plan.h"
#include "plan/shape.h"

bool
shape_plain(Query *q)
{
	return q->commandType == CMD_SELECT && !q->hasRowSecurity && !q->hasModifyingCTE &&
		!q->hasRecursive && !q->hasTargetSRFs && !q->rowMarks && !q->groupingSets &&
		!q->constraintDeps && q->jointree && !q->hasForUpdate;
}

bool
shape_type(Node *expr)
{
	Oid			coll = exprCollation(expr);
	Oid			type = exprType(expr);

	return (type == INT2OID || type == INT4OID || type == INT8OID || type == BOOLOID ||
			type == DATEOID || type == NUMERICOID || type == TEXTOID || type == VARCHAROID) &&
		(!OidIsValid(coll) || (coll < FirstNormalObjectId && get_collation_isdeterministic(coll)));
}

bool
shape_base_input(Query *q, RangeTblEntry *r)
{
	return r->rtekind == RTE_RELATION && r->relkind == RELKIND_RELATION &&
		!r->lateral && !r->tablesample && !r->securityQuals && r->perminfoindex &&
		!OidIsValid(getRTEPermissionInfo(q->rteperminfos, r)->checkAsUser);
}

bool
shape_base_inputs(Query *q)
{
	ListCell   *lc;

	foreach(lc, q->rtable)
	{
		RangeTblEntry *r = lfirst(lc);

		if (r->rtekind == RTE_GROUP)
			continue;
		if (!shape_base_input(q, r))
			return false;
	}
	return true;
}

Query *
shape_rows(Query *q)
{
	Query	   *rows = makeNode(Query);

	rows->commandType = CMD_SELECT;
	rows->querySource = QSRC_ORIGINAL;
	rows->canSetTag = true;
	rows->jointree = copyObject(q->jointree);
	rows->rteperminfos = copyObject(q->rteperminfos);
	rows->rtable = copyObject(q->rtable);
	if (q->hasGroupRTE)
		rows->rtable = list_delete_last(rows->rtable);
	return rows;
}

void
shape_column(Query *q, Expr *expr)
{
	int			pos = list_length(q->targetList) + 1;

	q->targetList = lappend(q->targetList, makeTargetEntry(copyObject(expr), pos,
														   psprintf("c%d", pos), false));
}

void
shape_placeholder(StringInfo sql, Query *input)
{
	int			n = 0;
	ListCell   *lc;

	appendStringInfoString(sql, "(SELECT ");
	foreach(lc, input->targetList)
	{
		TargetEntry *t = lfirst(lc);
		Node	   *e = (Node *) t->expr;
		Oid			coll;

		if (t->resjunk)
			continue;
		Assert(shape_type(e));
		appendStringInfo(sql, "%sNULL::%s", n ? "," : "",
						 format_type_extended(exprType(e), exprTypmod(e),
											  FORMAT_TYPE_FORCE_QUALIFY | FORMAT_TYPE_TYPEMOD_GIVEN));
		coll = exprCollation(e);
		if (OidIsValid(coll))
			appendStringInfo(sql, " COLLATE %s", generate_collation_name(coll));
		appendStringInfo(sql, " AS c%d", ++n);
	}
	appendStringInfoChar(sql, ')');
}

Query *
shape_parse(StringInfo sql)
{
	ParseState *p = make_parsestate(NULL);
	Query	   *result;

	p->p_sourcetext = sql->data;
	result = transformStmt(p, linitial_node(RawStmt, raw_parser(sql->data, RAW_PARSE_DEFAULT))->stmt);
	free_parsestate(p);
	return vexec_missing_execute((Node *) result, NULL) ? NULL : result;
}

RangeTblEntry *
shape_subquery(Query *q, const char *alias)
{
	RangeTblEntry *r = makeNode(RangeTblEntry);
	List	   *names = NIL;
	ListCell   *lc;

	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst(lc);

		if (!t->resjunk)
			names = lappend(names, makeString(pstrdup(t->resname)));
	}
	r->rtekind = RTE_SUBQUERY;
	r->eref = makeAlias(alias, names);
	r->inFromCl = true;
	r->subquery = q;
	return r;
}

RangeTblRef *
shape_ref(int index)
{
	RangeTblRef *ref = makeNode(RangeTblRef);

	ref->rtindex = index;
	return ref;
}

Var *
shape_var(Node *n)
{
	Var		   *v = (Var *) n;

	return n && IsA(n, Var) && !v->varlevelsup && v->varattno > 0 && !v->varnullingrels ? v : NULL;
}

/* varchar comparisons use the binary-compatible text equality operator. */
Var *
shape_key_var(Node *n)
{
	if (n && IsA(n, RelabelType))
	{
		RelabelType *r = (RelabelType *) n;
		Var		   *v = shape_var((Node *) r->arg);

		if (v && v->vartype == VARCHAROID && r->resulttype == TEXTOID &&
			v->varcollid == r->resultcollid && r->relabelformat == COERCE_IMPLICIT_CAST)
			return v;
	}
	return shape_var(n);
}

/* Bind a mixed-width integer equality to a literal of the column's type. */
Const *
shape_integer_equality(OpExpr *op, Var *v, Node *value)
{
	Const	   *c = (Const *) value;
	int64		n;

	if (!IsA(value, Const) || c->constisnull ||
		(c->consttype != INT2OID && c->consttype != INT4OID && c->consttype != INT8OID))
		return NULL;
	switch (get_opcode(op->opno))
	{
		case F_INT2EQ:
		case F_INT4EQ:
		case F_INT8EQ:
		case F_INT24EQ:
		case F_INT42EQ:
		case F_INT48EQ:
		case F_INT84EQ:
		case F_INT28EQ:
		case F_INT82EQ:
			break;
		default:
			return NULL;
	}
	n = c->consttype == INT2OID ? DatumGetInt16(c->constvalue) :
		c->consttype == INT4OID ? DatumGetInt32(c->constvalue) : DatumGetInt64(c->constvalue);
	return shape_integer_const(v->vartype, n);
}

Const *
shape_integer_const(Oid type, int64 n)
{
	if (type == INT8OID)
		return makeConst(INT8OID, -1, InvalidOid, sizeof(int64), Int64GetDatum(n), false, FLOAT8PASSBYVAL);
	if (type == INT4OID && n >= PG_INT32_MIN && n <= PG_INT32_MAX)
		return makeConst(INT4OID, -1, InvalidOid, sizeof(int32), Int32GetDatum(n), false, true);
	if (type == INT2OID && n >= PG_INT16_MIN && n <= PG_INT16_MAX)
		return makeConst(INT2OID, -1, InvalidOid, sizeof(int16), Int16GetDatum(n), false, true);
	return NULL;
}

bool
shape_key_equality(OpExpr *op, Var *v)
{
	return op->opno == lookup_type_cache(v->vartype, TYPECACHE_EQ_OPR)->eq_opr &&
		op->inputcollid == v->varcollid;
}

CommonTableExpr *
shape_cte(Query *root, RangeTblEntry *r, int levels)
{
	ListCell   *lc;

	if (r->rtekind != RTE_CTE || r->ctelevelsup != levels || r->self_reference || r->lateral)
		return NULL;
	foreach(lc, root->cteList)
	{
		CommonTableExpr *c = lfirst(lc);

		if (!strcmp(c->ctename, r->ctename) && !c->cterecursive &&
			c->ctematerialized == CTEMaterializeDefault && IsA(c->ctequery, Query))
			return c;
	}
	return NULL;
}
