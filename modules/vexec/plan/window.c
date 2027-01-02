/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * window.c
 *	  VecWindowHashAgg under WindowAgg in PostgreSQL and ORCA
 *	  (pg_vector_executor.md §3.3.4, §3.8, V5).
 *
 * PostgreSQL's planner: offer an alternative to a full Sort at
 * UPPERREL_WINDOW.  A WindowAgg needs contiguous partitions and ordered
 * rows inside each partition.  It can pass those rows up in hash order,
 * provided we clear the pathkeys before DISTINCT, ORDER BY or an outer
 * query can rely on the Sort's global order.
 *
 * ORCA offers its hashed window under create_vectorization_plan, which
 * vexec asks gp_orca for (orca.c, set_options) where it builds windows.
 * gp_orca's translator lowers each one it plans to a WindowAgg over a Sort
 * of the window's input by its partition columns and then its order
 * (TranslateDXLWindowHashAgg(), MakeWindowInputSort()), only where ORCA
 * takes the input to have no order, and offers the pair whole once the
 * input's nodes have been offered (gp_orca_vec.h, build_window).  Here
 * VecWindowHashAgg takes the Sort's place (exec/vecwindow.c): it hashes the
 * input's rows into the window's partitions and sorts each by the window's
 * order alone, and the WindowAgg above reads them as it read the Sort's --
 * each partition's rows together, in the window's order -- and computes
 * the window functions, PostgreSQL's own, as it computes them over any
 * input.  The partitions come in the table's order, not the partition
 * columns', which ORCA, taking the hashed window's input to have no order,
 * asks no node above it for.
 *
 * The Sort's keys are the partition's columns, each by the ordering
 * operator of the WindowAgg's equality operator for it, then the window's
 * order, each kept once (the translator's AddSortKey()): a key of the
 * window's order that is a partition key with the same operator is dropped,
 * and within a partition its rows tie on it anyway.  So the window's order
 * within a partition is the Sort's keys past the partition's.
 *
 * Declined, keeping the lowering: a window with no partition, whose Sort is
 * a sort of its whole input by the window's order; a partition key whose
 * equality operator has no hash function, which ORCA's metadata would have
 * kept from hashing anyway; a Sort that is not the lowering's shape; and in
 * auto mode an input of fewer rows than vexec.min_rows.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "utils/memutils.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"

#include "vexec.h"
#include "exec/exec.h"
#include "expr/kernel.h"
#include "plan/plan.h"

/* A last-level spill sorts on all keys. In memory only ORDER BY is needed. */
static void
window_sort_key(VexecWindowPlan *plan, int col, Oid op, Oid coll, bool nullsfirst,
				bool within)
{
	plan->sortcols = lappend_int(plan->sortcols, col);
	plan->sortops = lappend_oid(plan->sortops, op);
	plan->sortcollations = lappend_oid(plan->sortcollations, coll);
	plan->sortnullsfirst = lappend_int(plan->sortnullsfirst, nullsfirst);
	if (within)
	{
		plan->ordcols = lappend_int(plan->ordcols, col);
		plan->ordops = lappend_oid(plan->ordops, op);
		plan->ordcollations = lappend_oid(plan->ordcollations, coll);
		plan->ordnullsfirst = lappend_int(plan->ordnullsfirst, nullsfirst);
	}
}

/*
 * The child is planned with CP_EXACT_TLIST. Resolve sortgrouprefs against
 * our identical, labelled target, just as create_windowagg_plan() will.
 * The clause retains ordering operators, collations (on the expressions)
 * and NULL placement even for keys elided from PostgreSQL's pathkeys.
 */
static Plan *
plan_hash_window(PlannerInfo *root, RelOptInfo *rel, CustomPath *path,
				 List *tlist, List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	Plan	   *child = linitial(children);
	WindowClause *wc = linitial_node(WindowClause, path->custom_private);
	VexecWindowPlan plan = {0};

	foreach_node(SortGroupClause, key, wc->partitionClause)
	{
		TargetEntry *tle = get_sortgroupclause_tle(key, tlist);
		Oid			coll = exprCollation((Node *) tle->expr);

		plan.partcols = lappend_int(plan.partcols, tle->resno);
		plan.parteqops = lappend_oid(plan.parteqops, key->eqop);
		plan.partcollations = lappend_oid(plan.partcollations, coll);
		window_sort_key(&plan, tle->resno, key->sortop, coll, key->nulls_first, false);
	}
	foreach_node(SortGroupClause, key, wc->orderClause)
	{
		TargetEntry *tle = get_sortgroupclause_tle(key, tlist);

		window_sort_key(&plan, tle->resno, key->sortop, exprCollation((Node *) tle->expr),
						key->nulls_first, true);
	}
	scan->scan.plan.targetlist = tlist;
	scan->scan.plan.lefttree = child;
	scan->custom_scan_tlist = copyObject(tlist);
	scan->custom_private = vexec_window_plan_encode(&plan);
	scan->methods = vexec_window_methods();
	return &scan->scan.plan;
}

static const CustomPathMethods hash_window_methods = {
	.CustomName = VEXEC_WINDOW_NAME,
	.PlanCustomPath = plan_hash_window
};

/*
 * Several frames can share a sort. Core has already proved their orders
 * compatible, but grouping by (a,b) in hash order needn't group by a.
 * Require identical partition clauses through the entire unsorted stack.
 */
static WindowAggPath *
hash_window_path(PlannerInfo *root, WindowAggPath *top, VexecPlanState *ps, VexecAlt *alt)
{
	WindowAggPath *bottom = top;
	List	   *stack = list_make1(top);
	WindowClause *wc;
	SortPath   *sort;
	Path	   *input;
	List	   *exprs = NIL;
	double		groups;
	VexecCost	cost;
	CustomPath *hash;
	Path	   *path;

	if (!vexec_enable_window || !enable_hashagg)
	{
		vexec_alt_refuse(ps, alt, !vexec_enable_window ? "vexec.enable_window is off" : "enable_hashagg is off");
		return NULL;
	}
	while (IsA(bottom->subpath, WindowAggPath))
	{
		bottom = (WindowAggPath *) bottom->subpath;
		if (!equal(top->winclause->partitionClause, bottom->winclause->partitionClause))
		{
			vexec_alt_refuse(ps, alt, "a shared sort with different window partitions");
			return NULL;
		}
		stack = lcons(bottom, stack);
	}
	wc = bottom->winclause;
	if (!IsA(bottom->subpath, SortPath))
	{
		vexec_alt_refuse(ps, alt, "no full window sort");
		return NULL;
	}
	sort = (SortPath *) bottom->subpath;
	input = sort->subpath;
	/* Preserve ordered access and the dedicated foreign window plans. */
	if (input->pathkeys || input->parent->fdwroutine || PATH_REQ_OUTER(input))
	{
		vexec_alt_refuse(ps, alt, "ordered, foreign or parameterized window input");
		return NULL;
	}
	if (ps->mode != VEXEC_MODE_FORCE && input->rows < vexec_min_rows)
	{
		vexec_alt_refuse(ps, alt, "fewer input rows than vexec.min_rows");
		return NULL;
	}
	foreach_node(SortGroupClause, key, wc->partitionClause)
	{
		Node	   *expr = get_sortgroupclause_expr(key, root->processed_tlist);
		Oid			hashfn;

		if (!key->hashable || !get_op_hash_functions_ext(key->eqop, exprType(expr), &hashfn, NULL) ||
			!vexec_kernel_permitted(hashfn) || !vexec_kernel_permitted(get_opcode(key->eqop)))
		{
			vexec_alt_refuse(ps, alt, "a partition key without usable hash and equality functions");
			return NULL;
		}
		exprs = lappend(exprs, expr);
	}
	/* With no PARTITION BY the whole input is one run. Only replace
	 * core's full sort when the columnar counting sort is available. */
	if (!wc->partitionClause)
	{
		SortGroupClause *key;
		Oid			op;

		/* Core's tuplesort is competitive on moving frames. Keep the
		 * single-run path opt-in until its crossover is established. */
		if (ps->mode != VEXEC_MODE_FORCE ||
			list_length(wc->orderClause) != 1 || input->rows < 131072 ||
			!vexec_is_scan_path(input) || vexec_scan_path_row_output(input) ||
			input->rows * (input->pathtarget->width + 64) > get_hash_memory_limit())
			return NULL;
		key = linitial_node(SortGroupClause, wc->orderClause);
		op = get_opcode(key->sortop);
		if ((op != F_INT2LT && op != F_INT2GT) ||
			exprType(get_sortgroupclause_expr(key, root->processed_tlist)) != INT2OID)
			return NULL;
	}
	groups = exprs ? estimate_num_groups(root, exprs, input->rows, NULL, NULL) : 1;
	groups = Max(1.0, Min(groups, input->rows));
	/*
	 * With very few rows per key, allocating a WinPart, copying its keys
	 * and setting up its row array dominate the work saved by hashing.
	 * In auto mode require enough rows to fill that first array on average.
	 */
	if (ps->mode != VEXEC_MODE_FORCE && groups * VEXEC_WINDOW_INITIAL_ROWS > input->rows)
	{
		vexec_alt_refuse(ps, alt, "too few estimated rows per window partition");
		return NULL;
	}
	vexec_cost_hash_window(sort, wc, groups, &cost);
	if (alt)
		vexec_alt_costed(ps, alt, &cost,
						 psprintf("estimated partitions %.0f, partition keys %d, order keys %d",
								  groups, list_length(exprs), list_length(wc->orderClause)));
	if (ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE)
		return NULL;

	hash = makeNode(CustomPath);
	hash->path.pathtype = T_CustomScan;
	hash->path.parent = sort->path.parent;
	hash->path.pathtarget = input->pathtarget;
	hash->path.parallel_safe = sort->path.parallel_safe;
	hash->path.parallel_workers = input->parallel_workers;
	hash->path.rows = input->rows;
	hash->path.disabled_nodes = input->disabled_nodes;
	hash->path.startup_cost = cost.startup;
	hash->path.total_cost = cost.total;
	hash->path.pathkeys = NIL;
	hash->custom_paths = list_make1(input);
	hash->custom_private = list_make1(wc);
	hash->methods = &hash_window_methods;

	/* The extraction cost is unchanged. Preserve core's window costs,
	 * run conditions, quals and frame semantics on independent paths. */
	path = &hash->path;
	foreach_node(WindowAggPath, old, stack)
	{
		WindowAggPath *copy = makeNode(WindowAggPath);

		*copy = *old;
		copy->subpath = path;
		copy->path.pathkeys = NIL;
		copy->path.disabled_nodes = path->disabled_nodes;
		copy->path.startup_cost += cost.startup - cost.row_startup;
		copy->path.total_cost += cost.total - cost.row_total;
		path = &copy->path;
	}
	return castNode(WindowAggPath, path);
}

void
vexec_consider_windows(PlannerInfo *root, RelOptInfo *rel, VexecPlanState *ps)
{
	List	   *paths = NIL;
	ListCell   *lc;

	/*
	 * StreamingWindow can consume either input. Build both alternatives
	 * before add_path() can discard a WindowAggPath, retaining the packed
	 * sort where it wins even in force mode.
	 */
	foreach(lc, rel->pathlist)
	{
		WindowAggPath *wp = lfirst(lc);
		WindowAggPath *hashed;
		VexecAlt   *alt = NULL;
		Path	   *stream = NULL;

		if (!IsA(wp, WindowAggPath))
			continue;
		if (ps->record)
			alt = vexec_alt_record(ps, VEXEC_WINDOW_NAME, "window input", root, NULL);
		hashed = hash_window_path(root, wp, ps, alt);
		/* In force mode don't reintroduce the replaced Sort via a stream. */
		if (vexec_enable_window && (ps->mode == VEXEC_MODE_AUTO || ps->mode == VEXEC_MODE_FORCE))
			stream = vexec_stream_window_path(root, wp, hashed && ps->mode == VEXEC_MODE_FORCE);
		if (stream)
			paths = lappend(paths, stream);
		if (vexec_enable_window &&
			(ps->mode == VEXEC_MODE_AUTO || (ps->mode == VEXEC_MODE_FORCE && !hashed)))
		{
			Path *sort = vexec_text_window_sort(root, wp);

			if (sort)
			{
				WindowAggPath *copy = makeNode(WindowAggPath);

				*copy = *wp;
				copy->subpath = sort;
				copy->path.startup_cost += sort->startup_cost - wp->subpath->startup_cost;
				copy->path.total_cost += sort->total_cost - wp->subpath->total_cost;
				paths = lappend(paths, copy);
			}
		}
		if (!hashed)
			continue;
		paths = lappend(paths, hashed);
		stream = vexec_stream_window_path(root, hashed, false);
		if (stream)
			paths = lappend(paths, stream);
		ps->npossible++;
		if (ps->mode == VEXEC_MODE_FORCE)
			rel->pathlist = foreach_delete_current(rel->pathlist, lc);
	}
	if (paths)
		ps->sorts_built = true;
	foreach_ptr(Path, path, paths)
		add_path(rel, path);
}

/* ORCA's translator offers an already lowered WindowAgg/Sort pair. */

/* An expression over the Sort's child, as OUTER_VAR, over the scan tuple. */
static Node *
outer_to_index_mutator(Node *node, void *context)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Var) && ((Var *) node)->varno == OUTER_VAR)
	{
		Var		   *v = copyObject((Var *) node);

		v->varno = INDEX_VAR;
		return (Node *) v;
	}
	return expression_tree_mutator(node, outer_to_index_mutator, context);
}

/*
 * Why the lowered window cannot be VecWindowHashAgg, or NULL; the window's
 * order within a partition, the Sort's keys past the partition's, in *plan.
 */
static const char *
window_refusal(WindowAgg *window, Sort *sort, VexecWindowPlan *plan)
{
	Plan	   *input = sort->plan.lefttree;
	int			npart = 0;
	ListCell   *lc;
	int			i;

	if (window->partNumCols <= 0)
		return "no partition: its lowering is a sort of its whole input";
	if (input == NULL || sort->plan.qual != NIL || sort->numCols <= 0 ||
		list_length(sort->plan.targetlist) != list_length(input->targetlist))
		return "a Sort not of the lowering's shape";
	foreach(lc, sort->plan.targetlist)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, lc);

		if (!IsA(tle->expr, Var) || ((Var *) tle->expr)->varno != OUTER_VAR ||
			((Var *) tle->expr)->varattno != tle->resno)
			return "a Sort that does not pass its input's columns through";
	}

	/* the partition's keys, and the Sort's first entries, made of them */
	for (i = 0; i < window->partNumCols; i++)
	{
		Oid			eqop = window->partOperators[i];
		Oid			sortop = get_ordering_op_for_equality_op(eqop, false);
		Oid			lhash;
		Oid			rhash;
		bool		seen = false;
		int			j;

		if (!get_op_hash_functions(eqop, &lhash, &rhash) || !OidIsValid(lhash))
			return psprintf("a partition key of %s, whose equality has no hash function",
							format_type_be(exprType((Node *) list_nth_node(TargetEntry,
																		   input->targetlist,
																		   window->partColIdx[i] - 1)->expr)));
		plan->partcols = lappend_int(plan->partcols, window->partColIdx[i]);
		plan->parteqops = lappend_oid(plan->parteqops, eqop);
		plan->partcollations = lappend_oid(plan->partcollations, window->partCollations[i]);

		for (j = 0; j < npart; j++)
			if (sort->sortColIdx[j] == window->partColIdx[i] &&
				sort->sortOperators[j] == sortop &&
				sort->collations[j] == window->partCollations[i] && !sort->nullsFirst[j])
				seen = true;
		if (seen)
			continue;
		if (npart >= sort->numCols || sort->sortColIdx[npart] != window->partColIdx[i] ||
			sort->sortOperators[npart] != sortop ||
			sort->collations[npart] != window->partCollations[i] || sort->nullsFirst[npart])
			return "a Sort whose first keys are not the partition's";
		npart++;
	}

	/* the window's order within a partition: the Sort's other keys */
	for (i = 0; i < sort->numCols; i++)
		window_sort_key(plan, sort->sortColIdx[i], sort->sortOperators[i], sort->collations[i],
						sort->nullsFirst[i], i >= npart);
	return NULL;
}

/*
 * The lowered hashed window, VecWindowHashAgg in its Sort's place under its
 * WindowAgg; NULL to keep the lowering.  The Sort's plan node id, costs and
 * parameters are kept, as the translator gave the Sort its input's.
 */
Plan *
vexec_build_window(VexecPlanState *ps, WindowAgg *window, List *rtable)
{
	Sort	   *sort = (Sort *) window->plan.lefttree;
	Plan	   *input;
	VexecAlt   *alt = NULL;
	VexecWindowPlan plan;
	VexecCost	cost;
	CustomScan *cscan;
	List	   *scan_tlist = NIL;
	const char *refusal;
	ListCell   *lc;

	(void) rtable;
	if (sort == NULL || !IsA(sort, Sort) || sort->plan.lefttree == NULL)
		return NULL;
	input = sort->plan.lefttree;
	if (ps->record)
		alt = vexec_alt_record(ps, "VecWindowHashAgg", "ORCA's hashed window", NULL, NULL);
	if (!vexec_enable_window)
	{
		vexec_alt_refuse(ps, alt, "vexec.enable_window is off");
		return NULL;
	}
	memset(&plan, 0, sizeof(plan));
	if ((refusal = window_refusal(window, sort, &plan)) != NULL)
	{
		vexec_alt_refuse(ps, alt, refusal);
		return NULL;
	}
	if (ps->mode != VEXEC_MODE_FORCE && input->plan_rows < vexec_min_rows)
	{
		vexec_alt_refuse(ps, alt, psprintf("%.0f input rows, fewer than vexec.min_rows",
										   input->plan_rows));
		return NULL;
	}

	memset(&cost, 0, sizeof(cost));
	cost.rows = sort->plan.plan_rows;
	vexec_alt_costed(ps, alt, &cost,
					 psprintf("ORCA's hashed window; %d partition keys, %d keys of its order within a partition, over %s",
							  list_length(plan.partcols), list_length(plan.ordcols),
							  vexec_is_vector_node(input) ? "a vector node" : "rows"));
	ps->npossible++;
	if (ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE)
		return NULL;

	/* the scan tuple: the input's row */
	foreach(lc, input->targetlist)
	{
		Var		   *v = makeVarFromTargetEntry(OUTER_VAR, lfirst_node(TargetEntry, lc));

		v->varnosyn = 0;
		v->varattnosyn = 0;
		scan_tlist = lappend(scan_tlist, makeTargetEntry((Expr *) v, list_length(scan_tlist) + 1,
														 NULL, false));
	}

	cscan = makeNode(CustomScan);
	cscan->scan.plan = sort->plan;
	cscan->scan.plan.type = T_CustomScan;
	cscan->scan.plan.targetlist = (List *)
		outer_to_index_mutator((Node *) sort->plan.targetlist, NULL);
	cscan->scan.plan.qual = NIL;
	cscan->scan.plan.lefttree = input;
	cscan->scan.plan.righttree = NULL;
	cscan->scan.scanrelid = 0;
	cscan->flags = 0;
	cscan->custom_scan_tlist = scan_tlist;
	cscan->custom_private = vexec_window_plan_encode(&plan);
	cscan->methods = vexec_window_methods();

	window->plan.lefttree = &cscan->scan.plan;
	return &window->plan;
}
