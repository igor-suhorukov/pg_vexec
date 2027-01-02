/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Compute nested subtotal levels from the states of the previous level.
 * The generated query contains only catalog types and generated column names.
 * Bind the original input tree after analysis to retain its Vars and ACLs. */
#include "postgres.h"

#include "access/table.h"
#include "catalog/pg_proc_d.h"
#include "catalog/pg_statistic.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/ruleutils.h"
#include "utils/syscache.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "plan/plan.h"

#define MAX_CASCADE_KEYS 8

static bool
outer_reference(Node *n, void *context)
{
	if (!n)
		return false;
	if (IsA(n, Var))
		return ((Var *) n)->varlevelsup != 0;
	return expression_tree_walker(n, outer_reference, context);
}

static bool
cascade_input(Query *q, double *largest)
{
	ListCell *lc;

	if (q->commandType != CMD_SELECT || !q->hasAggs || !q->hasGroupRTE ||
		q->hasRowSecurity || q->hasTargetSRFs || q->hasSubLinks || q->windowClause ||
		q->cteList || q->havingQual || q->rowMarks || q->setOperations || q->constraintDeps ||
		list_length(q->groupingSets) != 1 ||
		llast_node(RangeTblEntry, q->rtable)->rtekind != RTE_GROUP)
		return false;
	foreach(lc, q->rtable)
	{
		RangeTblEntry *r = lfirst_node(RangeTblEntry, lc);
		Relation rel;

		if (r->rtekind == RTE_JOIN || r->rtekind == RTE_GROUP)
			continue;
		if (r->rtekind != RTE_RELATION || r->relkind != RELKIND_RELATION ||
			r->lateral || r->tablesample || r->securityQuals || !r->perminfoindex ||
			OidIsValid(getRTEPermissionInfo(q->rteperminfos, r)->checkAsUser))
			return false;
		rel = table_open(r->relid, NoLock);
		*largest = Max(*largest, rel->rd_rel->reltuples);
		table_close(rel, NoLock);
	}
	return *largest >= 4096 && !contain_volatile_functions((Node *) q) &&
		!query_tree_walker(q, outer_reference, NULL, QTW_IGNORE_RC_SUBQUERIES);
}

/* Only keys with an unambiguous representative under grouping equality. */
static int
cascade_keys(Query *q, RangeTblEntry *group, Expr **keys, int *positions)
{
	GroupingSet *roll = linitial_node(GroupingSet, q->groupingSets);
	int count = list_length(roll->content);
	ListCell *lc;

	if ((roll->kind != GROUPING_SET_ROLLUP && roll->kind != GROUPING_SET_CUBE) ||
		count < 2 || count > MAX_CASCADE_KEYS ||
		count != list_length(group->groupexprs))
		return 0;
	foreach(lc, roll->content)
	{
		GroupingSet *set = lfirst_node(GroupingSet, lc);
		TargetEntry *t;
		Var *v;
		Oid type;
		int i = foreach_current_index(lc);

		if (set->kind != GROUPING_SET_SIMPLE || list_length(set->content) != 1)
			return 0;
		t = get_sortgroupref_tle(linitial_int(set->content), q->targetList);
		v = (Var *) t->expr;
		if (!IsA(v, Var) || v->varno != list_length(q->rtable) || v->varattno < 1 ||
			v->varattno > count || positions[v->varattno - 1])
			return 0;
		keys[i] = list_nth(group->groupexprs, v->varattno - 1);
		type = exprType((Node *) keys[i]);
		if (!IsA(keys[i], Var) || (type != INT2OID && type != INT4OID && type != INT8OID &&
			type != DATEOID && type != TEXTOID && type != VARCHAROID) ||
			(OidIsValid(v->varcollid) && (v->varcollid >= FirstNormalObjectId ||
			 !get_collation_isdeterministic(v->varcollid))))
			return 0;
		positions[v->varattno - 1] = i + 1;
	}
	return count;
}

/* A nearly unique fact key makes even the finest materialized level as
 * large as the input. Let the original grouping plan compete in that case. */
static bool
little_reduction(Query *q, Var *v, double largest)
{
	RangeTblEntry *r = rt_fetch(v->varno, q->rtable);
	HeapTuple stats;
	double distinct;

	if (r->rtekind != RTE_RELATION || v->varattno < 1)
		return false;
	stats = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(r->relid),
							Int16GetDatum(v->varattno), BoolGetDatum(false));
	if (!HeapTupleIsValid(stats))
		return false;
	distinct = ((Form_pg_statistic) GETSTRUCT(stats))->stadistinct;
	ReleaseSysCache(stats);
	if (distinct < 0)
	{
		Relation rel = table_open(r->relid, NoLock);

		distinct *= -rel->rd_rel->reltuples;
		table_close(rel, NoLock);
	}
	return distinct >= largest / 2;
}

/* The parser resolves additional aggregates, casts and the division. Only
 * offer the alternative when this user can execute the added functions. */
static bool
unavailable(Oid func, void *context)
{
	return object_aclcheck(ProcedureRelationId, func, GetUserId(), ACL_EXECUTE) != ACLCHECK_OK;
}

bool
vexec_missing_execute(Node *n, void *context)
{
	if (!n)
		return false;
	if (IsA(n, Query))
		return query_tree_walker((Query *) n, vexec_missing_execute, context, 0);
	if (check_functions_in_node(n, unavailable, NULL))
		return true;
	return expression_tree_walker(n, vexec_missing_execute, context);
}

static void
key_list(StringInfo sql, int count)
{
	for (int i = 1; i <= count; i++)
		appendStringInfo(sql, "%sk%d", i == 1 ? "" : ",", i);
}

static char *
typed_null(Expr *expr)
{
	Node *n = (Node *) expr;
	char *type = format_type_extended(exprType(n), exprTypmod(n),
									  FORMAT_TYPE_FORCE_QUALIFY | FORMAT_TYPE_TYPEMOD_GIVEN);
	Oid coll = exprCollation(n);

	return OidIsValid(coll) ? psprintf("null::%s collate %s", type, generate_collation_name(coll)) :
		psprintf("null::%s", type);
}

/* Merge short prefixes in a single grouped aggregate. The level is itself
 * a group key: a real NULL in a key column never merges with a subtotal.
 * The scalar aggregate emits the grand total even on empty input. */
static void
merge_prefixes(StringInfo sql, Expr **keys, int count, int levels, bool average)
{
	for (int grand = 0; grand <= 1; grand++)
	{
		appendStringInfoString(sql, " UNION ALL SELECT ");
		for (int k = 1; k <= count; k++)
		{
			if (!grand && k <= levels)
				appendStringInfo(sql, "CASE WHEN depth OPERATOR(pg_catalog.>=) %d THEN k%d END,", k, k);
			else
				appendStringInfo(sql, "%s,", typed_null(keys[k - 1]));
		}
		if (average)
			appendStringInfoString(sql, "CASE WHEN pg_catalog.sum(n) OPERATOR(pg_catalog.>) 0::pg_catalog.numeric "
								   "THEN pg_catalog.sum(s) OPERATOR(pg_catalog./) pg_catalog.sum(n) END");
		else
			appendStringInfoString(sql, "pg_catalog.sum(s)");
		appendStringInfo(sql, " FROM l%d", levels + 1);
		if (!grand)
		{
			appendStringInfoString(sql, " CROSS JOIN (VALUES ");
			for (int k = 1; k <= levels; k++)
				appendStringInfo(sql, "%s(%d)", k > 1 ? "," : "", k);
			appendStringInfoString(sql, ") lv(depth) GROUP BY depth");
			for (int k = 1; k <= levels; k++)
				appendStringInfo(sql, ",%d", k);
		}
	}
}

static void
finish_cascade(Query *q, Expr **keys, int *positions, int count, Expr *arg,
			   StringInfo sql, bool cte)
{
	RangeTblEntry *result;
	RangeTblRef *ref;
	List *names = NIL;
	ListCell *lc;
	ParseState *state;
	Query *rolled, *finest, *input;

	state = make_parsestate(NULL);
	state->p_sourcetext = sql->data;
	rolled = transformStmt(state, linitial_node(RawStmt, raw_parser(sql->data, RAW_PARSE_DEFAULT))->stmt);
	free_parsestate(state);
	if (vexec_missing_execute((Node *) rolled, NULL))
		return;

	if (cte)
		finest = castNode(Query, linitial_node(CommonTableExpr, rolled->cteList)->ctequery);
	else
		finest = rt_fetch(1, rolled->rtable)->subquery;
	input = rt_fetch(1, finest->rtable)->subquery;
	input->rtable = list_copy_head(q->rtable, list_length(q->rtable) - 1);
	input->rteperminfos = q->rteperminfos;
	input->jointree = q->jointree;
	for (int k = 0; k < count; k++)
		list_nth_node(TargetEntry, input->targetList, k)->expr = keys[k];
	llast_node(TargetEntry, input->targetList)->expr = arg;

	result = makeNode(RangeTblEntry);
	result->rtekind = RTE_SUBQUERY;
	result->subquery = rolled;
	result->inFromCl = true;
	foreach(lc, rolled->targetList)
		names = lappend(names, makeString(lfirst_node(TargetEntry, lc)->resname));
	result->eref = makeAlias("__vexec_rollup", names);
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst_node(TargetEntry, lc);
		Node *old = (Node *) t->expr;
		int att = cte ? (IsA(old, Aggref) ? count + 1 : positions[((Var *) old)->varattno - 1]) :
			foreach_current_index(lc) + 1;

		t->expr = (Expr *) makeVar(1, att, exprType(old), exprTypmod(old), exprCollation(old), 0);
	}
	ref = makeNode(RangeTblRef);
	ref->rtindex = 1;
	q->jointree = makeFromExpr(list_make1(ref), NULL);
	q->rtable = list_make1(result);
	q->rteperminfos = NIL;
	q->hasAggs = q->hasGroupRTE = false;
	q->groupClause = q->groupingSets = NIL;
}

/*
 * A two-key cube over a low-cardinality pair can accumulate once per
 * detail group, then feed those states to core's grouping sets. Keep the
 * original grouping sets above the reduction: NULL keys must form their
 * own detail groups, and the empty set produces a row even on empty input.
 * Restrict this to a single smallint measure and built-in aggregates. No
 * floating sums, aggregate filters, expressions or distinct inputs move.
 */
static void
reduce_cube(Query *q, Expr **keys, int count, int *positions, double rows)
{
	StringInfoData sql;
	ListCell   *lc;
	Expr	   *arg = NULL;
	double		groups = 1;
	bool		average = false;

	if (count != 2 || list_length(q->rtable) != 2 || rows < vexec_min_rows ||
		q->jointree->quals || !vexec_enable_agg)
		return;
	for (int k = 0; k < count; k++)
	{
		Var		   *v = (Var *) keys[k];
		HeapTuple	stats;
		double		n;

		if (v->varno != 1 || v->varattno <= 0)
			return;
		stats = SearchSysCache3(STATRELATTINH, ObjectIdGetDatum(rt_fetch(1, q->rtable)->relid),
								Int16GetDatum(v->varattno), BoolGetDatum(false));
		if (!HeapTupleIsValid(stats))
			return;
		n = ((Form_pg_statistic) GETSTRUCT(stats))->stadistinct;
		ReleaseSysCache(stats);
		if (n <= 0)
			return;
		groups *= n + 1;
	}
	if (groups * 4 > rows)
		return;

	initStringInfo(&sql);
	appendStringInfoString(&sql, "SELECT ");
	foreach(lc, q->targetList)
	{
		TargetEntry *te = lfirst_node(TargetEntry, lc);
		Var		   *v = (Var *) te->expr;
		Aggref	   *a;
		Expr	   *x;

		if (foreach_current_index(lc))
			appendStringInfoChar(&sql, ',');
		if (IsA(v, Var) && v->varno == list_length(q->rtable) &&
			v->varattno >= 1 && v->varattno <= count)
		{
			appendStringInfo(&sql, "k%d", positions[v->varattno - 1]);
			continue;
		}
		if (!IsA(te->expr, Aggref))
			return;
		a = (Aggref *) te->expr;
		if (a->aggfilter || a->aggdistinct || a->aggorder || a->agglevelsup ||
			list_length(a->args) != 1)
			return;
		x = linitial_node(TargetEntry, a->args)->expr;
		if (!IsA(x, Var) || exprType((Node *) x) != INT2OID || (arg && !equal(x, arg)))
			return;
		arg = x;
		switch (a->aggfnoid)
		{
			case F_AVG_INT2:
				average = true;
				appendStringInfoString(&sql, "pg_catalog.sum(s) OPERATOR(pg_catalog./) "
									   "NULLIF(pg_catalog.sum(n),0::pg_catalog.numeric)");
				break;
			case F_SUM_INT2:
				appendStringInfoString(&sql, "pg_catalog.sum(s)::pg_catalog.int8");
				break;
			case F_COUNT_ANY:
				appendStringInfoString(&sql, "COALESCE(pg_catalog.sum(n)::pg_catalog.int8,0)");
				break;
			case F_MAX_INT2:
				appendStringInfoString(&sql, "pg_catalog.max(hi)");
				break;
			case F_MIN_INT2:
				appendStringInfoString(&sql, "pg_catalog.min(lo)");
				break;
			default:
				return;
		}
		appendStringInfo(&sql, " AS a%d", foreach_current_index(lc));
	}
	if (!average)
		return;
	appendStringInfo(&sql, " FROM (SELECT k1,k2,pg_catalog.sum(x) s,pg_catalog.count(x) n,"
					 "pg_catalog.max(x) hi,pg_catalog.min(x) lo FROM "
					 "(SELECT %s AS k1,%s AS k2,NULL::pg_catalog.int2 AS x) raw "
					 "GROUP BY k1,k2) detail GROUP BY CUBE(k1,k2)",
					 typed_null(keys[0]), typed_null(keys[1]));
	finish_cascade(q, keys, positions, count, arg, &sql, false);
}

static void
cascade_rollup(Query *q)
{
	RangeTblEntry *group;
	Expr *keys[MAX_CASCADE_KEYS];
	int positions[MAX_CASCADE_KEYS] = {0};
	int count;
	int levels;
	Aggref *agg = NULL;
	Expr *arg;
	bool average;
	double largest = 0;
	Bitmapset *key_relations = NULL;
	StringInfoData sql;

	ListCell *lc;


	if (!cascade_input(q, &largest))
		return;
	group = llast_node(RangeTblEntry, q->rtable);
	count = cascade_keys(q, group, keys, positions);
	if (!count)
		return;
	if (linitial_node(GroupingSet, q->groupingSets)->kind == GROUPING_SET_CUBE)
	{
		reduce_cube(q, keys, count, positions, largest);
		return;
	}
	for (int i = 0; i < count; i++)
	{
		Var *v = (Var *) keys[i];

		if (little_reduction(q, v, largest))
			return;
		key_relations = bms_add_member(key_relations, v->varno);
	}
	foreach(lc, q->targetList)
	{
		TargetEntry *t = lfirst_node(TargetEntry, lc);
		Var *v = (Var *) t->expr;

		if (IsA(v, Var) && v->varno == list_length(q->rtable) && v->varattno > 0 && v->varattno <= count)
			continue;
		if (!IsA(t->expr, Aggref) || agg)
			return;
		agg = (Aggref *) t->expr;
	}
	if (!agg || agg->aggfilter || agg->aggdistinct || agg->aggorder || agg->agglevelsup ||
		list_length(agg->args) != 1 ||
		(agg->aggfnoid != F_AVG_INT2 && agg->aggfnoid != F_AVG_INT4 && agg->aggfnoid != F_SUM_NUMERIC))
		return;
	arg = linitial_node(TargetEntry, agg->args)->expr;
	average = agg->aggfnoid != F_SUM_NUMERIC;

	/* Keep cascading while the keys span several dimensions. Once a
	 * prefix belongs to one dimension, expanding its reduced states
	 * avoids a separate redistribution and materialization per level. */
	levels = 1;
	while (levels < count - 1 &&
		   ((Var *) keys[levels])->varno == ((Var *) keys[0])->varno)
		levels++;

	/*
	 * Keys from several dimensions can keep the finest level nearly as
	 * large as the joined input. Charge two 64-bit state words per fact
	 * row for each pass. Each additional prefix above the finest can
	 * reuse grouped states. That also saves local aggregation work on
	 * large inputs with several additional levels.
	 */
	if (bms_membership(key_relations) == BMS_MULTIPLE &&
		largest * (2 * sizeof(int64)) <= work_mem * 1024.0)
	{
		int additional_levels = count - levels - 1;
		const GpCoreApi *core;

		if (additional_levels < 2 ||
			largest * (2 * sizeof(int64)) * additional_levels <= work_mem * 1024.0)
			return;
		core = vexec_gp_core();
		/* Ordered grouping can reuse the order from a Gather Merge. */
		if ((core == NULL || !core->motion_can_dispatch()) &&
			(max_parallel_workers_per_gather > 0 ||
			 additional_levels < 3 || largest < 1000000))
			return;
	}

	initStringInfo(&sql);
	appendStringInfoString(&sql, "WITH ");
	for (int level = count; level > levels; level--)
	{
		appendStringInfo(&sql, "l%d AS MATERIALIZED (SELECT ", level);
		key_list(&sql, level);
		appendStringInfoChar(&sql, ',');
		if (level == count)
		{
			appendStringInfoString(&sql, "pg_catalog.sum(x) s");
			if (average)
				appendStringInfoString(&sql, ",pg_catalog.count(x) n,pg_catalog.avg(x) v");
			appendStringInfoString(&sql, " FROM (SELECT ");
			for (int i = 0; i < count; i++)
				appendStringInfo(&sql, "%s AS k%d,", typed_null(keys[i]), i + 1);
			appendStringInfo(&sql, "%s AS x) src", typed_null(arg));
		}
		else
		{
			appendStringInfoString(&sql, "pg_catalog.sum(s) s");
			if (average)
				appendStringInfoString(&sql, ",pg_catalog.sum(n) n");
			appendStringInfo(&sql, " FROM l%d", level + 1);
		}
		appendStringInfoString(&sql, " GROUP BY ");
		key_list(&sql, level);
		appendStringInfoString(&sql, level == levels + 1 ? ") " : "), ");
	}
	for (int level = count; level > levels; level--)
	{
		appendStringInfoString(&sql, level == count ? "SELECT " : " UNION ALL SELECT ");
		for (int k = 0; k < count; k++)
		{
			if (k < level)
				appendStringInfo(&sql, "k%d,", k + 1);
			else
				appendStringInfo(&sql, "%s,", typed_null(keys[k]));
		}
		if (!average)
			appendStringInfoString(&sql, "s");
		else if (level == count)
			appendStringInfoString(&sql, "v");
		else
			appendStringInfoString(&sql, "CASE WHEN n OPERATOR(pg_catalog.>) 0::pg_catalog.numeric "
								   "THEN s OPERATOR(pg_catalog./) n END");
		appendStringInfo(&sql, " FROM l%d", level);
	}
	merge_prefixes(&sql, keys, count, levels, average);
	finish_cascade(q, keys, positions, count, arg, &sql, true);
}

void
vexec_cascade_rollups(Query *q)
{
	ListCell *lc;

	if (q->commandType != CMD_SELECT || q->hasModifyingCTE || q->hasRowSecurity)
		return;
	check_stack_depth();
	foreach(lc, q->rtable)
	{
		RangeTblEntry *r = lfirst_node(RangeTblEntry, lc);

		if (r->rtekind == RTE_SUBQUERY && !r->security_barrier && !r->lateral)
			vexec_cascade_rollups(r->subquery);
	}
	if (q->groupingSets)
		cascade_rollup(q);
}
