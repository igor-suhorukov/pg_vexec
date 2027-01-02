/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Share a narrow, bounded inner-join input between a grouped SUM and an
 * independent scalar SUM used in HAVING. Keep both aggregate transitions
 * and the comparison unchanged, including NULL and integer overflow behavior. */
#include "postgres.h"

#include "access/table.h"
#include "access/htup_details.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_proc.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/planner.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "partitioning/partdesc.h"
#include "utils/acl.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"

#include "gp_core_api.h"
#include "vexec.h"
#include "motion/motion.h"
#include "plan/plan.h"
#include "plan/shape.h"

#define MAX_SHARED_INPUTS 8

typedef struct SharedExpr
{
	Aggref *sum;
	SubLink *link;
	bool allow_link;
} SharedExpr;

typedef struct SharedInput
{
	Var *key;
	Var *value;
	Index group_index;
	SubLink *link;
	Query *scalar;
} SharedInput;

static bool
unsafe_function(Oid func, void *context)
{
	return func >= FirstNormalObjectId || func_volatile(func) != PROVOLATILE_IMMUTABLE;
}

/* Both consumers evaluate the same predicates. Immutable builtin arithmetic
 * is allowed here, including a computed integer dimension key. */
static bool
unsafe_input(Node *n, void *context)
{
	if (!n)
		return false;
	if (IsA(n, Var))
		return !shape_var(n);
	if (IsA(n, Const))
		return false;
	if (!IsA(n, OpExpr) && !IsA(n, FuncExpr) && !IsA(n, RelabelType) &&
		!IsA(n, BoolExpr) && !IsA(n, NullTest) && !IsA(n, BooleanTest) &&
		!IsA(n, ScalarArrayOpExpr) && !IsA(n, ArrayExpr))
		return true;
	return check_functions_in_node(n, unsafe_function, NULL) ||
		expression_tree_walker(n, unsafe_input, context);
}

static Var *
sum_column(Aggref *a)
{
	if ((a->aggfnoid != F_SUM_INT2 && a->aggfnoid != F_SUM_INT4 && a->aggfnoid != F_SUM_INT8) ||
		a->aggdistinct || a->aggorder || a->aggfilter || a->agglevelsup ||
		a->aggdirectargs || a->aggvariadic || list_length(a->args) != 1)
		return NULL;
	return shape_var((Node *) linitial_node(TargetEntry, a->args)->expr);
}

/* Outside the aggregates, allow only immutable builtin expressions. The
 * scalar subquery is inspected separately, before any input is moved. */
static bool
inspect_expression(Node *n, SharedExpr *e)
{
	if (!n)
		return false;
	if (IsA(n, Aggref))
	{
		if (e->sum || !sum_column((Aggref *) n))
			return true;
		e->sum = (Aggref *) n;
		return false;
	}
	if (IsA(n, SubLink))
	{
		SubLink *link = (SubLink *) n;

		if (!e->allow_link || e->link || link->subLinkType != EXPR_SUBLINK ||
			link->testexpr || !IsA(link->subselect, Query))
			return true;
		e->link = link;
		return false;
	}
	if (IsA(n, Const))
		return false;
	if (!IsA(n, OpExpr) && !IsA(n, FuncExpr) && !IsA(n, RelabelType) &&
		!IsA(n, BoolExpr) && !IsA(n, NullTest) && !IsA(n, BooleanTest))
		return true;
	return check_functions_in_node(n, unsafe_function, NULL) ||
		expression_tree_walker(n, inspect_expression, e);
}

static bool
plain_input(Query *q, int count)
{
	if (!shape_plain(q) || !shape_base_inputs(q) || q->windowClause ||
		q->setOperations || q->cteList || q->distinctClause || q->limitCount ||
		q->limitOffset || list_length(q->jointree->fromlist) != count ||
		list_length(q->rtable) != count + q->hasGroupRTE ||
		unsafe_input(q->jointree->quals, NULL))
		return false;
	foreach_ptr(Node, from, q->jointree->fromlist)
		if (!IsA(from, RangeTblRef) || ((RangeTblRef *) from)->rtindex != foreach_current_index(from) + 1)
			return false;
	return true;
}

/* A many-to-one dimension join bounds the size of the materialized input.
 * Use the same unique B-tree check as the indexed membership rewrite. */
static bool
bounded_join(Query *q, int fact, int count)
{
	List *quals = make_ands_implicit((Expr *) q->jointree->quals);
	Bitmapset *joined = bms_make_singleton(fact);

	while (bms_num_members(joined) < count)
	{
		int before = bms_num_members(joined);

		foreach_ptr(Node, qual, quals)
		{
			OpExpr *op;

			if (!IsA(qual, OpExpr))
				continue;
			op = (OpExpr *) qual;
			if (list_length(op->args) != 2)
				continue;
			for (int side = 0; side < 2; side++)
			{
				Var *key = shape_var(list_nth(op->args, side));
				Node *probe = list_nth(op->args, 1 - side);
				Bitmapset *refs;

				if (!key || bms_is_member(key->varno, joined) ||
					key->vartype != exprType(probe) || !shape_key_equality(op, key))
					continue;
				refs = pull_varnos(NULL, probe);
				if (bms_is_empty(refs) || !bms_is_subset(refs, joined))
					continue;
				if (vexec_lookup_index(rt_fetch(key->varno, q->rtable)->relid, key->varattno,
									   op->opno, key->varcollid, InvalidAttrNumber, InvalidOid))
					joined = bms_add_member(joined, key->varno);
			}
		}
		if (bms_num_members(joined) == before)
			return false;
	}
	return true;
}

/* Estimate the actual join output with core's statistics and join selectivity.
 * Plan only the projected input, in a separate planner state: the estimate
 * needs no executable plan, vector alternatives, or changes to the caller's
 * query. A shared input makes both consumers serial. With parallel fact paths,
 * allow only selective inputs: gathering all the raw rows can cost much more
 * than gathering the original partial aggregates. The serial materialization
 * also costs more than repeating a scan when most fact rows survive. */
static bool
selective_input(Query *rows, PlannerGlobal *glob, int fact, double largest)
{
	MemoryContext scratch = AllocSetContextCreate(CurrentMemoryContext,
												 "vexec shared input estimate",
												 ALLOCSET_SMALL_SIZES);
	MemoryContext oldcontext = MemoryContextSwitchTo(scratch);
	PlannerGlobal *estimate = makeNode(PlannerGlobal);
	PlannerInfo *root;
	RelOptInfo *factrel;
	Path *path;
	double filtered;
	double limit;
	bool share;

	estimate->boundParams = glob->boundParams;
	estimate->parallelModeOK = glob->parallelModeOK;
	estimate->maxParallelHazard = glob->maxParallelHazard;
	estimate->default_pgs_mask = glob->default_pgs_mask;
	root = subquery_planner(estimate, copyObject(rows), NULL, NULL, NULL,
							false, 0.0, NULL);
	path = get_cheapest_fractional_path(fetch_upper_rel(root, UPPERREL_FINAL, NULL), 0.0);
	factrel = root->simple_rel_array[fact];
	if (factrel && factrel->tuples > 0)
		largest = Min(largest, factrel->tuples);
	/* A computed join key may have no distinct-value statistics. Estimate
	 * selectivity from the base restrictions as well, assuming the unique
	 * dimension joins themselves do not discard additional fact rows. */
	filtered = largest;
	for (int i = 1; i <= list_length(rows->rtable); i++)
	{
		RelOptInfo *rel = root->simple_rel_array[i];

		if (rel && rel->tuples > 0)
			filtered *= Min(rel->rows / rel->tuples, 1.0);
	}
	/* Measured break-even: 5% versus 10% with parallel input paths,
	 * and about 50-60% for serial scans. Small inputs within a batch
	 * need no such fractional bound. */
	limit = factrel && factrel->partial_pathlist ? largest / 16.0 : largest / 2.0;
	share = Max(path->rows, filtered) <= Max(limit, (double) vexec_batch_rows);
	if (estimate->partition_directory)
		DestroyPartitionDirectory(estimate->partition_directory);
	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(scratch);
	return share;
}

/* The shared tuple consists of two fixed-width values. Keep its estimated
 * materialization comfortably smaller than a scan of the fact heap and
 * within work_mem even without crediting the dimension filters. */
static bool
worth_sharing(Query *q, Query *sub, Query *rows, int count, PlannerGlobal *glob)
{
	double largest = 0;
	double fact_bytes = 0;
	int fact = 0;
	double bytes;

	for (int i = 1; i <= count; i++)
	{
		RangeTblEntry *r = rt_fetch(i, q->rtable);
		RangeTblEntry *other = rt_fetch(i, sub->rtable);
		Relation rel;
		RTEPermissionInfo *a, *b;

		if (!equal(r, other) || (r->inh && has_subclass(r->relid)))
			return false;
		a = getRTEPermissionInfo(q->rteperminfos, r);
		b = getRTEPermissionInfo(sub->rteperminfos, other);
		if (a->requiredPerms != ACL_SELECT || b->requiredPerms != ACL_SELECT)
			return false;
		rel = table_open(r->relid, NoLock);
		if (rel->rd_rel->relam != HEAP_TABLE_AM_OID || rel->rd_rel->reltuples <= 0)
		{
			table_close(rel, NoLock);
			return false;
		}
		if (rel->rd_rel->reltuples > largest)
		{
			largest = rel->rd_rel->reltuples;
			fact_bytes = (double) rel->rd_rel->relpages * BLCKSZ;
			fact = i;
		}
		table_close(rel, NoLock);
	}
	bytes = largest * (MAXALIGN(SizeofMinimalTupleHeader) + 2 * sizeof(Datum) + 2 * sizeof(void *));
	return largest >= Max(vexec_min_rows, 8192) && bytes <= work_mem * 1024.0 &&
		bytes * 3 <= fact_bytes && bounded_join(q, fact, count) &&
		selective_input(rows, glob, fact, largest);
}

static Node *
rebind_input(Node *n, SharedInput *input)
{
	if (!n)
		return NULL;
	if (IsA(n, Var))
	{
		Var *v = (Var *) n;
		Index index = 1;
		AttrNumber column = 2;

		if (input->group_index && v->varno == input->group_index)
		{
			index = 2;
			column = v->varattno;
		}
		else if (v->varno == input->key->varno && v->varattno == input->key->varattno)
			column = 1;
		else
			Assert(v->varno == input->value->varno && v->varattno == input->value->varattno);
		return (Node *) makeVar(index, column, v->vartype, v->vartypmod, v->varcollid, 0);
	}
	if (n == (Node *) input->link)
	{
		SubLink *link = copyObject(input->link);

		link->subselect = (Node *) input->scalar;
		return (Node *) link;
	}
	return expression_tree_mutator(n, rebind_input, input);
}

void
vexec_share_aggregate_input(Query *q, PlannerGlobal *glob)
{
	int count = list_length(q->rtable) - 1;
	RangeTblEntry *group, *root_ref, *scalar_ref;
	Query *sub, *rows, *shell;
	CommonTableExpr *cte;
	SharedExpr having = {.allow_link = true}, scalar = {0};
	SharedInput input = {0};
	Aggref *sum;
	Var *group_var;
	TargetEntry *key_target;
	StringInfoData sql;
	const GpCoreApi *core;

	if (count < 2 || count > MAX_SHARED_INPUTS || !q->hasAggs || !q->hasSubLinks ||
		!q->hasGroupRTE || !q->havingQual || list_length(q->groupClause) != 1 ||
		list_length(q->targetList) != 2 || !plain_input(q, count))
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;
	group = llast_node(RangeTblEntry, q->rtable);
	if (group->rtekind != RTE_GROUP || list_length(group->groupexprs) != 1 ||
		!(input.key = shape_var(linitial(group->groupexprs))) ||
		(input.key->vartype != INT2OID && input.key->vartype != INT4OID && input.key->vartype != INT8OID))
		return;
	key_target = get_sortgroupclause_tle(linitial_node(SortGroupClause, q->groupClause), q->targetList);
	group_var = shape_var((Node *) key_target->expr);
	if (key_target->resjunk || !group_var || group_var->varno != count + 1 || group_var->varattno != 1)
		return;
	{
		TargetEntry *other = key_target == linitial(q->targetList) ? lsecond(q->targetList) : linitial(q->targetList);

		if (other->resjunk || !IsA(other->expr, Aggref))
			return;
		sum = (Aggref *) other->expr;
	}
	if (!(input.value = sum_column(sum)) || inspect_expression(q->havingQual, &having) ||
		!having.sum || !equal(sum, having.sum) || !having.link)
		return;
	sub = castNode(Query, having.link->subselect);
	if (!sub->hasAggs || sub->hasSubLinks || sub->hasGroupRTE || sub->groupClause ||
		sub->havingQual || sub->sortClause || list_length(sub->targetList) != 1 ||
		!plain_input(sub, count) || !equal(q->jointree, sub->jointree) ||
		inspect_expression((Node *) linitial_node(TargetEntry, sub->targetList)->expr, &scalar) ||
		!scalar.sum || !equal(sum, scalar.sum))
		return;

	rows = shape_rows(q);
	shape_column(rows, (Expr *) input.key);
	shape_column(rows, (Expr *) input.value);
	if (!worth_sharing(q, sub, rows, count, glob))
		return;
	for (int i = 1; i <= count; i++)
	{
		RTEPermissionInfo *a = getRTEPermissionInfo(rows->rteperminfos, rt_fetch(i, rows->rtable));
		RTEPermissionInfo *b = getRTEPermissionInfo(sub->rteperminfos, rt_fetch(i, sub->rtable));

		a->selectedCols = bms_union(a->selectedCols, b->selectedCols);
	}
	initStringInfo(&sql);
	appendStringInfoString(&sql, "WITH vexec_shared_input AS MATERIALIZED ");
	shape_placeholder(&sql, rows);
	appendStringInfoString(&sql, " SELECT * FROM vexec_shared_input");
	shell = shape_parse(&sql);
	if (!shell)
		return;
	cte = linitial_node(CommonTableExpr, shell->cteList);
	cte->ctequery = (Node *) rows;
	cte->cterefcount = 2;
	root_ref = rt_fetch(1, shell->rtable);
	scalar_ref = copyObject(root_ref);
	scalar_ref->ctelevelsup = 1;

	input.scalar = copyObject(sub);
	input.scalar->targetList = (List *) rebind_input((Node *) sub->targetList, &input);
	input.scalar->rtable = list_make1(scalar_ref);
	input.scalar->rteperminfos = NIL;
	input.scalar->jointree = makeFromExpr(list_make1(shape_ref(1)), NULL);

	input.group_index = count + 1;
	input.link = having.link;
	group = copyObject(group);
	group->groupexprs = (List *) rebind_input((Node *) group->groupexprs, &input);
	q->targetList = (List *) rebind_input((Node *) q->targetList, &input);
	q->havingQual = rebind_input(q->havingQual, &input);
	q->rtable = list_make2(root_ref, group);
	q->rteperminfos = NIL;
	q->jointree = makeFromExpr(list_make1(shape_ref(1)), NULL);
	q->cteList = list_make1(cte);
}
