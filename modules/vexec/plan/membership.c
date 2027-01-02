/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Plan filters that observe only membership of a key. */
#include "postgres.h"

#include "access/genam.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/transam.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_proc_d.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_type_d.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/tlist.h"
#include "parser/analyze.h"
#include "parser/parse_relation.h"
#include "parser/parser.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/acl.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"
#include "plan/shape.h"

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

/*
 * A small dimension lookup can drive many overlapping, parameterized bitmap
 * heap scans. An ARRAY InitPlan lets the btree combine those TIDs before the
 * heap visit. Keep both the dimension query and the original equality.
 */
bool
vexec_lookup_index(Oid relid, AttrNumber first, Oid equality, Oid coll,
			 AttrNumber second, Oid range_op)
{
	Relation rel = table_open(relid, NoLock);
	List *indexes = RelationGetIndexList(rel);
	ListCell *lc;
	bool found = false;

	foreach(lc, indexes)
	{
		Relation idx = try_index_open(lfirst_oid(lc), AccessShareLock);
		Form_pg_index def;

		if (!idx)
			continue;
		def = idx->rd_index;
		if (idx->rd_rel->relam == BTREE_AM_OID && def->indisvalid && !def->indcheckxmin &&
			def->indkey.values[0] == first && idx->rd_indcollation[0] == coll &&
			get_op_opfamily_strategy(equality, idx->rd_opfamily[0]) == BTEqualStrategyNumber &&
			RelationGetIndexPredicate(idx) == NIL)
		{
			if (second == InvalidAttrNumber)
				found = def->indisunique && def->indimmediate && def->indnkeyatts == 1;
			else
				found = def->indnkeyatts >= 2 && def->indkey.values[1] == second &&
					get_op_opfamily_strategy(range_op, idx->rd_opfamily[1]) == BTLessStrategyNumber;
		}
		index_close(idx, AccessShareLock);
		if (found)
			break;
	}
	list_free(indexes);
	table_close(rel, NoLock);
	return found;
}

/* In the local indexed time-series sweep, separate probes won for 1-8
 * keys and short windows (~360 rows/key). At 16-64 keys and 8640 rows/key
 * the combined bitmap won. Require a selective set and thousands of hits
 * per key, with a margin for histogram resolution.
 *
 * Count whole histogram bins in the window. Statistics only decide whether
 * the batched probe is worthwhile. Small scans and sparse keys stay native. */
static bool
many_probes(Oid relid, AttrNumber key, AttrNumber time, int keys,
			TimestampTz lo, TimestampTz hi)
{
	HeapTuple tuple;
	AttStatsSlot hist;
	double rows, distinct;
	bool enough = false;

	if (pg_class_aclcheck(relid, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
		return false;
	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
	if (!HeapTupleIsValid(tuple))
		return false;
	rows = ((Form_pg_class) GETSTRUCT(tuple))->reltuples;
	ReleaseSysCache(tuple);
	tuple = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(relid),
							Int16GetDatum(key), BoolGetDatum(false));
	if (!HeapTupleIsValid(tuple))
		return false;
	distinct = ((Form_pg_statistic) GETSTRUCT(tuple))->stadistinct;
	ReleaseSysCache(tuple);
	if (distinct < 0)
		distinct *= -rows;
	if (distinct < 8 * keys || rows < 4096 * distinct)
		return false;
	tuple = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(relid),
							Int16GetDatum(time), BoolGetDatum(false));
	if (!HeapTupleIsValid(tuple))
		return false;
	if (get_attstatsslot(&hist, tuple, STATISTIC_KIND_HISTOGRAM, InvalidOid, ATTSTATSSLOT_VALUES))
	{
		int bins = 0;

		if (hist.valuetype == TIMESTAMPTZOID && hist.nvalues > 1)
		{
			for (int i = 1; i < hist.nvalues; i++)
				if (DatumGetTimestampTz(hist.values[i - 1]) >= lo &&
					DatumGetTimestampTz(hist.values[i]) < hi)
					bins++;
			enough = rows * bins >= 4096 * distinct * (hist.nvalues - 1);
		}
		free_attstatsslot(&hist);
	}
	ReleaseSysCache(tuple);
	return enough;
}

/* An immediate unique index bounds the array even for stale statistics.
 * Accept only the uncorrelated, literal form of dimension.name IN (...). */
static int
lookup_keys(Query *sub)
{
	RangeTblEntry *dim;
	ScalarArrayOpExpr *filter;
	Var *name;
	ArrayExpr *array;
	ListCell *lc;
	int n;

	if (!plain_select(sub) || list_length(sub->rtable) != 1 ||
		list_length(sub->targetList) != 1 ||
		!local_column((Node *) linitial_node(TargetEntry, sub->targetList)->expr) ||
		!sub->jointree->quals || !IsA(sub->jointree->quals, ScalarArrayOpExpr))
		return 0;
	dim = linitial_node(RangeTblEntry, sub->rtable);
	filter = (ScalarArrayOpExpr *) sub->jointree->quals;
	if (!base_table(dim) || get_rel_persistence(dim->relid) == RELPERSISTENCE_TEMP ||
		!filter->useOr || filter->opno != TextEqualOperator ||
		!local_column(linitial(filter->args)) || !IsA(lsecond(filter->args), ArrayExpr))
		return 0;
	name = linitial_node(Var, filter->args);
	array = lsecond_node(ArrayExpr, filter->args);
	n = list_length(array->elements);
	if (n < 16 || n > 64 || array->multidims || array->element_typeid != TEXTOID)
		return 0;
	foreach(lc, array->elements)
		if (!IsA(lfirst(lc), Const) || lfirst_node(Const, lc)->constisnull)
			return 0;
	if (!vexec_lookup_index(dim->relid, name->varattno, filter->opno, filter->inputcollid,
					  InvalidAttrNumber, InvalidOid))
		return 0;
	return n;
}

void
vexec_batch_membership(Query *q)
{
	RangeTblEntry *fact;
	List *quals;
	ListCell *lc;
	SubLink *link = NULL;
	OpExpr *test;
	Var *key;
	OpExpr *lower = NULL, *upper = NULL;
	Var *time;
	ScalarArrayOpExpr *any;
	const GpCoreApi *core;
	int keys;

	if (!q->hasSubLinks || !q->groupClause || !q->hasAggs || !shape_plain(q) ||
		!vexec_enable_scan || !enable_bitmapscan || max_parallel_workers_per_gather < 2 ||
		max_parallel_workers < 2 || q->cteList || q->limitCount || q->limitOffset ||
		list_length(q->jointree->fromlist) != 1 ||
		!IsA(linitial(q->jointree->fromlist), RangeTblRef))
		return;
	quals = make_ands_implicit((Expr *) q->jointree->quals);
	if (list_length(quals) != 3)
		return;
	foreach(lc, quals)
	{
		Node *node = lfirst(lc);

		if (IsA(node, SubLink))
			link = (SubLink *) node;
		else if (IsA(node, OpExpr))
		{
			OpExpr *op = (OpExpr *) node;

			if (list_length(op->args) != 2 || !local_column(linitial(op->args)) ||
				!IsA(lsecond(op->args), Const) || lsecond_node(Const, op->args)->constisnull)
				return;
			switch (get_opcode(op->opno))
			{
				case F_TIMESTAMPTZ_GE: lower = op; break;
				case F_TIMESTAMPTZ_LT: upper = op; break;
				default: return;
			}
		}
	}
	if (!link || !upper || !lower || !equal(linitial(lower->args), linitial(upper->args)) ||
		link->subLinkType != ANY_SUBLINK || !IsA(link->testexpr, OpExpr))
		return;
	test = (OpExpr *) link->testexpr;
	if (test->opno != Int4EqualOperator || !local_column(linitial(test->args)) ||
		!IsA(lsecond(test->args), Param) || lsecond_node(Param, test->args)->paramkind != PARAM_SUBLINK)
		return;
	key = linitial_node(Var, test->args);
	time = linitial_node(Var, lower->args);
	fact = rt_fetch(key->varno, q->rtable);
	core = vexec_gp_core();
	if ((core && !core->is_single_node()) || time->varno != key->varno || !base_table(fact) ||
		get_rel_persistence(fact->relid) == RELPERSISTENCE_TEMP ||
		contain_volatile_functions((Node *) q))
		return;
	keys = lookup_keys(castNode(Query, link->subselect));
	if (!keys || !many_probes(fact->relid, key->varattno, time->varattno, keys,
							  DatumGetTimestampTz(lsecond_node(Const, lower->args)->constvalue),
							  DatumGetTimestampTz(lsecond_node(Const, upper->args)->constvalue)) ||
		!vexec_lookup_index(fact->relid, key->varattno, test->opno, InvalidOid, time->varattno, upper->opno))
		return;

	/* ANY and IN have the same duplicate, NULL and empty-set semantics. */
	link = copyObject(link);
	link->subLinkType = ARRAY_SUBLINK;
	link->testexpr = NULL;
	link->operName = NIL;
	any = makeNode(ScalarArrayOpExpr);
	any->opno = test->opno;
	any->useOr = true;
	any->args = list_make2(key, link);
	any->location = test->location;
	q->jointree->quals = (Node *) make_ands_explicit(list_make3(any, lower, upper));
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

/*
 * A validated CHECK on the measure must rule out negative int4 values.
 * Otherwise even two rows that never join could raise an overflow in the
 * new aggregate. Weak refutation admits NULL, just as CHECK does.
 */
static bool
nonnegative_measure(Oid relid, AttrNumber attno)
{
	Relation	rel = table_open(relid, NoLock);
	TupleDesc	desc = RelationGetDescr(rel);
	TupleConstr *checks = desc->constr;
	bool		safe = false;

	if (checks && !TupleDescAttr(desc, attno - 1)->attgenerated)
	{
		Var		   *measure = makeVar(1, attno, INT4OID, -1, InvalidOid, 0);
		Const	   *zero = shape_integer_const(INT4OID, 0);
		Expr	   *negative = make_opclause(Int4LessOperator, BOOLOID, false,
										  (Expr *) measure, (Expr *) zero,
										  InvalidOid, InvalidOid);

		for (int i = 0; i < checks->num_check; i++)
		{
			ConstrCheck *check = &checks->check[i];

			if (check->ccvalid && check->ccenforced &&
				predicate_refuted_by(list_make1(negative),
									 list_make1(stringToNode(check->ccbin)), true))
			{
				safe = true;
				break;
			}
		}
	}
	table_close(rel, NoLock);
	return safe;
}

/* Both aliases must be leaves joined once, by the same key to the
 * same outside column. Keep the other inner join conditions verbatim. */
static Var *
distance_edges(List *edges, Index a, Index b, Var **key, List **retained)
{
	Var		   *anchor = NULL;
	ListCell   *lc;
	bool		seen_a = false;
	bool		seen_b = false;

	foreach(lc, edges)
	{
		OpExpr	   *edge = lfirst(lc);
		Var		   *x, *y;

		if (!comparison((Node *) edge, true) || !local_column(linitial(edge->args)) ||
			!local_column(lsecond(edge->args)))
			return NULL;
		x = linitial(edge->args);
		y = lsecond(edge->args);
		if (y->varno == a || y->varno == b)
		{
			Var *tmp = x;

			x = y;
			y = tmp;
		}
		if (x->varno != a && x->varno != b)
		{
			*retained = lappend(*retained, edge);
			continue;
		}
		if (x->vartype != INT4OID || y->vartype != INT4OID ||
			y->varno == a || y->varno == b ||
			(x->varno == a ? seen_a : seen_b) ||
			(anchor && (!equal(anchor, y) || (*key)->varattno != x->varattno)))
			return NULL;
		seen_a |= x->varno == a;
		seen_b |= x->varno == b;
		/* Project key and measure from alias a, independent of join order. */
		if (!*key || x->varno == a)
			*key = x;
		anchor = y;
	}
	return seen_a && seen_b ? anchor : NULL;
}

/* A DISTINCT projection of the other inputs only needs to know whether
 * two different rows in a group are farther apart than the bound. Its
 * extrema witness that pair, including when some measures are NULL. */
static void
group_distance_witness(Query *q, bool ordered_consumer)
{
	List *filters, *edges = NIL, *from = NIL, *keep = NIL;
	ListCell *lc;
	OpExpr *ne, *gt, *absop, *diff;
	Var *a, *b, *key = NULL, *value, *other;
	Const *bound;
	RangeTblEntry *left, *right;
	Query *input, *groups;
	StringInfoData sql;
	List *retained = NIL;
	Var *anchor;
	Bitmapset *pk;
	Oid constraint;
	int member;

	if (!q->distinctClause || !shape_plain(q) || q->hasDistinctOn || q->hasAggs ||
		q->hasWindowFuncs || q->hasSubLinks || q->cteList || q->groupClause ||
		q->setOperations || q->limitCount || q->limitOffset ||
		list_length(q->jointree->fromlist) != 1 || vexec_gp_core())
		return;
	filters = make_ands_implicit((Expr *) q->jointree->quals);
	if (list_length(filters) != 2)
		return;
	ne = linitial(filters);
	gt = lsecond(filters);
	if (comparison((Node *) gt, false))
	{
		OpExpr *tmp = ne;
		ne = gt;
		gt = tmp;
	}
	if (!comparison((Node *) ne, false) || !IsA(gt, OpExpr) ||
		gt->opno >= FirstNormalObjectId || get_opcode(gt->opno) != F_INT4GT)
		return;
	a = linitial(ne->args);
	b = lsecond(ne->args);
	absop = linitial(gt->args);
	bound = lsecond(gt->args);
	if (!local_column((Node *) a) || !local_column((Node *) b) ||
		a->varno == b->varno || a->varattno != b->varattno || a->vartype != b->vartype ||
		!IsA(bound, Const) || bound->constisnull || DatumGetInt32(bound->constvalue) < 0 ||
		!IsA(absop, OpExpr) || absop->opno >= FirstNormalObjectId ||
		list_length(absop->args) != 1 || get_opcode(absop->opno) != F_INT4ABS)
		return;
	diff = linitial(absop->args);
	if (!IsA(diff, OpExpr) || diff->opno >= FirstNormalObjectId ||
		get_opcode(diff->opno) != F_INT4MI)
		return;
	value = linitial(diff->args);
	other = lsecond(diff->args);
	if (!local_column((Node *) value) || !local_column((Node *) other) ||
		value->vartype != INT4OID || other->vartype != INT4OID ||
		value->varattno != other->varattno ||
		!((value->varno == a->varno && other->varno == b->varno) ||
		  (value->varno == b->varno && other->varno == a->varno)))
		return;
	foreach(lc, q->targetList)
	{
		Var *v = (Var *) lfirst_node(TargetEntry, lc)->expr;
		if (!local_column((Node *) v) || v->varno == a->varno || v->varno == b->varno)
			return;
	}
	if (!vexec_inner_from(linitial(q->jointree->fromlist), NULL, &from, &edges))
		return;
	foreach(lc, from)
	{
		RangeTblRef *ref = lfirst_node(RangeTblRef, lc);
		if (!shape_base_input(q, rt_fetch(ref->rtindex, q->rtable)))
			return;
		if (ref->rtindex != a->varno && ref->rtindex != b->varno)
			keep = lappend(keep, ref);
	}
	left = rt_fetch(value->varno, q->rtable);
	right = rt_fetch(other->varno, q->rtable);
	if (left->relid != right->relid || !base_table(left) || !base_table(right) ||
		left->inh != right->inh)
		return;
	anchor = distance_edges(edges, value->varno, other->varno, &key, &retained);

	/* The extrema have distinct values and so belong to distinct rows.
	 * Prove that they also have distinct, non-NULL identifiers. */
	if (!anchor || !group_permitted(key, value) ||
		vexec_missing_execute((Node *) q, NULL))
		return;
	pk = get_primary_key_attnos(left->relid, false, &constraint);
	if (!bms_get_singleton_member(pk, &member) ||
		member != a->varattno - FirstLowInvalidHeapAttributeNumber ||
		!nonnegative_measure(left->relid, value->varattno))
		return;

	/* Use the normal aggregate planner. Preserve both original permission
	 * records, even though the physical scan now needs just one alias. */
	input = makeNode(Query);
	input->commandType = CMD_SELECT;
	input->jointree = makeFromExpr(list_make1(shape_ref(1)), NULL);
	input->rteperminfos = list_make1(copyObject(getRTEPermissionInfo(q->rteperminfos, left)));
	left = copyObject(left);
	left->perminfoindex = 1;
	input->rtable = list_make1(left);
	shape_column(input, (Expr *) key);
	shape_column(input, (Expr *) value);
	ChangeVarNodes((Node *) input->targetList, key->varno, 1, 0);

	initStringInfo(&sql);
	appendStringInfoString(&sql, "SELECT c1 FROM ");
	shape_placeholder(&sql, input);
	appendStringInfo(&sql, " src GROUP BY c1 HAVING pg_catalog.max(c2) "
					 "OPERATOR(pg_catalog.-) pg_catalog.min(c2) OPERATOR(pg_catalog.>) %d",
					 DatumGetInt32(bound->constvalue));
	groups = shape_parse(&sql);
	if (!groups)
		return;
	rt_fetch(1, groups->rtable)->subquery = input;
	q->rtable = lappend(q->rtable, shape_subquery(groups, "vexec_witness"));
	keep = lappend(keep, shape_ref(list_length(q->rtable)));
	retained = lappend(retained, make_opclause(Int4EqualOperator, BOOLOID, false,
											  (Expr *) anchor,
											  (Expr *) makeVar(list_length(q->rtable), 1, INT4OID, -1, InvalidOid, 0),
											  InvalidOid, InvalidOid));
	q->jointree = makeFromExpr(keep, (Node *) make_ands_explicit(retained));
	/* A window can observe the order of peers in the DISTINCT input.
	 * Prefer sorted uniqueness where possible, even after reducing the
	 * estimated cardinality makes a hash table look inexpensive. */
	if (ordered_consumer && grouping_is_sortable(q->distinctClause))
	{
		foreach(lc, q->distinctClause)
			lfirst_node(SortGroupClause, lc)->hashable = false;
	}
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
bool
vexec_inner_from(Node *n, JoinExpr *removed, List **from, List **quals)
{
	if (n == (Node *) removed)
		return vexec_inner_from(removed->larg, removed, from, quals);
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
		return vexec_inner_from(j->larg, removed, from, quals) &&
			vexec_inner_from(j->rarg, removed, from, quals);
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
			!vexec_inner_from(linitial(q->jointree->fromlist), j, &from, &edges))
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
		group_distance_witness(root, false);
		if (list_length(root->rtable) == 1)
		{
			RangeTblEntry *rte = rt_fetch(1, root->rtable);

			if (rte->rtekind == RTE_SUBQUERY && !rte->lateral && !rte->security_barrier)
				group_distance_witness(rte->subquery, root->hasWindowFuncs);
		}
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
