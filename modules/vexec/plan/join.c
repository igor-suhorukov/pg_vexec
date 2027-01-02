/* SPDX-License-Identifier: Apache-2.0 AND PostgreSQL */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * join.c
 *	  VecHashJoin in the planners (pg_vector_executor.md §3.3.3, §3.3.4,
 *	  §3.8): what the oracle accepts of a hash join, VecHashJoin's path in
 *	  PostgreSQL's planner, and its plan, built from a path or from the
 *	  HashJoin ORCA's translator built.
 *
 * switched_clause() adapts get_switched_clauses() from PostgreSQL 19's
 * createplan.c.
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 * See NOTICE for the PostgreSQL License.
 *
 * PostgreSQL's planner calls set_join_pathlist_hook for every pair of
 * relations it joins, once per orientation, after its own paths of the
 * pair (joinpath.c:368-381).  For an inner, left, semi, anti or right join
 * with hash-joinable clauses, where the join's strategy mask allows a hash
 * join, the hook adds a VecHashJoin path over the cheapest paths of the two
 * sides, vector or row, priced by the vector cost model (cost.c).  In auto
 * mode it competes in add_path; in force mode the join relation keeps only
 * vector paths once it has one.  Explain mode records it.
 *
 * The plan's canonical form (plan/check.c): no scanrelid, the outer side in
 * lefttree and the inner side in righttree -- no Hash node -- and
 * custom_scan_tlist a join row: the outer plan's output columns, then the
 * inner plan's.  Its target list and qual, the join's other quals, read it
 * as INDEX_VAR, and so do custom_exprs' hash clauses, join quals and keys.
 * For PostgreSQL's planner set_customscan_references() puts them so
 * (setrefs.c), matching each Var to custom_scan_tlist by its relation,
 * column and nullingrels.  Above an outer join a column of its nullable
 * side carries the join in its nullingrels, below it not; the join's own
 * clauses read it below, its output above.  So the Vars of the scan tuple
 * and of the clauses are given the nullingrels the output reads them with,
 * as PG-Strom's GpuJoin gives its own (pg-strom/src/gpu_join.c:276-330):
 * the executor reads none of it.  For ORCA the builder rewrites the
 * HashJoin's OUTER_VAR and INNER_VAR references, and takes the Hash node's
 * input for its inner side.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/stratnum.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_type.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/extendplan.h"
#include "optimizer/optimizer.h"
#include "optimizer/planmain.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/restrictinfo.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"

#include "gp_core_api.h"
#include "vexec.h"
#include "vexec_hashjoin.h"
#include "exec/device.h"
#include "exec/exec.h"
#include "motion/motion.h"
#include "plan/plan.h"

static Plan *plan_vechashjoin(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
							  List *tlist, List *clauses, List *custom_plans);

static const CustomPathMethods vechashjoin_path_methods = {
	.CustomName = VEXEC_HASHJOIN_NAME,
	.PlanCustomPath = plan_vechashjoin,
};

static const CustomPathMethods slot_hashjoin_path_methods = {
	.CustomName = "SlotHashJoin",
	.PlanCustomPath = plan_vechashjoin,
};

/* "1 hash clause", "2 hash clauses" */
static const char *
count_of(int n, const char *one, const char *many)
{
	return psprintf("%d %s", n, n == 1 ? one : many);
}

/* Whether a path is one of vexec's vector paths. */
bool
vexec_is_vector_path(Path *path)
{
	return path != NULL && IsA(path, CustomPath) &&
		strncmp(((CustomPath *) path)->methods->CustomName, "Vec", 3) == 0;
}

/* ---------------------------------------------------------------------
 * The oracle
 * ---------------------------------------------------------------------
 */

static const char *
join_type_name(JoinType jointype)
{
	switch (jointype)
	{
		case JOIN_INNER:
			return "inner";
		case JOIN_LEFT:
			return "left";
		case JOIN_FULL:
			return "full";
		case JOIN_RIGHT:
			return "right";
		case JOIN_SEMI:
			return "semi";
		case JOIN_ANTI:
			return "anti";
		case JOIN_RIGHT_SEMI:
			return "right semi";
		case JOIN_RIGHT_ANTI:
			return "right anti";
		default:
			return "unique";
	}
}

/* The join types VecHashJoin takes (§3.8): a full join comes later. */
static bool
join_type_supported(JoinType jointype)
{
	switch (jointype)
	{
		case JOIN_INNER:
		case JOIN_LEFT:
		case JOIN_SEMI:
		case JOIN_ANTI:
		case JOIN_RIGHT:
			return true;
		default:
			return false;
	}
}

/* An exchange planner has no local HashPath for a join performed on
 * workers. Expose the same CPU factors, bound kernels and hash-table
 * layout as the local alternative. This never creates a plan node. */
static bool
hash_rates(JoinType type, int nkeys, const VexecHashKey *keys, VexecHashRates *rates)
{
	int			kernels = 0;

	if (!enable_hashjoin || !vexec_enable_hashjoin || !join_type_supported(type) ||
		nkeys <= 0 || !keys || !rates)
		return false;
	for (int i = 0; i < nkeys; i++)
	{
		Oid			op = keys[i].opno;
		Oid			left,
					right;

		if (!OidIsValid(op))
			return false;
		op_input_types(op, &left, &right);
		if (!op_hashjoinable(op, left) || !op_strict(op))
			return false;
		if (vexec_kernel_bound(get_opcode(op), left, keys[i].collation))
			kernels++;
	}
	rates->setup = vexec_batch_setup_cost;
	rates->hash = cpu_operator_cost * (nkeys - kernels + kernels * vexec_cpu_operator_factor);
	rates->tuple = cpu_tuple_cost * vexec_cpu_tuple_factor;
	rates->kernels = kernels;
	return true;
}

void
vexec_hash_model_install(void)
{
	static const VexecHashModel model = {
		sizeof(model), hash_rates, vexec_hash_build_bytes
	};
	const VexecHashModel **slot = vexec_hash_model_slot();

	if (*slot && *slot != &model)
		elog(ERROR, "duplicate vector hash join cost model");
	*slot = &model;
}

/*
 * The hash clauses of a join, chosen from its restrictlist by the test
 * core's static hash_inner_and_outer() applies
 * (PG19:src/backend/optimizer/path/joinpath.c:2185-2245).
 */
static List *
hash_clauses(RelOptInfo *joinrel, RelOptInfo *outerrel, RelOptInfo *innerrel,
			 JoinType jointype, JoinPathExtraData *extra)
{
	bool		isouterjoin = IS_OUTER_JOIN(jointype);
	List	   *clauses = NIL;
	ListCell   *l;

	foreach(l, extra->restrictlist)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(l);

		/* an outer join hashes on its own join clauses only */
		if (isouterjoin && RINFO_IS_PUSHED_DOWN(rinfo, joinrel->relids))
			continue;
		if (!rinfo->can_join || rinfo->hashjoinoperator == InvalidOid)
			continue;
		if (!clause_sides_match_join(rinfo, outerrel->relids, innerrel->relids))
			continue;
		/* "inner op outer" is commuted when the plan is made */
		if (!rinfo->outer_is_left &&
			!OidIsValid(get_commutator(castNode(OpExpr, rinfo->clause)->opno)))
			continue;
		clauses = lappend(clauses, rinfo);
	}
	return clauses;
}

/* A clause's sides, as get_switched_clauses() puts them: the outer first. */
static OpExpr *
switched_clause(RestrictInfo *rinfo, Relids outerrelids)
{
	OpExpr	   *clause = castNode(OpExpr, rinfo->clause);

	if (bms_is_subset(rinfo->right_relids, outerrelids))
	{
		OpExpr	   *temp = makeNode(OpExpr);

		temp->opno = clause->opno;
		temp->opfuncid = InvalidOid;
		temp->opresulttype = clause->opresulttype;
		temp->opretset = clause->opretset;
		temp->opcollid = clause->opcollid;
		temp->inputcollid = clause->inputcollid;
		temp->args = list_copy(clause->args);
		temp->location = clause->location;
		CommuteOpExpr(temp);
		return temp;
	}
	return clause;
}

/*
 * The clauses in the order a qual list runs them (createplan.c's static
 * order_qual_clauses()): by security level, a leakproof and cheap clause
 * free of its own, then by cost, stably.
 */
static List *
order_quals(PlannerInfo *root, List *clauses)
{
	int			n = list_length(clauses);
	Node	  **items;
	Cost	   *costs;
	Index	   *levels;
	List	   *result = NIL;
	int			i;

	if (n <= 1)
		return clauses;
	items = palloc(sizeof(Node *) * n);
	costs = palloc(sizeof(Cost) * n);
	levels = palloc(sizeof(Index) * n);
	for (i = 0; i < n; i++)
	{
		Node	   *clause = list_nth(clauses, i);
		QualCost	qc;

		cost_qual_eval_node(&qc, clause, root);
		items[i] = clause;
		costs[i] = qc.per_tuple;
		levels[i] = 0;
		if (IsA(clause, RestrictInfo))
		{
			RestrictInfo *rinfo = (RestrictInfo *) clause;

			if (!(rinfo->leakproof && costs[i] < 10 * cpu_operator_cost))
				levels[i] = rinfo->security_level;
		}
	}
	for (i = 1; i < n; i++)
	{
		Node	   *item = items[i];
		Cost		cost = costs[i];
		Index		level = levels[i];
		int			j;

		for (j = i; j > 0; j--)
		{
			if (level > levels[j - 1] || (level == levels[j - 1] && cost >= costs[j - 1]))
				break;
			items[j] = items[j - 1];
			costs[j] = costs[j - 1];
			levels[j] = levels[j - 1];
		}
		items[j] = item;
		costs[j] = cost;
		levels[j] = level;
	}
	for (i = 0; i < n; i++)
		result = lappend(result, items[i]);
	return result;
}

/* ---------------------------------------------------------------------
 * PostgreSQL's planner: the path
 * ---------------------------------------------------------------------
 */

/*
 * Force mode's VecHashJoin for a join relation, kept on the relation: the
 * cheapest one any pair of its inputs gave, so that it can be added again
 * where a later pair's row path made add_path() drop it.  Its input paths
 * are their relations' cheapest, which no later join changes.  It names its
 * relation: eager aggregation's grouped relation is a flat copy of the
 * relation it groups, extension state and all (relnode.c,
 * build_grouped_rel()), and reads the same state.
 */
typedef struct ForceJoinPath
{
	bool		valid;
	Path	   *outer;
	Path	   *inner;
	JoinType	jointype;
	bool		inner_unique;
	List	   *hashrinfos;
	List	   *restrictlist;
	double		rows;
	VexecCost	cost;
} ForceJoinPath;

typedef struct ForceJoin
{
	RelOptInfo *rel;
	ForceJoinPath full;			/* the cheapest VecHashJoin */
	ForceJoinPath partial;		/* the cheapest partial one (V4) */
} ForceJoin;

static ForceJoin *
force_join_of(RelOptInfo *joinrel)
{
	ForceJoin  *fj = GetRelOptInfoExtensionState(joinrel, vexec_planner_extension_id());

	return fj != NULL && fj->rel == joinrel ? fj : NULL;
}

static Path *
hashjoin_path(RelOptInfo *joinrel, JoinType jointype, bool inner_unique, List *restrictlist,
			  Path *outer, Path *inner, List *hashrinfos, double rows, const VexecCost *cost)
{
	CustomPath *cp = makeNode(CustomPath);

	cp->path.pathtype = T_CustomScan;
	cp->path.parent = joinrel;
	cp->path.pathtarget = joinrel->reltarget;
	cp->path.param_info = NULL;
	cp->path.parallel_aware = false;
	cp->path.parallel_safe = joinrel->consider_parallel &&
		outer->parallel_safe && inner->parallel_safe;
	cp->path.parallel_workers = 0;
	cp->path.rows = rows;
	cp->path.disabled_nodes = outer->disabled_nodes + inner->disabled_nodes;
	cp->path.startup_cost = cost->startup;
	cp->path.total_cost = cost->total;
	cp->path.pathkeys = NIL;
	cp->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cp->custom_paths = list_make2(outer, inner);
	cp->custom_private = list_make5(makeInteger(jointype), makeBoolean(inner_unique),
									list_copy(hashrinfos), list_copy(restrictlist),
									makeBoolean(vexec_join_device(jointype, hashrinfos, outer->rows,
																  inner->rows)));
	cp->methods = &vechashjoin_path_methods;
	return &cp->path;
}

/* The slot-probe variant shares the same hash RestrictInfos. */
List *
vexec_hash_path_clauses(Path *path)
{
	if (IsA(path, HashPath))
		return ((HashPath *) path)->path_hashclauses;
	if (IsA(path, CustomPath))
	{
		CustomPath *cp = (CustomPath *) path;

		if (cp->methods == &vechashjoin_path_methods || cp->methods == &slot_hashjoin_path_methods)
			return lthird(cp->custom_private);
	}
	return NIL;
}

/*
 * V8c: whether a VecHashJoin takes the device's probes (exec/vechashjoin.c)
 * where the node can take them as it begins: an inner, left, semi or anti
 * join over keys the device hashes -- integers of any width, one by-value
 * type's bits, text's or bytea's bytes -- with a build side past four
 * chunks of rows and a probe side past one.  The strategy changes no
 * plan's shape and is not priced into the path: measured on this host, a
 * table of 600,000 rows, which the CPU's caches hold, probed no faster on
 * the device, one of 6M rows 10 to 15% faster, the table's build on the
 * CPU being the same either way (§5, V8c).  Force takes it wherever it is
 * possible.
 */
bool
vexec_join_device(JoinType jointype, List *hashclauses, double outer_rows, double inner_rows)
{
	ListCell   *lc;

	if (vexec_gpu == VEXEC_GPU_OFF || !vexec_enable_gpu_hashjoin)
		return false;
	if (jointype != JOIN_INNER && jointype != JOIN_LEFT && jointype != JOIN_SEMI &&
		jointype != JOIN_ANTI)
		return false;
	if (vexec_device_ready() == NULL)
		return false;
	foreach(lc, hashclauses)
	{
		/* Paths carry RestrictInfos, while finalized plans carry expressions. */
		Node	   *clause = lfirst(lc);
		OpExpr	   *op;
		Oid			l,
					r;

		if (IsA(clause, RestrictInfo))
			clause = (Node *) ((RestrictInfo *) clause)->clause;
		if (!IsA(clause, OpExpr))
			return false;
		op = (OpExpr *) clause;
		if (list_length(op->args) != 2)
			return false;
		l = exprType(linitial(op->args));
		r = exprType(lsecond(op->args));
		if ((l == INT2OID || l == INT4OID || l == INT8OID) &&
			(r == INT2OID || r == INT4OID || r == INT8OID))
			continue;
		if (l != r)
			return false;
		switch (l)
		{
			case BOOLOID:
			case CHAROID:
			case OIDOID:
			case DATEOID:
			case TIMEOID:
			case TIMESTAMPOID:
			case TIMESTAMPTZOID:
			case CASHOID:
			case BYTEAOID:
				break;
			case TEXTOID:
			case VARCHAROID:
				if (OidIsValid(op->inputcollid) && !get_collation_isdeterministic(op->inputcollid))
					return false;
				break;
			default:
				return false;
		}
	}
	if (vexec_gpu == VEXEC_GPU_FORCE)
		return true;
	return inner_rows >= 4.0 * vexec_gpu_chunk_rows && outer_rows >= vexec_gpu_chunk_rows;
}

/*
 * PostgreSQL's own hash join for these inputs, a partial one where the
 * outer side is.  final_cost_hashjoin() caches each hash clause's bucket
 * size and MCV frequency in its RestrictInfo, computed for the pair it
 * costs (costsize.c:4510-4541), and core reads them back for every later
 * pair.  Core may never have costed this pair -- add_path_precheck()
 * turned it down -- so the cache is put back as it was, and pricing an
 * alternative changes no later cost and no plan.
 */
static HashPath *
row_hashjoin(PlannerInfo *root, RelOptInfo *joinrel, JoinType jointype, List *clauses,
			 Path *outer, Path *inner, JoinPathExtraData *extra)
{
	JoinCostWorkspace workspace;
	HashPath   *rowpath;
	int			n = list_length(clauses);
	Selectivity *saved = palloc(sizeof(Selectivity) * 4 * Max(n, 1));
	int			i = 0;
	ListCell   *lc;

	initial_cost_hashjoin(root, &workspace, jointype, clauses, outer, inner, extra, false);
	foreach(lc, clauses)
	{
		RestrictInfo *rinfo = lfirst(lc);

		saved[i++] = rinfo->left_bucketsize;
		saved[i++] = rinfo->right_bucketsize;
		saved[i++] = rinfo->left_mcvfreq;
		saved[i++] = rinfo->right_mcvfreq;
	}
	rowpath = create_hashjoin_path(root, joinrel, jointype, &workspace, extra,
								   outer, inner, false, extra->restrictlist, NULL, clauses);
	i = 0;
	foreach(lc, clauses)
	{
		RestrictInfo *rinfo = lfirst(lc);

		rinfo->left_bucketsize = saved[i++];
		rinfo->right_bucketsize = saved[i++];
		rinfo->left_mcvfreq = saved[i++];
		rinfo->right_mcvfreq = saved[i++];
	}
	pfree(saved);
	return rowpath;
}

/*
 * Force mode, after each pair of a join relation's inputs, for its partial
 * paths: a relation for which some pair gave a partial VecHashJoin has the
 * cheapest of them as its one partial path, whatever add_partial_path()
 * made of later pairs' partial row paths.
 */
static void
force_vector_partial_paths(RelOptInfo *joinrel)
{
	ForceJoin  *fj = force_join_of(joinrel);
	ForceJoinPath *fp;
	Path	   *path;

	if (fj == NULL || !fj->partial.valid)
		return;
	fp = &fj->partial;
	path = hashjoin_path(joinrel, fp->jointype, fp->inner_unique, fp->restrictlist,
						 fp->outer, fp->inner, fp->hashrinfos, fp->rows, &fp->cost);
	path->parallel_safe = true;
	path->parallel_workers = fp->outer->parallel_workers;
	joinrel->partial_pathlist = NIL;
	add_partial_path(joinrel, path);
}

/*
 * Force mode, after each pair of a join relation's inputs: a relation for
 * which some pair gave a VecHashJoin keeps only vector paths -- the cheapest
 * one again where a later pair's row path made add_path() drop it -- its
 * partial paths aside (force_vector_partial_paths()).
 */
static void
force_vector_paths(RelOptInfo *joinrel, Path *added)
{
	ForceJoin  *fj = force_join_of(joinrel);
	List	   *keep = NIL;
	bool		any = false;
	ListCell   *lc;

	foreach(lc, joinrel->pathlist)
	{
		if (vexec_is_vector_path(lfirst(lc)))
		{
			keep = lappend(keep, lfirst(lc));
			any = true;
		}
	}
	if ((fj == NULL || !fj->full.valid) && added == NULL && !any)
		return;
	joinrel->pathlist = keep;
	if (added != NULL)
		add_path(joinrel, added);
	else if (!any && fj != NULL && fj->full.valid)
		add_path(joinrel, hashjoin_path(joinrel, fj->full.jointype, fj->full.inner_unique,
										fj->full.restrictlist, fj->full.outer, fj->full.inner,
										fj->full.hashrinfos, fj->full.rows, &fj->full.cost));
}

/*
 * Force mode: the relation's cheapest VecHashJoin so far, or partial
 * VecHashJoin, kept on it.
 */
static void
force_keep(RelOptInfo *joinrel, bool partial, JoinType jointype, JoinPathExtraData *extra,
		   Path *outer, Path *inner, List *hashrinfos, double rows, const VexecCost *cost)
{
	ForceJoin  *fj = force_join_of(joinrel);
	ForceJoinPath *fp;

	if (fj == NULL)
	{
		fj = palloc0(sizeof(ForceJoin));
		fj->rel = joinrel;
		SetRelOptInfoExtensionState(joinrel, vexec_planner_extension_id(), fj);
	}
	fp = partial ? &fj->partial : &fj->full;
	if (fp->valid && fp->cost.total <= cost->total)
		return;
	fp->valid = true;
	fp->outer = outer;
	fp->inner = inner;
	fp->jointype = jointype;
	fp->inner_unique = extra->inner_unique;
	fp->hashrinfos = list_copy(hashrinfos);
	fp->restrictlist = list_copy(extra->restrictlist);
	fp->rows = rows;
	fp->cost = *cost;
}

/*
 * gp_core's runtime filter, the port's gp.enable_runtime_filter: after
 * planning, a node above the outer side of each of the planner's hash joins
 * of these types that Cloudberry's rule takes, filled as the join's Hash
 * reads its input (pg19/modules/gp_core/gp_rtfilter.c, rtf_add_filters());
 * a VecHashJoin has no Hash and carries none.  While the setting is on, a
 * join it may take stays PostgreSQL's (§3.8).  On a vanilla server the
 * setting does not exist.
 */
static bool
runtime_filter_may_take(JoinType jointype)
{
	const char *on = GetConfigOption("gp.enable_runtime_filter", true, false);

	return on != NULL && strcmp(on, "on") == 0 &&
		(jointype == JOIN_INNER || jointype == JOIN_RIGHT || jointype == JOIN_SEMI);
}

/* An equality probe can also be driven by the filtered build keys
 * through a B-tree. In a multiway scalar aggregate, a cheap-looking
 * full scan can displace an alternative selective join driver when
 * estimates miss cross-table correlations. Keep the credit for a probe
 * with selective restrictions of its own, or where there is no selective
 * input. The ordinary hash cost and the executor's runtime
 * filter remain available. */
static bool
indexed_join_probe(PlannerInfo *root, Path *outer, OpExpr *op)
{
	RelOptInfo *rel = outer->parent;
	Var *key = linitial_node(Var, op->args);
	ListCell *lc;
	int relid = -1;
	bool indexed = false;

	if (!root->parse->hasAggs || root->parse->groupClause != NIL ||
		rel->rows < rel->tuples / 8 ||
		bms_num_members(root->all_baserels) < 4)
		return false;
	if (key->varno != rel->relid)
		key = lsecond_node(Var, op->args);
	if (key->varno != rel->relid || key->varattno <= 0)
		return false;
	foreach(lc, rel->indexlist)
	{
		IndexOptInfo *index = lfirst_node(IndexOptInfo, lc);

		if (index->relam == BTREE_AM_OID && index->nkeycolumns > 0 &&
			index->indexkeys[0] == key->varattno &&
			(index->indpred == NIL || index->predOK) &&
			get_op_opfamily_strategy(op->opno, index->opfamily[0]) == BTEqualStrategyNumber)
		{
			indexed = true;
			break;
		}
	}
	if (!indexed)
		return false;
	/*
	 * Partial probes already require stronger join selectivity. In a
	 * star schema with independent keys, each worker can filter its own
	 * share of the heap cheaply even when indexes exist. A key shared by
	 * several relations can instead favor a different indexed join order.
	 */
	if (outer->parallel_aware)
	{
		bool shared_key = false;

		foreach_node(EquivalenceClass, ec, root->eq_classes)
		{
			if (bms_is_member(rel->relid, ec->ec_relids) &&
				bms_num_members(ec->ec_relids) >= 3)
			{
				shared_key = true;
				break;
			}
		}
		if (!shared_key)
			return false;
	}
	while ((relid = bms_next_member(root->all_baserels, relid)) >= 0)
	{
		RelOptInfo *base = root->simple_rel_array[relid];

		if (base && base->rtekind == RTE_RELATION &&
			base->baserestrictinfo &&
			base->tuples >= Max(vexec_min_rows, VEXEC_DEFAULT_MIN_ROWS) &&
			base->rows <= base->tuples / 64)
			return true;
	}
	return false;
}

/*
 * Price a runtime filter on a large heap probe only when a filtered,
 * unique base-table build is estimated to fit in memory. The output
 * fraction then estimates how many probe rows survive the key check.
 * Return the fraction of the estimated savings to credit.
 */
static double
heap_join_filter_credit(PlannerInfo *root, Path *outer, Path *inner,
						List *clauses, double rows)
{
	RelOptInfo *rel = outer->parent;
	RelOptInfo *build = inner->parent;
	const GpCoreApi *core;
	OpExpr	   *op;
	double		credit = 1.0;

	if (!vexec_enable_join_filter || !vexec_heap_page_reader ||
		(outer->pathtype != T_SeqScan && !vexec_is_scan_path(outer)) ||
		rel->reloptkind != RELOPT_BASEREL ||
		rel->tuples < Max(vexec_min_rows, 1000000) ||
		vexec_scan_path_row_output(outer) ||
		build->reloptkind != RELOPT_BASEREL || !build->baserestrictinfo ||
		inner->rows > outer->rows / 16 || rows > outer->rows / 4 ||
		vexec_hash_build_bytes(inner->rows, inner->pathtarget->width,
							   list_length(inner->pathtarget->exprs), 1) > get_hash_memory_limit())
		return 0.0;
	op = castNode(OpExpr, linitial_node(RestrictInfo, clauses)->clause);
	if ((op->opfuncid != F_INT2EQ && op->opfuncid != F_INT4EQ && op->opfuncid != F_INT8EQ) ||
		!IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Var))
		return 0.0;
	if (indexed_join_probe(root, outer, op))
	{
		/*
		 * Genetic join search is sensitive to the costs of partial
		 * candidates that it may ultimately discard. For a probe that
		 * retains between one eighth and one quarter of its own rows,
		 * taper the credit but retain at least half of the savings.
		 * The stronger partial-join selectivity test still applies.
		 */
		if (!root->assumeReplanning || !outer->parallel_aware ||
			rel->rows >= rel->tuples / 4)
			return 0.0;
		credit = Max(0.5, 2.0 - 8.0 * rel->rows / rel->tuples);
	}
	core = vexec_gp_core();
	if ((core && !core->is_single_node()) ||
		get_rel_relam(planner_rt_fetch(rel->relid, root)->relid) != HEAP_TABLE_AM_OID)
		return 0.0;
	foreach_node(RestrictInfo, rinfo, rel->baserestrictinfo)
		if (vexec_expr_may_raise((Node *) rinfo->clause))
			return 0.0;
	return vexec_expr_may_raise((Node *) outer->pathtarget->exprs) ? 0.0 : credit;
}

/*
 * Heap tests the key before it deforms the other columns. Estimate those
 * savings on the base scan's input, including tuples its own quals would
 * have rejected. Leave page costs and join output costs in place.
 */
static void
credit_heap_join_filter(Path *outer, VexecCost *cost, double credit)
{
	double		probe_rows = outer->parent->tuples;
	double		dropped;
	Cost		deform = cpu_tuple_cost * vexec_cpu_tuple_factor +
		vexec_convert_cost * Max(list_length(outer->pathtarget->exprs) - 1, 0);
	Cost		check = cpu_operator_cost * vexec_cpu_operator_factor;

	if (outer->parallel_aware)
		probe_rows *= outer->rows / Max(outer->parent->rows, 1);
	dropped = probe_rows * (1.0 - cost->rows / outer->rows);
	cost->total = Max(cost->startup, cost->total - credit * Max(dropped * deform - probe_rows * check, 0));
}

/*
 * A selective integer join can feed the build keys to a batch scan. Keep
 * that alternative when the scan's standalone row output cost lost to a
 * Seq Scan. Price the full vector pipeline using the existing join model.
 * Limit the extra path to large probe scans, where the setup and filter
 * paid off in the TPC comparison.
 */
static Path *
batch_probe_scan(PlannerInfo *root, VexecPlanState *ps, Path *outer,
				 Path *inner, List *clauses, double rows, bool heap_filter)
{
	RelOptInfo *rel = outer->parent;
	OpExpr	   *op;
	Path	   *scan;
	const GpCoreApi *core;

	if (!vexec_enable_join_filter || outer->pathtype != T_SeqScan ||
		rel->reloptkind != RELOPT_BASEREL ||
		(!heap_filter &&
		 (rel->baserestrictinfo || outer->rows < Max(vexec_min_rows, 1000000) ||
		  !vexec_is_vector_path(inner) || inner->parent->reloptkind != RELOPT_BASEREL ||
		  !inner->parent->baserestrictinfo || inner->rows > outer->rows / 16 ||
		  rows > outer->rows / 16)))
		return NULL;
	op = castNode(OpExpr, linitial_node(RestrictInfo, clauses)->clause);
	if ((op->opfuncid != F_INT2EQ && op->opfuncid != F_INT4EQ && op->opfuncid != F_INT8EQ) ||
		!IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Var))
		return NULL;
	scan = vexec_sort_kept_scan(ps, rel, outer->parallel_aware);
	if (!scan || scan->param_info || scan->rows != outer->rows ||
		scan->parallel_safe != outer->parallel_safe ||
		scan->parallel_workers != outer->parallel_workers ||
		vexec_scan_path_row_output(scan) ||
		!equal(scan->pathtarget->exprs, outer->pathtarget->exprs))
		return NULL;
	core = vexec_gp_core();
	if ((core && !core->is_single_node()) ||
		get_rel_relam(planner_rt_fetch(rel->relid, root)->relid) != HEAP_TABLE_AM_OID)
		return NULL;
	return scan;
}

static void
add_batch_probe_join(PlannerInfo *root, VexecPlanState *ps, VexecAlt *alt,
					 RelOptInfo *joinrel, JoinType jointype, JoinPathExtraData *extra,
					 Path *probe, Path *inner, List *clauses, double credit, bool partial)
{
	HashPath   *rowpath = row_hashjoin(root, joinrel, jointype, clauses, probe, inner, extra);
	VexecCost	cost;
	Path	   *path;

	vexec_cost_hashjoin(root, &rowpath->jpath.path, probe, inner,
						1, 1, true, vexec_is_vector_path(inner), extra, &cost);
	if (credit > 0.0)
		credit_heap_join_filter(probe, &cost, credit);
	path = hashjoin_path(joinrel, jointype, extra->inner_unique, extra->restrictlist,
						 probe, inner, clauses, rowpath->jpath.path.rows, &cost);
	if (partial)
	{
		path->parallel_safe = true;
		path->parallel_workers = probe->parallel_workers;
		add_partial_path(joinrel, path);
	}
	else
	{
		vexec_alt_costed(ps, alt, &cost, "selective integer join over a retained batch scan");
		add_path(joinrel, path);
	}
}

/*
 * Use statistics only to rule out an unlikely fast path. The executor
 * verifies the complete build, including changes since ANALYZE.
 */
static bool
slot_build_candidate(PlannerInfo *root, Path *inner, Var *key, bool text_key)
{
	VariableStatData vardata;
	bool		usable = true;

	examine_variable(root, (Node *) key, inner->parent->relid, &vardata);
	if (HeapTupleIsValid(vardata.statsTuple) && vardata.acl_ok)
	{
		Form_pg_statistic stats = (Form_pg_statistic) GETSTRUCT(vardata.statsTuple);
		double		nonnull_rows = inner->rows * (1.0 - stats->stanullfrac);
		bool		isdefault;
		double		distinct = get_variable_numdistinct(&vardata, &isdefault);
		AttStatsSlot histogram;

		if (!isdefault && distinct + 0.5 < nonnull_rows)
			usable = false;
		else if (!text_key && get_attstatsslot(&histogram, vardata.statsTuple,
											 STATISTIC_KIND_HISTOGRAM,
											 Int4LessOperator, ATTSTATSSLOT_VALUES))
		{
			/* Even the larger fingerprint directory's byte budget allows
			 * fewer than six direct slots per build row. */
			if (histogram.valuetype == INT4OID && histogram.nvalues > 1)
			{
				int64		lo = DatumGetInt32(histogram.values[0]);
				int64		hi = DatumGetInt32(histogram.values[histogram.nvalues - 1]);

				usable = hi - lo < 6.0 * inner->rows;
			}
			free_attstatsslot(&histogram);
		}
	}
	ReleaseVariableStats(vardata);
	return usable;
}

static void
add_slot_hashjoin(PlannerInfo *root, RelOptInfo *joinrel, JoinType jointype,
				  JoinPathExtraData *extra, HashPath *rowpath, Path *outer,
				  Path *inner, List *clauses)
{
	const GpCoreApi *core;
	ListCell   *lc;
	OpExpr	   *op;
	Var		   *key;
	bool		text_key;
	double		payload_bytes;
	double		build_bytes;
	Cost		validation_cost;
	VexecCost	cost = {0};
	CustomPath *cp;

	if ((jointype != JOIN_INNER && jointype != JOIN_LEFT) ||
		!bms_equal(joinrel->relids, root->all_query_rels) ||
		root->parse->commandType != CMD_SELECT || root->parse->hasAggs ||
		root->parse->hasWindowFuncs || root->parse->rowMarks ||
		root->parse->sortClause || root->parse->distinctClause ||
		outer->pathtype != T_SeqScan || inner->pathtype != T_SeqScan ||
		outer->parent->reloptkind != RELOPT_BASEREL ||
		inner->parent->reloptkind != RELOPT_BASEREL ||
		outer->parent->baserestrictinfo || inner->parent->baserestrictinfo ||
		outer->rows < 1000000 || inner->rows > outer->rows / 128 ||
		rowpath->jpath.path.rows > outer->rows * 1.25 ||
		list_length(clauses) != 1 || list_length(extra->restrictlist) != 1)
		return;
	op = castNode(OpExpr, linitial_node(RestrictInfo, clauses)->clause);
	text_key = op->opfuncid == F_TEXTEQ &&
		(!OidIsValid(op->inputcollid) || get_collation_isdeterministic(op->inputcollid));
	if ((op->opfuncid != F_INT4EQ && !text_key) ||
		!IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Var))
		return;
	foreach(lc, joinrel->reltarget->exprs)
		if (!IsA(lfirst(lc), Var))
			return;
	foreach(lc, root->processed_tlist)
		if (!IsA(lfirst_node(TargetEntry, lc)->expr, Var))
			return;
	core = vexec_gp_core();
	if ((core && !core->is_single_node()) ||
		get_rel_relam(planner_rt_fetch(outer->parent->relid, root)->relid) != HEAP_TABLE_AM_OID ||
		get_rel_relam(planner_rt_fetch(inner->parent->relid, root)->relid) != HEAP_TABLE_AM_OID)
		return;
	/* Size the lookup directory and the build payload used during probing. */
	payload_bytes = inner->rows * (2 * sizeof(uint32) +
		list_length(inner->pathtarget->exprs) * (sizeof(Datum) + sizeof(bool)));
	build_bytes = vexec_hash_build_bytes(inner->rows, inner->pathtarget->width,
										list_length(inner->pathtarget->exprs), 1);
	if (payload_bytes > vexec_l2_cache_bytes ||
		build_bytes + payload_bytes > get_hash_memory_limit() / 2)
		return;
	key = linitial_node(Var, op->args);
	if (key->varno != inner->parent->relid)
		key = lsecond_node(Var, op->args);
	if (!slot_build_candidate(root, inner, key, text_key))
		return;

	/* Allow for a validation pass and a fresh build in the native plan. */
	validation_cost = inner->total_cost + inner->rows * cpu_tuple_cost;
	cost.startup = rowpath->jpath.path.startup_cost + validation_cost + vexec_batch_setup_cost;
	cost.total = Max(cost.startup, rowpath->jpath.path.total_cost + validation_cost +
					 vexec_batch_setup_cost -
					 (outer->rows + rowpath->jpath.path.rows) * cpu_operator_cost);
	cp = (CustomPath *) hashjoin_path(joinrel, jointype, extra->inner_unique,
									 extra->restrictlist, outer, inner, clauses,
									 rowpath->jpath.path.rows, &cost);
	cp->methods = &slot_hashjoin_path_methods;
	/* Both branches must return the same projection. Core can put an
	 * additional projection above the custom node. */
	cp->flags &= ~CUSTOMPATH_SUPPORT_PROJECTION;
	cp->custom_paths = lappend(cp->custom_paths, rowpath);
	add_path(joinrel, &cp->path);
}

/*
 * A hash join's vector alternative (§3.3.3, Hash joins): an inner, left,
 * semi, anti or right join with hash-joinable clauses, where the join's
 * strategy mask allows a hash join, over the cheapest unparameterized paths
 * of the two sides.  Nothing of extra's own is kept: the restrictlist is
 * the join relation's, which core's paths keep too.
 */
void
vexec_consider_hashjoin(PlannerInfo *root, RelOptInfo *joinrel, RelOptInfo *outerrel,
						RelOptInfo *innerrel, JoinType jointype, JoinPathExtraData *extra,
						VexecPlanState *ps)
{
	VexecAlt   *alt = NULL;
	bool		add = ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE;
	Path	   *added = NULL;
	List	   *clauses;
	Path	   *outer = outerrel->cheapest_total_path;
	Path	   *inner = innerrel->cheapest_total_path;
	JoinType	orig_jointype = jointype;
	HashPath   *rowpath;
	VexecCost	cost;
	VexecSteps	steps;
	const char *refusal = NULL;
	ListCell   *lc;
	int			nkernel = 0;
	double		heap_credit = 0.0;

	if (ps->record)
		alt = vexec_alt_record(ps, "VecHashJoin", vexec_relids_names(root, joinrel->relids),
							   root, joinrel->relids);
	if (alt == NULL && !add)
		return;

	/*
	 * A semi join's inner side made unique, then joined: an inner join to
	 * core's paths (joinpath.c, add_paths_to_joinrel()), over the unique
	 * relation's paths.
	 */
	if (jointype == JOIN_UNIQUE_INNER || jointype == JOIN_UNIQUE_OUTER)
		jointype = JOIN_INNER;

	if (!join_type_supported(jointype))
		refusal = psprintf("a %s join", join_type_name(jointype));
	else if (!vexec_enable_hashjoin)
		refusal = "vexec.enable_hashjoin is off";
	else if ((extra->pgs_mask & PGS_HASHJOIN) == 0)
		refusal = "hash joins are disabled";
	else if (runtime_filter_may_take(jointype))
		refusal = "a join gp_core's runtime filter may take (gp.enable_runtime_filter)";
	else if (IS_GROUPED_REL(joinrel))
		refusal = "eager aggregation's grouped join";
	else if (joinrel->lateral_relids != NULL)
		refusal = "lateral references";
	else if (outer == NULL || inner == NULL ||
			 PATH_REQ_OUTER(outer) != NULL || PATH_REQ_OUTER(inner) != NULL)
		refusal = "a parameterized input";
	else if (jointype == JOIN_RIGHT && IS_DUMMY_REL(outerrel))
		/* The opposite left join can emit the preserved input without
		 * building a hash table over it. */
		refusal = "a right join with an empty probe";
	else if (ps->mode != VEXEC_MODE_FORCE && Max(outer->rows, inner->rows) < vexec_min_rows)
		refusal = psprintf("%.0f rows at most a side, fewer than vexec.min_rows",
						   Max(outer->rows, inner->rows));
	if (refusal != NULL)
	{
		vexec_alt_refuse(ps, alt, refusal);
		goto done;
	}
	clauses = hash_clauses(joinrel, outerrel, innerrel, jointype, extra);
	if (clauses == NIL)
	{
		vexec_alt_refuse(ps, alt, "no hash-joinable clause");
		goto done;
	}
	foreach(lc, extra->restrictlist)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

		/* a gating clause core's join plan puts in a Result; a scan's plan would drop it */
		if (rinfo->pseudoconstant)
		{
			vexec_alt_refuse(ps, alt, "a pseudoconstant join clause");
			goto done;
		}
	}
	foreach(lc, clauses)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		OpExpr	   *op = castNode(OpExpr, rinfo->clause);

		if (!op_strict(op->opno))
		{
			vexec_alt_refuse(ps, alt, "a hash operator that is not strict");
			goto done;
		}
	}
	memset(&steps, 0, sizeof(steps));
	vexec_oracle_exprs(root, extra->restrictlist, &steps);
	if (steps.refusal)
	{
		vexec_alt_refuse(ps, alt, steps.refusal);
		goto done;
	}

	rowpath = row_hashjoin(root, joinrel, jointype, clauses, outer, inner, extra);
	foreach(lc, clauses)
	{
		RestrictInfo *rinfo = lfirst(lc);
		OpExpr	   *op = castNode(OpExpr, rinfo->clause);

		set_opfuncid(op);
		if (vexec_kernel_bound(op->opfuncid, exprType(linitial(op->args)), op->inputcollid))
			nkernel++;
	}
	vexec_cost_hashjoin(root, &rowpath->jpath.path, outer, inner, list_length(clauses),
						nkernel, vexec_is_vector_path(outer), vexec_is_vector_path(inner), extra, &cost);
	if (ps->mode == VEXEC_MODE_AUTO && orig_jointype == JOIN_INNER &&
		extra->inner_unique && list_length(extra->restrictlist) == 1 && nkernel == 1)
		heap_credit = heap_join_filter_credit(root, outer, inner, clauses, rowpath->jpath.path.rows);
	if (heap_credit > 0.0 && vexec_is_scan_path(outer))
		credit_heap_join_filter(outer, &cost, heap_credit);
	if (alt != NULL)
		vexec_alt_costed(ps, alt, &cost,
						 psprintf("%s join, outer %s, inner %s; %s, %d with kernels",
								  join_type_name(jointype),
								  vexec_relids_names(root, outerrel->relids),
								  vexec_relids_names(root, innerrel->relids),
								  count_of(list_length(clauses), "hash clause", "hash clauses"),
								  nkernel));
	if (add)
	{
		added = hashjoin_path(joinrel, jointype, extra->inner_unique, extra->restrictlist,
							  outer, inner, clauses, rowpath->jpath.path.rows, &cost);
		if (ps->mode == VEXEC_MODE_FORCE)
			force_keep(joinrel, false, jointype, extra, outer, inner, clauses,
					   rowpath->jpath.path.rows, &cost);
		else
		{
			add_path(joinrel, added);
			if (orig_jointype == jointype)
				add_slot_hashjoin(root, joinrel, jointype, extra, rowpath, outer, inner, clauses);
			if (orig_jointype == JOIN_INNER && list_length(extra->restrictlist) == 1 &&
				nkernel == 1)
			{
				Path *probe = batch_probe_scan(root, ps, outer, inner, clauses,
											   rowpath->jpath.path.rows, heap_credit > 0.0);

				if (probe)
					add_batch_probe_join(root, ps, alt, joinrel, jointype, extra,
										 probe, inner, clauses, heap_credit, false);
			}
		}
		ps->npossible++;

		/*
		 * A partial path too (V4), as hash_inner_and_outer() makes a
		 * parallel-oblivious one (joinpath.c): the outer side's cheapest
		 * partial path, which the Gather's participants share, and the
		 * inner side whole in each, its cheapest parallel-safe path, each
		 * participant building its own table.  Not a right join, whose
		 * unmatched inner rows each participant would return; not a join
		 * made unique on one side.
		 */
		if (joinrel->consider_parallel && outerrel->partial_pathlist != NIL &&
			(orig_jointype == JOIN_INNER || orig_jointype == JOIN_LEFT ||
			 orig_jointype == JOIN_SEMI || orig_jointype == JOIN_ANTI))
		{
			Path	   *pouter = linitial(outerrel->partial_pathlist);
			Path	   *pinner = inner->parallel_safe ? inner :
				get_cheapest_parallel_safe_total_inner(innerrel->pathlist);

			if (pinner != NULL && PATH_REQ_OUTER(pinner) == NULL && pouter->parallel_workers > 0)
			{
				HashPath   *prowpath = row_hashjoin(root, joinrel, jointype, clauses,
													pouter, pinner, extra);
				VexecCost	pcost;
				Path	   *ppath;

				vexec_cost_hashjoin(root, &prowpath->jpath.path, pouter, pinner,
									list_length(clauses), nkernel,
									vexec_is_vector_path(pouter), vexec_is_vector_path(pinner),
								extra, &pcost);
				ppath = hashjoin_path(joinrel, jointype, extra->inner_unique, extra->restrictlist,
									  pouter, pinner, clauses, prowpath->jpath.path.rows, &pcost);
				ppath->parallel_safe = true;
				ppath->parallel_workers = pouter->parallel_workers;
				if (ps->mode == VEXEC_MODE_FORCE)
					force_keep(joinrel, true, jointype, extra, pouter, pinner, clauses,
							   prowpath->jpath.path.rows, &pcost);
				else
				{
					double		rows = prowpath->jpath.path.rows;
					double		credit;

					add_partial_path(joinrel, ppath);
					/*
					 * Each participant can lend its private dimension's keys
					 * to its own share of the heap probe. Require stronger
					 * selectivity here, where a serial plan can also apply
					 * enclosing joins' filters before it deforms the fact rows.
					 */
					if (orig_jointype == JOIN_INNER && extra->inner_unique &&
						list_length(extra->restrictlist) == 1 && nkernel == 1 &&
						rows <= pouter->rows / 16 &&
						(credit = heap_join_filter_credit(root, pouter, pinner, clauses, rows)) > 0.0)
					{
						Path	   *probe = vexec_is_scan_path(pouter) ? pouter :
							batch_probe_scan(root, ps, pouter, pinner, clauses, rows, true);

						if (probe)
							add_batch_probe_join(root, ps, alt, joinrel, jointype, extra,
											 probe, pinner, clauses, credit, true);
					}
				}
			}
		}
	}

done:
	if (ps->mode == VEXEC_MODE_FORCE)
	{
		force_vector_paths(joinrel, added);
		force_vector_partial_paths(joinrel);
	}
}

/* ---------------------------------------------------------------------
 * PostgreSQL's planner: the plan
 * ---------------------------------------------------------------------
 */

/*
 * The nullingrels a join's expressions match its scan tuple by.
 * set_customscan_references() matches each Var and PlaceHolderVar of the
 * join's target list, quals and custom_exprs to custom_scan_tlist by its
 * relation and column, or its phid, and asks for the same nullingrels
 * (setrefs.c, fix_upper_expr(), NRM_EQUAL).  Above an outer join a column
 * of its nullable side carries the join, below it not; the join's own
 * clauses read it below, its output above.  So each scan tuple column takes
 * the version the output reads it in, and every reference to it in the
 * clauses that version too.  The walk is fix_upper_expr()'s: an expression
 * equal to a scan tuple column that is not a Var matches whole and is left
 * as it is; a PlaceHolderVar a child supplies matches by its phid; one the
 * join evaluates is looked into, and the Vars in it are read above the
 * join, as its output's are.
 */
typedef struct NullingContext
{
	List	   *entries;		/* custom_scan_tlist */
	List	   *above;			/* Vars and PlaceHolderVars as the output
								 * reads them */
} NullingContext;

static TargetEntry *
entry_of_var(List *entries, Var *var)
{
	ListCell   *lc;

	foreach(lc, entries)
	{
		Var		   *e = (Var *) lfirst_node(TargetEntry, lc)->expr;

		if (IsA(e, Var) && e->varno == var->varno && e->varattno == var->varattno &&
			e->varlevelsup == var->varlevelsup)
			return lfirst(lc);
	}
	return NULL;
}

static TargetEntry *
entry_of_phv(List *entries, PlaceHolderVar *phv)
{
	ListCell   *lc;

	foreach(lc, entries)
	{
		PlaceHolderVar *e = (PlaceHolderVar *) lfirst_node(TargetEntry, lc)->expr;

		if (IsA(e, PlaceHolderVar) && e->phid == phv->phid && e->phlevelsup == phv->phlevelsup)
			return lfirst(lc);
	}
	return NULL;
}

/* An expression the scan tuple has as a column of its own, not a Var. */
static bool
matches_whole(List *entries, Node *node)
{
	ListCell   *lc;

	if (IsA(node, Const) || IsA(node, Param))
		return false;
	foreach(lc, entries)
	{
		Node	   *e = (Node *) lfirst_node(TargetEntry, lc)->expr;

		if (!IsA(e, Var) && !IsA(e, PlaceHolderVar) && equal(e, node))
			return true;
	}
	return false;
}

static bool
collect_above_walker(Node *node, NullingContext *ctx)
{
	if (node == NULL)
		return false;
	if (IsA(node, Var))
	{
		if (((Var *) node)->varlevelsup == 0)
			ctx->above = lappend(ctx->above, node);
		return false;
	}
	if (IsA(node, PlaceHolderVar))
	{
		PlaceHolderVar *phv = (PlaceHolderVar *) node;

		if (entry_of_phv(ctx->entries, phv) != NULL)
		{
			ctx->above = lappend(ctx->above, node);
			return false;
		}
		return collect_above_walker((Node *) phv->phexpr, ctx);
	}
	if (matches_whole(ctx->entries, node))
		return false;
	return expression_tree_walker(node, collect_above_walker, ctx);
}

/* A scan tuple column, its Var or PlaceHolderVar in the version above. */
static Expr *
entry_as_above(Expr *expr, List *above)
{
	ListCell   *lc;

	foreach(lc, above)
	{
		Node	   *a = lfirst(lc);

		if (IsA(expr, Var) && IsA(a, Var))
		{
			Var		   *v = (Var *) expr;
			Var		   *av = (Var *) a;

			if (av->varno == v->varno && av->varattno == v->varattno &&
				av->varlevelsup == v->varlevelsup)
			{
				if (bms_equal(av->varnullingrels, v->varnullingrels))
					return expr;
				v = copyObject(v);
				v->varnullingrels = bms_copy(av->varnullingrels);
				return (Expr *) v;
			}
		}
		else if (IsA(expr, PlaceHolderVar) && IsA(a, PlaceHolderVar))
		{
			PlaceHolderVar *p = (PlaceHolderVar *) expr;
			PlaceHolderVar *ap = (PlaceHolderVar *) a;

			if (ap->phid == p->phid && ap->phlevelsup == p->phlevelsup)
			{
				if (bms_equal(ap->phnullingrels, p->phnullingrels))
					return expr;
				p = copyObject(p);
				p->phnullingrels = bms_copy(ap->phnullingrels);
				return (Expr *) p;
			}
		}
	}
	return expr;
}

/* An expression's references to the scan tuple, in its columns' versions. */
static Node *
as_entries_mutator(Node *node, NullingContext *ctx)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Var))
	{
		TargetEntry *tle = entry_of_var(ctx->entries, (Var *) node);
		Var		   *e;

		if (tle == NULL)
			return node;
		e = (Var *) tle->expr;
		if (bms_equal(e->varnullingrels, ((Var *) node)->varnullingrels))
			return node;
		node = (Node *) copyObject(node);
		((Var *) node)->varnullingrels = bms_copy(e->varnullingrels);
		return node;
	}
	if (IsA(node, PlaceHolderVar))
	{
		PlaceHolderVar *phv = (PlaceHolderVar *) node;
		TargetEntry *tle = entry_of_phv(ctx->entries, phv);

		if (tle == NULL)
		{
			phv = copyObject(phv);
			phv->phexpr = (Expr *) as_entries_mutator((Node *) phv->phexpr, ctx);
			return (Node *) phv;
		}
		if (!bms_equal(((PlaceHolderVar *) tle->expr)->phnullingrels, phv->phnullingrels))
		{
			phv = copyObject(phv);
			phv->phnullingrels = bms_copy(((PlaceHolderVar *) tle->expr)->phnullingrels);
		}
		return (Node *) phv;
	}
	if (matches_whole(ctx->entries, node))
		return node;
	return expression_tree_mutator(node, as_entries_mutator, ctx);
}

/*
 * setrefs requires one version of each column in the custom scan tuple.
 * Use the output's nulling relids, including columns of a projection that
 * create_projection_plan() can put on this node after it is constructed.
 */
static void
join_scan_columns(RelOptInfo *rel, List *entries, List *target, List *otherclauses)
{
	NullingContext ctx = {entries, NIL};
	ListCell   *lc;

	(void) collect_above_walker((Node *) rel->reltarget->exprs, &ctx);
	(void) collect_above_walker((Node *) target, &ctx);
	(void) collect_above_walker((Node *) otherclauses, &ctx);
	foreach(lc, entries)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, lc);

		tle->expr = entry_as_above(tle->expr, ctx.above);
	}
}

/* A spatial join tests ON on candidate pairs, before null extension. */
void
vexec_spatial_join_columns(RelOptInfo *rel, CustomScan *scan)
{
	NullingContext ctx = {scan->custom_scan_tlist, NIL};

	join_scan_columns(rel, ctx.entries, scan->scan.plan.targetlist, NIL);
	scan->scan.plan.qual = (List *) as_entries_mutator((Node *) scan->scan.plan.qual, &ctx);
}

/* The plan of a VecHashJoin path. */
static Plan *
plan_vechashjoin(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
				 List *tlist, List *clauses, List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);
	Plan	   *outer_plan = linitial(custom_plans);
	Plan	   *inner_plan = lsecond(custom_plans);
	Path	   *outer_path = linitial(best_path->custom_paths);
	Path	   *inner_path = lsecond(best_path->custom_paths);
	List	   *priv = best_path->custom_private;
	JoinType	jointype = intVal(linitial(priv));
	List	   *hashrinfos = lthird(priv);
	List	   *restrictlist = lfourth(priv);
	List	   *joinclauses;
	List	   *otherclauses;
	List	   *hashclauses = NIL;
	List	   *okeys = NIL;
	List	   *ikeys = NIL;
	List	   *scan_tlist = NIL;
	VexecJoinPlan plan;
	ListCell   *lc;
	int			resno = 1;

	(void) clauses;
	memset(&plan, 0, sizeof(plan));
	plan.jointype = jointype;
	plan.inner_unique = boolVal(lsecond(priv));
	plan.device = list_length(priv) > 4 && boolVal(list_nth(priv, 4));
	plan.slot_probe = best_path->methods == &slot_hashjoin_path_methods;
	{
		VexecPlanState *ps = vexec_plan_state(root);

		if (ps != NULL)
			ps->joins_built = true;
	}

	/* the join's clauses, as create_hashjoin_plan() sorts them (createplan.c) */
	joinclauses = order_quals(root, restrictlist);
	if (IS_OUTER_JOIN(jointype))
		extract_actual_join_clauses(joinclauses, rel->relids, &joinclauses, &otherclauses);
	else
	{
		joinclauses = extract_actual_clauses(joinclauses, false);
		otherclauses = NIL;
	}
	joinclauses = list_difference(joinclauses, get_actual_clauses(hashrinfos));
	foreach(lc, hashrinfos)
	{
		OpExpr	   *op = switched_clause(lfirst_node(RestrictInfo, lc), outer_path->parent->relids);

		hashclauses = lappend(hashclauses, op);
		plan.hashoperators = lappend_oid(plan.hashoperators, op->opno);
		plan.hashcollations = lappend_oid(plan.hashcollations, op->inputcollid);
		okeys = lappend(okeys, linitial(op->args));
		ikeys = lappend(ikeys, lsecond(op->args));
	}

	/* the scan tuple: the outer plan's columns, then the inner plan's */
	foreach(lc, outer_plan->targetlist)
		scan_tlist = lappend(scan_tlist,
							 makeTargetEntry(copyObject(lfirst_node(TargetEntry, lc)->expr),
											 resno++, NULL, false));
	foreach(lc, inner_plan->targetlist)
		scan_tlist = lappend(scan_tlist,
							 makeTargetEntry(copyObject(lfirst_node(TargetEntry, lc)->expr),
											 resno++, NULL, false));
	plan.nouter = list_length(outer_plan->targetlist);
	plan.ninner = list_length(inner_plan->targetlist);
	plan.inner_rows = inner_path->rows;

	join_scan_columns(rel, scan_tlist, tlist, otherclauses);

	/* Keep pushed-down joins and parameterized probes in the FDW. A
	 * selected local hash join can read either side in batches. Its
	 * probe can stop early under LIMIT or an enclosing query. */
	if (!plan.slot_probe && !best_path->path.parallel_aware)
	{
		inner_plan = vexec_foreign_input(root, inner_plan);
		if (vexec_batch_probe_allowed(root))
			outer_plan = vexec_foreign_input(root, outer_plan);
	}

	cscan->scan.plan.targetlist = tlist;
	cscan->scan.plan.qual = otherclauses;
	cscan->scan.plan.lefttree = outer_plan;
	cscan->scan.plan.righttree = inner_plan;
	cscan->scan.scanrelid = 0;
	cscan->flags = best_path->flags;
	cscan->custom_plans = NIL;
	if (plan.slot_probe)
	{
		Plan	   *fallback = lthird(custom_plans);

		fallback = change_plan_targetlist(fallback, copyObject(tlist),
										 best_path->path.parallel_safe);
		cscan->custom_plans = list_make1(fallback);
	}
	cscan->custom_scan_tlist = scan_tlist;
	{
		NullingContext ctx = {scan_tlist, NIL};

		cscan->custom_exprs = list_make4(as_entries_mutator((Node *) hashclauses, &ctx),
										 as_entries_mutator((Node *) joinclauses, &ctx),
										 as_entries_mutator((Node *) okeys, &ctx),
										 as_entries_mutator((Node *) ikeys, &ctx));
	}
	cscan->custom_private = vexec_join_plan_encode(&plan);
	cscan->methods = vexec_hashjoin_methods();
	return &cscan->scan.plan;
}

/* The scan tuple's entries of a side: its columns, as OUTER_VAR or INNER_VAR. */
static List *
side_entries(List *scan_tlist, List *child_tlist, int varno)
{
	ListCell   *lc;

	foreach(lc, child_tlist)
	{
		Var		   *v = makeVarFromTargetEntry(varno, lfirst_node(TargetEntry, lc));

		v->varnosyn = 0;
		v->varattnosyn = 0;
		scan_tlist = lappend(scan_tlist, makeTargetEntry((Expr *) v, list_length(scan_tlist) + 1,
														 NULL, false));
	}
	return scan_tlist;
}

/*
 * A finished plan's VecHashJoins, their scan tuples made references to
 * their sides' columns -- OUTER_VAR and INNER_VAR Vars, as the builder from
 * ORCA's HashJoin makes them -- once set_plan_references() has matched
 * their expressions to them (planner_shutdown_hook).  The executor reads
 * the scan tuple's types, the same; EXPLAIN resolves a join row's column
 * through the side it comes from, as it resolves a HashJoin's: a Var of a
 * CTE's or a subquery's record type is deparsed in the plan that scans it,
 * where ruleutils.c looks for it (get_name_for_var_field()), not in the
 * join's.
 */
static void
finish_walker(Plan *plan)
{
	ListCell   *lc;

	if (plan == NULL)
		return;
	check_stack_depth();
	switch (nodeTag(plan))
	{
		case T_CustomScan:
			{
				CustomScan *cscan = (CustomScan *) plan;

				if ((cscan->methods == vexec_hashjoin_methods() ||
					 cscan->methods == vexec_interval_methods() ||
					 cscan->methods == vexec_spatial_methods() ||
					 cscan->methods == vexec_aggjoin_methods()) &&
					plan->lefttree != NULL && plan->righttree != NULL)
				{
					List	   *scan_tlist = NIL;

					scan_tlist = side_entries(scan_tlist, plan->lefttree->targetlist, OUTER_VAR);
					scan_tlist = side_entries(scan_tlist, plan->righttree->targetlist, INNER_VAR);
					if (list_length(scan_tlist) == list_length(cscan->custom_scan_tlist))
						cscan->custom_scan_tlist = scan_tlist;
				}
				else if (cscan->methods == vexec_udf_window_methods())
					vexec_udf_window_finish(cscan);
				else if (cscan->methods == vexec_stream_window_methods())
					vexec_stream_window_finish(cscan);
				else if ((cscan->methods == vexec_repart_methods() ||
						  cscan->methods == vexec_window_methods() ||
						  cscan->methods == vexec_extent_methods() ||
						  cscan->methods == vexec_spatial_count_methods()) && plan->lefttree != NULL)
				{
					/* The scan tuple is the child's row. */
					List	   *scan_tlist = side_entries(NIL, plan->lefttree->targetlist, OUTER_VAR);

					if (list_length(scan_tlist) == list_length(cscan->custom_scan_tlist))
						cscan->custom_scan_tlist = scan_tlist;
				}
				else if (cscan->methods == vexec_sort_methods() && plan->lefttree != NULL)
				{
					/*
					 * VecSort's: its child's row (sort.c) -- but where its
					 * columns are fetched late, by TID, the relation's own
					 * columns, which the executor computes them from
					 */
					List	   *scan_tlist = side_entries(NIL, plan->lefttree->targetlist, OUTER_VAR);
					VexecSortPlan sp;

					vexec_sort_plan_decode(cscan, &sp);
					if (sp.late_tidcol == 0 &&
						list_length(scan_tlist) == list_length(cscan->custom_scan_tlist))
						cscan->custom_scan_tlist = scan_tlist;
				}
				foreach(lc, cscan->custom_plans)
					finish_walker(lfirst(lc));
				break;
			}
		case T_Append:
			foreach(lc, ((Append *) plan)->appendplans)
				finish_walker(lfirst(lc));
			break;
		case T_MergeAppend:
			foreach(lc, ((MergeAppend *) plan)->mergeplans)
				finish_walker(lfirst(lc));
			break;
		case T_BitmapAnd:
			foreach(lc, ((BitmapAnd *) plan)->bitmapplans)
				finish_walker(lfirst(lc));
			break;
		case T_BitmapOr:
			foreach(lc, ((BitmapOr *) plan)->bitmapplans)
				finish_walker(lfirst(lc));
			break;
		case T_SubqueryScan:
			finish_walker(((SubqueryScan *) plan)->subplan);
			break;
		default:
			break;
	}
	finish_walker(plan->lefttree);
	finish_walker(plan->righttree);
}

void
vexec_join_finish_plan(PlannedStmt *pstmt)
{
	ListCell   *lc;

	finish_walker(pstmt->planTree);
	foreach(lc, pstmt->subplans)
		finish_walker(lfirst(lc));
}

/* ---------------------------------------------------------------------
 * ORCA's HashJoin
 * ---------------------------------------------------------------------
 */

/* Whether ORCA's HashJoin can be a VecHashJoin, and why not. */
const char *
vexec_orca_hashjoin_refusal(HashJoin *hj)
{
	Plan	   *hash = hj->join.plan.righttree;
	ListCell   *lc;

	if (!join_type_supported(hj->join.jointype))
		return psprintf("a %s join", join_type_name(hj->join.jointype));
	if (hash == NULL || !IsA(hash, Hash) || hash->lefttree == NULL)
		return "no Hash node over its inner side";
	if (hash->qual != NIL || hash->initPlan != NIL)
		return "a Hash node with conditions or InitPlans of its own";
	if (list_length(hash->targetlist) != list_length(hash->lefttree->targetlist))
		return "a Hash node that projects";
	if (hj->hashclauses == NIL || hj->hashkeys == NIL ||
		list_length(hj->hashkeys) != list_length(((Hash *) hash)->hashkeys) ||
		list_length(hj->hashkeys) != list_length(hj->hashoperators))
		return "no hash keys";
	foreach(lc, hj->hashoperators)
		if (!op_strict(lfirst_oid(lc)))
			return "a hash operator that is not strict";
	if (hj->join.plan.lefttree == NULL)
		return "no outer side";
	return NULL;
}

typedef struct OrcaJoinContext
{
	int			nouter;
	bool		hash_keys;		/* the Hash node's: OUTER_VAR is its input,
								 * the inner side (setrefs.c,
								 * set_hash_references) */
} OrcaJoinContext;

/* The HashJoin's references to its sides, as references to the join row. */
static Node *
orca_join_mutator(Node *node, OrcaJoinContext *ctx)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;

		if (var->varno == OUTER_VAR || var->varno == INNER_VAR)
		{
			Var		   *v = copyObject(var);
			bool		inner = var->varno == INNER_VAR || ctx->hash_keys;

			v->varno = INDEX_VAR;
			if (inner && var->varattno > 0)
				v->varattno = ctx->nouter + var->varattno;
			return (Node *) v;
		}
		return node;
	}
	return expression_tree_mutator(node, orca_join_mutator, ctx);
}

static Node *
orca_join_expr(Node *node, int nouter, bool hash_keys)
{
	OrcaJoinContext ctx = {nouter, hash_keys};

	return orca_join_mutator(node, &ctx);
}

/*
 * VecHashJoin in place of the HashJoin ORCA's translator built: its outer
 * side as it is, its Hash node's input as its inner side, the HashJoin's
 * plan node id, costs and parameters kept.  The Hash node goes: the
 * VecHashJoin is both.
 */
Plan *
vexec_build_hashjoin_from_hashjoin(HashJoin *hj)
{
	CustomScan *cscan = makeNode(CustomScan);
	Plan	   *outer = hj->join.plan.lefttree;
	Hash	   *hash = (Hash *) hj->join.plan.righttree;
	Plan	   *inner = hash->plan.lefttree;
	VexecJoinPlan plan;
	List	   *scan_tlist = NIL;
	int			nouter = list_length(outer->targetlist);

	memset(&plan, 0, sizeof(plan));
	plan.jointype = hj->join.jointype;
	plan.inner_unique = hj->join.inner_unique;
	plan.nouter = nouter;
	plan.ninner = list_length(inner->targetlist);
	plan.hashoperators = hj->hashoperators;
	plan.hashcollations = hj->hashcollations;
	plan.inner_rows = inner->plan_rows;
	plan.device = vexec_join_device(hj->join.jointype, hj->hashclauses, outer->plan_rows,
									inner->plan_rows);

	scan_tlist = side_entries(scan_tlist, outer->targetlist, OUTER_VAR);
	scan_tlist = side_entries(scan_tlist, inner->targetlist, INNER_VAR);

	cscan->scan.plan = hj->join.plan;
	cscan->scan.plan.type = T_CustomScan;
	cscan->scan.plan.targetlist = (List *) orca_join_expr((Node *) hj->join.plan.targetlist,
														  nouter, false);
	cscan->scan.plan.qual = vexec_flat_quals((List *) orca_join_expr((Node *) hj->join.plan.qual, nouter, false));
	cscan->scan.plan.lefttree = outer;
	cscan->scan.plan.righttree = inner;
	cscan->scan.scanrelid = 0;
	cscan->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cscan->custom_plans = NIL;
	cscan->custom_scan_tlist = scan_tlist;
	cscan->custom_exprs = list_make4(orca_join_expr((Node *) hj->hashclauses, nouter, false),
									 vexec_flat_quals((List *) orca_join_expr((Node *) hj->join.joinqual, nouter, false)),
									 orca_join_expr((Node *) hj->hashkeys, nouter, false),
									 orca_join_expr((Node *) hash->hashkeys, nouter, true));
	cscan->custom_private = vexec_join_plan_encode(&plan);
	cscan->methods = vexec_hashjoin_methods();
	return &cscan->scan.plan;
}
