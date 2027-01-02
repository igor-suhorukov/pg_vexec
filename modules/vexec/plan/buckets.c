/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Route disjoint scalar aggregate inputs into groups in one base scan.
 * A final scalar aggregate restores one result even for an empty range. */
#include "postgres.h"

#include "access/table.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_statistic.h"
#include "miscadmin.h"
#include "utils/rel.h"
#include "utils/syscache.h"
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
	if (vexec_missing_execute((Node *) agg, NULL) || agg->agglevelsup || agg->aggorder || agg->aggfilter ||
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

typedef enum PriceLayout
{
	STANDARD_DISTINCT,
	PRICE_FREQUENCIES,
	PRICE_BITMAP_WORDS
} PriceLayout;

/* Fixed-scale numerics with at most nine digits have an injective int4
 * encoding, including a spare code for NaN. Statistics only choose the
 * layout. They never limit which observed values are counted. */
static PriceLayout
price_layout(Buckets *b, Var **price, int *multiplier)
{
	bool distinct = false;
	ListCell *lc;
	RangeTblEntry *r;
	HeapTuple stats;
	Relation rel;
	double rows, ndv, words, limit;
	int precision, scale, bound = 1;

	foreach(lc, b->states)
	{
		Aggref *a = lfirst_node(Aggref, lc);
		Var *v;
		if (a->aggstar)
			return STANDARD_DISTINCT;
		v = (Var *) linitial_node(TargetEntry, a->args)->expr;
		if (*price && !equal(v, *price))
			return STANDARD_DISTINCT;
		*price = v;
		distinct |= a->aggdistinct != NIL;
	}
	if (!distinct)
		return STANDARD_DISTINCT;
	precision = (((*price)->vartypmod - VARHDRSZ) >> 16) & 0xffff;
	scale = ((*price)->vartypmod - VARHDRSZ) & 0x7ff;
	if (precision < 1 || precision > 9 || scale > precision)
		return STANDARD_DISTINCT;
	for (int i = 0; i < precision; i++)
		bound *= 10;
	*multiplier = 1;
	for (int i = 0; i < scale; i++)
		*multiplier *= 10;
	r = rt_fetch(1, b->scan->rtable);
	stats = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(r->relid),
						   Int16GetDatum((*price)->varattno), BoolGetDatum(false));
	if (!HeapTupleIsValid(stats))
		return STANDARD_DISTINCT;
	ndv = ((Form_pg_statistic) GETSTRUCT(stats))->stadistinct;
	ReleaseSysCache(stats);
	rel = table_open(r->relid, NoLock);
	rows = rel->rd_rel->reltuples;
	table_close(rel, NoLock);
	if (ndv < 0)
		ndv *= -rows;
	if (ndv <= 0 || rows <= 0)
		return STANDARD_DISTINCT;
	/* Budget a hash entry and its aggregate states per observed price or
	 * per occupied word. Wide sparse domains can keep ordinary DISTINCT. */
	limit = work_mem * 1024.0 / (96.0 * list_length(b->ranges));
	words = 2.0 * bound / 64 + 3;
	if (words < ndv / 2 && words <= limit)
		return PRICE_BITMAP_WORDS;
	if (ndv <= limit && ndv * list_length(b->ranges) < rows / 4)
		return PRICE_FREQUENCIES;
	return STANDARD_DISTINCT;
}

/* First group by price, or by a 64-price word. Reconstruct AVG from the
 * same numeric sum and non-null count as the original transition. Keeping
 * the original numeric value preserves display scale and NaN semantics. */
static void
price_groups(StringInfo sql, Buckets *b, PriceLayout layout, int multiplier)
{
	ListCell *lc;
	bool bitmap = layout == PRICE_BITMAP_WORDS;

	appendStringInfoString(sql, " FROM (WITH partial AS MATERIALIZED (SELECT b,");
	if (bitmap)
		appendStringInfoString(sql, "code OPERATOR(pg_catalog.>>) 6 AS k,"
			"pg_catalog.bit_or(1::pg_catalog.int8 OPERATOR(pg_catalog.<<) "
			"(code OPERATOR(pg_catalog.&) 63)) AS bits,pg_catalog.sum(x) AS price,");
	else
		appendStringInfoString(sql, "code AS k,pg_catalog.min(x) AS price,");
	appendStringInfo(sql, "pg_catalog.count(*) AS n FROM (SELECT b,x,CASE WHEN x "
					 "OPERATOR(pg_catalog.=) 'NaN'::pg_catalog.numeric THEN '-2147483648'::pg_catalog.int4 "
					 "ELSE (x OPERATOR(pg_catalog.*) %d::pg_catalog.numeric)::pg_catalog.int4 END AS code "
					 "FROM (SELECT 0 AS b,NULL::pg_catalog.numeric AS x) src WHERE b IS NOT NULL "
					 "AND x IS NOT NULL) priced GROUP BY 1,2) SELECT b", multiplier);
	foreach(lc, b->states)
	{
		Aggref *a = lfirst_node(Aggref, lc);
		const char *expr;
		if (a->aggdistinct)
			expr = bitmap ? "pg_catalog.sum(pg_catalog.bit_count(bits::pg_catalog.bit(64)))::pg_catalog.int8" :
				"pg_catalog.count(*)";
		else if (a->aggfnoid == F_COUNT_ANY)
			expr = "pg_catalog.sum(n)::pg_catalog.int8";
		else
			expr = bitmap ? "pg_catalog.sum(price) OPERATOR(pg_catalog./) pg_catalog.sum(n)" :
				"pg_catalog.sum(price OPERATOR(pg_catalog.*) n) OPERATOR(pg_catalog./) pg_catalog.sum(n)";
		appendStringInfo(sql, ",%s AS s%d", expr, foreach_current_index(lc) + 1);
	}
	appendStringInfoString(sql, " FROM partial GROUP BY b) totals");
}

static Query *
bucket_query(Buckets *b)
{
	StringInfoData sql;
	ParseState *parser;
	Query *pivot, *groups, *scan;
	CaseExpr *route = makeNode(CaseExpr);
	Bucket *lo = linitial(b->ranges), *hi = lo;
	Var *price = NULL;
	int multiplier = 0;
	PriceLayout layout = price_layout(b, &price, &multiplier);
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
	if (layout != STANDARD_DISTINCT)
		price_groups(&sql, b, layout, multiplier);
	else
	{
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
	}
	parser = make_parsestate(NULL);
	parser->p_sourcetext = sql.data;
	pivot = transformStmt(parser, linitial_node(RawStmt, raw_parser(sql.data, RAW_PARSE_DEFAULT))->stmt);
	free_parsestate(parser);
	if (vexec_missing_execute((Node *) pivot, NULL))
		return NULL;
	groups = rt_fetch(1, pivot->rtable)->subquery;
	if (layout != STANDARD_DISTINCT)
	{
		Query *partial = castNode(Query, linitial_node(CommonTableExpr, groups->cteList)->ctequery);
		groups = rt_fetch(1, partial->rtable)->subquery;
	}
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
	if (layout != STANDARD_DISTINCT)
		lsecond_node(TargetEntry, scan->targetList)->expr = (Expr *) copyObject(price);
	else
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
