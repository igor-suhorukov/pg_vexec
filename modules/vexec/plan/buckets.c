/* SPDX-License-Identifier: Apache-2.0 */
/* Route disjoint scalar aggregate inputs into groups in one base scan.
 * A final scalar aggregate restores one result even for an empty range. */
#include "postgres.h"

#include "access/table.h"
#include "catalog/pg_inherits.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "plan/plan.h"

typedef struct Bucket
{
	Node *predicate;
	int64 low, high;
	Node *lower, *upper;
} Bucket;

typedef struct BucketOutput
{
	SubLink *link;
	int bucket, state;
} BucketOutput;

typedef struct Buckets
{
	Query *scan;
	Var *key;
	List *ranges;
	List *states;
	List *outputs;
	Bitmapset *selected;
	int index;
} Buckets;

static bool
integer_type(Oid type)
{
	return type == INT2OID || type == INT4OID || type == INT8OID;
}

static bool
range_bounds(Query *q, Buckets *b, Bucket *range)
{
	List *quals = list_copy(make_ands_implicit((Expr *) q->jointree->quals));
	Var *key = b->key;
	bool lower = false, upper = false;
	ListCell *lc;

	foreach(lc, quals)
	{
		OpExpr *op = lfirst(lc);
		Var *v;
		Const *c;
		char *name;
		int64 value;

		if (is_andclause(op))
		{
			quals = list_concat(quals, ((BoolExpr *) op)->args);
			continue;
		}
		if (!IsA(op, OpExpr) || op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
			continue;
		v = linitial(op->args);
		c = lsecond(op->args);
		if (!IsA(v, Var) || v->varno != 1 || v->varlevelsup || v->varattno <= 0 ||
			!integer_type(v->vartype) || !IsA(c, Const) || c->constisnull || !integer_type(c->consttype))
			continue;
		name = get_opname(op->opno);
		if (strcmp(name, ">=") && strcmp(name, "<="))
			continue;
		if (key && !equal(key, v))
			return false;
		key = v;
		value = c->consttype == INT8OID ? DatumGetInt64(c->constvalue) :
			c->consttype == INT4OID ? DatumGetInt32(c->constvalue) : DatumGetInt16(c->constvalue);
		if (name[0] == '>')
		{
			if (!lower || value > range->low)
			{
				range->lower = (Node *) op;
				range->low = value;
			}
			lower = true;
		}
		else
		{
			if (!upper || value < range->high)
			{
				range->upper = (Node *) op;
				range->high = value;
			}
			upper = true;
		}
	}
	if (!lower || !upper || range->low > range->high)
		return false;
	b->key = key;
	range->predicate = q->jointree->quals;
	return true;
}

static bool
add_output(Query *q, TargetEntry *t, SubLink *link, Buckets *b)
{
	RangeTblEntry *r;
	RTEPermissionInfo *perm;
	Aggref *agg;
	Bucket *range;
	BucketOutput *output;
	ListCell *lc;
	int bucket = 0, state = 0;

	if (q->commandType != CMD_SELECT || !q->hasAggs || q->hasRowSecurity || q->hasSubLinks ||
		q->groupClause || q->groupingSets || q->havingQual || q->rowMarks || q->cteList ||
		q->setOperations || q->windowClause || q->hasTargetSRFs || q->distinctClause ||
		q->limitCount || q->limitOffset || q->sortClause || list_length(q->rtable) != 1 ||
		!q->jointree || list_length(q->jointree->fromlist) != 1 || !q->jointree->quals ||
		!IsA(linitial(q->jointree->fromlist), RangeTblRef) || !IsA(t->expr, Aggref) || t->resjunk ||
		list_length(b->outputs) >= 128 || vexec_unsafe_merge_predicate(q->jointree->quals, NULL))
		return false;
	r = rt_fetch(1, q->rtable);
	if (r->rtekind != RTE_RELATION || r->relkind != RELKIND_RELATION || !r->perminfoindex ||
		r->tablesample || r->securityQuals || r->lateral || (r->inh && has_subclass(r->relid)))
		return false;
	perm = getRTEPermissionInfo(q->rteperminfos, r);
	if (b->scan)
	{
		RangeTblEntry *first = rt_fetch(1, b->scan->rtable);
		if (r->relid != first->relid || r->inh != first->inh ||
			perm->checkAsUser != getRTEPermissionInfo(b->scan->rteperminfos, first)->checkAsUser)
			return false;
	}
	else
		b->scan = q;
	agg = (Aggref *) t->expr;
	if (agg->agglevelsup || agg->aggorder || agg->aggfilter ||
		(agg->aggdistinct && (agg->aggfnoid != F_COUNT_ANY || list_length(agg->aggdistinct) != 1)))
		return false;
	if (agg->aggfnoid != F_COUNT_ || !agg->aggstar)
	{
		Var *v;
		if ((agg->aggfnoid != F_AVG_NUMERIC && agg->aggfnoid != F_COUNT_ANY) || list_length(agg->args) != 1)
			return false;
		v = (Var *) linitial_node(TargetEntry, agg->args)->expr;
		if (!IsA(v, Var) || v->varlevelsup || v->varno != 1 || v->varattno <= 0 ||
			v->vartype != NUMERICOID || v->vartypmod < VARHDRSZ)
			return false;
	}
	range = palloc0(sizeof(*range));
	if (!range_bounds(q, b, range))
		return false;
	foreach(lc, b->ranges)
	{
		Bucket *other = lfirst(lc);
		if (equal(other->predicate, range->predicate))
		{
			bucket = foreach_current_index(lc) + 1;
			break;
		}
		if (range->low <= other->high && range->high >= other->low)
			return false;
	}
	if (!bucket)
	{
		b->ranges = lappend(b->ranges, range);
		bucket = list_length(b->ranges);
	}
	foreach(lc, b->states)
		if (equal(lfirst(lc), agg))
			state = foreach_current_index(lc) + 1;
	if (!state)
	{
		b->states = lappend(b->states, agg);
		state = list_length(b->states);
	}
	b->selected = bms_union(b->selected, perm->selectedCols);
	output = palloc(sizeof(*output));
	output->link = link;
	output->bucket = bucket;
	output->state = state;
	b->outputs = lappend(b->outputs, output);
	return true;
}

static bool
collect_sublinks(Node *n, Buckets *b)
{
	if (!n)
		return false;
	if (IsA(n, SubLink))
	{
		SubLink *link = (SubLink *) n;
		Query *q = castNode(Query, link->subselect);
		return link->subLinkType != EXPR_SUBLINK || list_length(q->targetList) != 1 ||
			!add_output(q, linitial_node(TargetEntry, q->targetList), link, b);
	}
	return expression_tree_walker(n, collect_sublinks, b);
}

static Node *
replace_sublinks(Node *n, Buckets *b)
{
	if (n && IsA(n, SubLink))
	{
		ListCell *lc;
		foreach(lc, b->outputs)
		{
			BucketOutput *o = lfirst(lc);
			if (n == (Node *) o->link)
				return (Node *) makeVar(b->index, foreach_current_index(lc) + 1,
										exprType(n), exprTypmod(n), exprCollation(n), 0);
		}
	}
	return expression_tree_mutator(n, replace_sublinks, b);
}

static Query *
bucket_query(Buckets *b)
{
	StringInfoData sql;
	ParseState *parser;
	Query *pivot, *groups, *scan;
	CaseExpr *route = makeNode(CaseExpr);
	Bucket *lo = linitial(b->ranges), *hi = lo;
	ListCell *lc;

	initStringInfo(&sql);
	appendStringInfoString(&sql, "SELECT ");
	foreach(lc, b->outputs)
	{
		BucketOutput *o = lfirst(lc);
		Aggref *a = list_nth(b->states, o->state - 1);
		bool count = a->aggfnoid == F_COUNT_ || a->aggfnoid == F_COUNT_ANY;
		appendStringInfo(&sql, "%s%spg_catalog.max(CASE WHEN b OPERATOR(pg_catalog.=) %d "
						 "THEN s%d END)%s AS v%d", lc == list_head(b->outputs) ? "" : ",",
						 count ? "coalesce(" : "", o->bucket, o->state,
						 count ? ",0::pg_catalog.int8)" : "", foreach_current_index(lc) + 1);
	}
	appendStringInfoString(&sql, " FROM (SELECT b");
	foreach(lc, b->states)
	{
		int i = foreach_current_index(lc) + 1;
		Aggref *a = lfirst(lc);
		if (a->aggstar)
			appendStringInfo(&sql, ",pg_catalog.count(*) AS s%d", i);
		else if (a->aggfnoid == F_COUNT_ANY)
			appendStringInfo(&sql, ",pg_catalog.count(%sx%d) AS s%d", a->aggdistinct ? "DISTINCT " : "", i, i);
		else
			appendStringInfo(&sql, ",pg_catalog.avg(x%d) AS s%d", i, i);
	}
	appendStringInfoString(&sql, " FROM (SELECT 0 AS b");
	foreach(lc, b->states)
		if (!lfirst_node(Aggref, lc)->aggstar)
			appendStringInfo(&sql, ",NULL::pg_catalog.numeric AS x%d", foreach_current_index(lc) + 1);
	appendStringInfoString(&sql, ") src WHERE b IS NOT NULL GROUP BY b) totals");
	parser = make_parsestate(NULL);
	parser->p_sourcetext = sql.data;
	pivot = transformStmt(parser, linitial_node(RawStmt, raw_parser(sql.data, RAW_PARSE_DEFAULT))->stmt);
	free_parsestate(parser);
	if (vexec_missing_execute((Node *) pivot, NULL))
		return NULL;
	groups = rt_fetch(1, pivot->rtable)->subquery;
	scan = rt_fetch(1, groups->rtable)->subquery;
	scan->rtable = copyObject(b->scan->rtable);
	scan->rteperminfos = copyObject(b->scan->rteperminfos);
	getRTEPermissionInfo(scan->rteperminfos, rt_fetch(1, scan->rtable))->selectedCols = b->selected;
	scan->jointree = makeFromExpr(copyObject(b->scan->jointree->fromlist), NULL);
	route->casetype = INT4OID;
	route->location = -1;
	route->defresult = (Expr *) makeNullConst(INT4OID, -1, InvalidOid);
	foreach(lc, b->ranges)
	{
		Bucket *r = lfirst(lc);
		CaseWhen *w = makeNode(CaseWhen);
		if (r->low < lo->low)
			lo = r;
		if (r->high > hi->high)
			hi = r;
		w->expr = (Expr *) copyObject(r->predicate);
		w->result = (Expr *) makeConst(INT4OID, -1, InvalidOid, 4,
									  Int32GetDatum(foreach_current_index(lc) + 1), false, true);
		w->location = -1;
		route->args = lappend(route->args, w);
	}
	scan->jointree->quals = (Node *) make_andclause(list_make2(copyObject(lo->lower), copyObject(hi->upper)));
	linitial_node(TargetEntry, scan->targetList)->expr = (Expr *) route;
	{
		int att = 1;
		foreach(lc, b->states)
		{
			Aggref *a = lfirst(lc);
			if (!a->aggstar)
				list_nth_node(TargetEntry, scan->targetList, att++)->expr =
					copyObject(linitial_node(TargetEntry, a->args)->expr);
		}
	}
	return pivot;
}

/* A Cartesian product of scalar aggregate branches has exactly one row.
 * Verify every outer reference before replacing the product with a pivot. */
static int *
collect_product(Query *q, Buckets *b)
{
	int count = list_length(q->rtable);
	int *offsets;
	ListCell *lc;

	if (count < 2 || count > 128 || count != list_length(q->jointree->fromlist) ||
		q->jointree->quals || q->rteperminfos || q->distinctClause ||
		contain_var_clause(q->limitCount) || contain_var_clause(q->limitOffset))
		return NULL;
	offsets = palloc0_array(int, count);
	foreach(lc, q->jointree->fromlist)
	{
		int i = foreach_current_index(lc);
		RangeTblEntry *r = rt_fetch(i + 1, q->rtable);
		ListCell *tc;
		if (!IsA(lfirst(lc), RangeTblRef) || lfirst_node(RangeTblRef, lc)->rtindex != i + 1 ||
			r->rtekind != RTE_SUBQUERY || r->lateral || r->security_barrier)
			return NULL;
		offsets[i] = list_length(b->outputs);
		foreach(tc, r->subquery->targetList)
			if (!add_output(r->subquery, lfirst_node(TargetEntry, tc), NULL, b))
				return NULL;
	}
	foreach(lc, q->targetList)
	{
		Var *v = (Var *) lfirst_node(TargetEntry, lc)->expr;
		if (!IsA(v, Var) || v->varlevelsup || v->varnullingrels || v->varno < 1 ||
			v->varno > count || v->varattno <= 0 ||
			v->varattno > list_length(rt_fetch(v->varno, q->rtable)->subquery->targetList))
			return NULL;
	}
	return offsets;
}

void
vexec_route_aggregates(Query *q)
{
	Buckets b = {0};
	Query *pivot;
	RangeTblEntry *r;
	RangeTblRef *ref;
	List *names = NIL;
	ListCell *lc;
	int *offsets = NULL;

	if (q->commandType != CMD_SELECT || q->hasAggs || q->hasRowSecurity ||
		q->hasModifyingCTE || q->cteList || q->setOperations || q->rowMarks || q->hasTargetSRFs ||
		q->windowClause || q->groupClause || q->havingQual || !q->jointree)
		return;
	if (q->hasSubLinks)
	{
		if (collect_sublinks((Node *) q->targetList, &b))
			return;
	}
	else if ((offsets = collect_product(q, &b)) == NULL)
		return;
	if (list_length(b.ranges) < 2)
		return;
	pivot = bucket_query(&b);
	if (!pivot)
		return;
	foreach(lc, pivot->targetList)
		names = lappend(names, makeString(lfirst_node(TargetEntry, lc)->resname));
	r = makeNode(RangeTblEntry);
	r->rtekind = RTE_SUBQUERY;
	r->eref = makeAlias("__vexec_buckets", names);
	r->subquery = pivot;
	r->inFromCl = true;
	if (offsets)
	{
		foreach(lc, q->targetList)
		{
			TargetEntry *t = lfirst_node(TargetEntry, lc);
			Var *v = (Var *) t->expr;
			t->expr = (Expr *) makeVar(1, offsets[v->varno - 1] + v->varattno,
									   v->vartype, v->vartypmod, v->varcollid, 0);
		}
		q->rtable = NIL;
		q->jointree->fromlist = NIL;
	}
	q->rtable = lappend(q->rtable, r);
	ref = makeNode(RangeTblRef);
	b.index = ref->rtindex = list_length(q->rtable);
	q->jointree->fromlist = lappend(q->jointree->fromlist, ref);
	if (!offsets)
		q->targetList = (List *) replace_sublinks((Node *) q->targetList, &b);
	q->hasSubLinks = checkExprHasSubLink((Node *) q);
}
