/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * build.c
 *	  The node builders (pg_vector_executor.md §3.3.2): one function per
 *	  node kind builds the CustomScan in one canonical form, from a chosen
 *	  path in PostgreSQL's planner, or from the row node ORCA's translator
 *	  has just built (plan/orca.c).
 *
 * VecScan's canonical form is a SeqScan's: scanrelid set, its quals and
 * target list reading Vars of scanrelid, custom_scan_tlist empty, so that
 * the node's scan tuple is the table's row.  In PostgreSQL's planner,
 * set_plan_references() then fixes its expressions as it fixes a scan's
 * (PG19:src/backend/optimizer/plan/setrefs.c, set_customscan_references);
 * ORCA's translator builds them in executor form already.  The storage
 * modules' O15 column walkers read such a node's Vars as they read a
 * SeqScan's (pg19/modules/gp_ao/ao_am.c:894-912).  The columns the node
 * reads are found from its Vars when it begins, since the planner may give
 * a projection-capable path a new target list after its plan is built
 * (createplan.c, create_projection_plan).
 *
 * VecResult's is a Result's: no scanrelid, its child in lefttree, its quals
 * and target list reading the child's output as OUTER_VAR.  Children stay in
 * lefttree and righttree, never custom_plans (§3.6) -- but a Vec Append's,
 * a VecResult's with its first child in lefttree and the others in
 * custom_plans (§3.22's T6).
 *
 * The builders set the flags; core copies costs, not flags
 * ([R:route_b pg19_customscan §2.1]).
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/table.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/pathnode.h"
#include "optimizer/restrictinfo.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "vexec.h"
#include "exec/exec.h"
#include "expr/expr.h"
#include "plan/plan.h"
#include "source/source.h"

/* A streaming single-relation SELECT can ask for a small input batch.
 * This is a batch size, not an input row bound: rejected rows cause more
 * batches to be fetched until Limit has enough output. Blocking upper
 * stages and unknown runtime bounds retain the normal batch size. */
static List *
scan_batch_limit(PlannerInfo *root)
{
	Query *q = root->parse;

	if (root->limit_tuples > 0 && root->limit_tuples < vexec_batch_rows &&
		q->limitCount && !q->hasAggs && !q->hasWindowFuncs && !q->hasTargetSRFs &&
		!q->setOperations && q->groupClause == NIL && q->groupingSets == NIL &&
		q->sortClause == NIL && q->distinctClause == NIL && !q->havingQual &&
		q->jointree && list_length(q->jointree->fromlist) == 1 &&
		IsA(linitial(q->jointree->fromlist), RangeTblRef))
		return list_make2(makeInteger(0), makeInteger((int) root->limit_tuples));
	return NIL;
}

static Plan *plan_vecscan(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
						  List *tlist, List *clauses, List *custom_plans);

static Plan *plan_vecbitmapscan(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
								List *tlist, List *clauses, List *custom_plans);

static Plan *plan_vecscan_device(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
								 List *tlist, List *clauses, List *custom_plans);

static const CustomPathMethods vecscan_path_methods = {
	.CustomName = VEXEC_SCAN_NAME,
	.PlanCustomPath = plan_vecscan,
};

/* W13: a VecScan whose units the device reads itself */
static const CustomPathMethods vecscan_device_path_methods = {
	.CustomName = VEXEC_SCAN_NAME,
	.PlanCustomPath = plan_vecscan_device,
};

static const CustomPathMethods vecbitmapscan_path_methods = {
	.CustomName = VEXEC_BITMAPSCAN_NAME,
	.PlanCustomPath = plan_vecbitmapscan,
};

/*
 * A VecScan path for a relation, priced by the cost model, parameterized as
 * the row path it stands beside is: by the relation's lateral references.
 * Beside a partial row path -- a parallel sequential scan -- it is a
 * partial path, parallel-aware and of as many workers (V4).
 */
Path *
vexec_scan_path(PlannerInfo *root, RelOptInfo *rel, Path *rowpath, const VexecCost *cost,
				bool row_quals)
{
	CustomPath *cp = makeNode(CustomPath);

	cp->path.pathtype = T_CustomScan;
	cp->path.parent = rel;
	cp->path.pathtarget = rel->reltarget;
	cp->path.param_info = rowpath->param_info;
	cp->path.parallel_aware = rowpath->parallel_aware;
	cp->path.parallel_safe = rel->consider_parallel;
	cp->path.parallel_workers = rowpath->parallel_workers;
	cp->path.rows = rowpath->rows;
	cp->path.disabled_nodes = 0;
	cp->path.startup_cost = cost->startup;
	cp->path.total_cost = cost->total;
	cp->path.pathkeys = NIL;
	cp->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cp->custom_paths = NIL;
	/* Path-only metadata: a lazy qual prevents the batch interface. The
	 * target is checked when a parent costs it, since core may project a
	 * different target onto this path after its scan was built. */
	cp->custom_private = list_make1(makeBoolean(row_quals));
	cp->methods = &vecscan_path_methods;
	return &cp->path;
}

/* Whether a path is a VecScan's, partial or not -- not the device's read of its units (W13). */
bool
vexec_is_scan_path(Path *path)
{
	return IsA(path, CustomPath) && ((CustomPath *) path)->methods == &vecscan_path_methods;
}

/*
 * W13 (§3.27): a VecScan path's twin whose units the device reads itself
 * (exec/vecscan.c), priced by the cost model (paths.c,
 * vexec_scan_device_variant()), handing up `rows` rows -- a bounded sort's
 * rank above cuts them there (sort.c).  A serial scan's is serial; a
 * parallel one's keeps its workers, one participant reading every unit
 * (dev_scan_owner()).  Neither VecAgg's nor a sort's late columns take it
 * for a VecScan of their own (vexec_is_scan_path()).
 */
Path *
vexec_scan_device_path(Path *scan, const VexecCost *cost, double rows)
{
	CustomPath *cp = makeNode(CustomPath);

	Assert(vexec_is_scan_path(scan));
	memcpy(cp, scan, sizeof(CustomPath));
	if (!scan->parallel_aware)
	{
		cp->path.parallel_safe = false;
		cp->path.parallel_workers = 0;
	}
	cp->path.rows = rows;
	cp->path.startup_cost = cost->startup;
	cp->path.total_cost = cost->total;
	cp->custom_private = list_make1(copyObject(linitial(((CustomPath *) scan)->custom_private)));
	cp->methods = &vecscan_device_path_methods;
	return &cp->path;
}

bool
vexec_is_device_scan_path(Path *path)
{
	return IsA(path, CustomPath) && ((CustomPath *) path)->methods == &vecscan_device_path_methods;
}

/*
 * VC13: a serial VecScan whose source answers a plain aggregation's count(*),
 * counts, least and greatest values from its statistics, unit by unit
 * (VEXEC_EST_AGG_EXACT): its units, kept on the path -- whose private list
 * no plan takes -- for VecAgg's price (agg.c).
 */
void
vexec_scan_path_set_answers(Path *path, double units, bool counts_only)
{
	CustomPath *cp = (CustomPath *) path;

	Assert(vexec_is_scan_path(path) && !path->parallel_aware);
	cp->custom_private = list_make3(linitial(cp->custom_private),
									makeFloat(psprintf("%.0f", units)), makeBoolean(counts_only));
}

/* F36 (§3.38): whether the source answers count(*) alone, under the scan's qual */
bool
vexec_scan_path_counts_only(Path *path)
{
	return boolVal(lthird(((CustomPath *) path)->custom_private));
}

bool
vexec_scan_path_answers(Path *path, double *units)
{
	CustomPath *cp = (CustomPath *) path;

	if (!vexec_is_scan_path(path) || path->parallel_aware || list_length(cp->custom_private) < 3)
		return false;
	*units = floatVal(lsecond(cp->custom_private));
	return true;
}

/* Whether a scan must hand its parent rows, as vexec_node_batchable() will
 * require at execution. Other path kinds are not classified here. Quals
 * were compiled for costing once when the scan was built; check the current
 * target, since CUSTOMPATH_SUPPORT_PROJECTION lets core replace it later.
 * Most scan targets are just Vars, which need no compiler invocation. */
bool
vexec_scan_path_row_output(Path *path)
{
	CustomPath *cp;
	ListCell *lc;

	if (path == NULL || !IsA(path, CustomPath))
		return false;
	cp = (CustomPath *) path;
	if (cp->methods != &vecscan_path_methods && cp->methods != &vecscan_device_path_methods &&
		cp->methods != &vecbitmapscan_path_methods)
		return false;
	/* A parameterized scan can acquire additional clauses at plan creation. */
	if (PATH_REQ_OUTER(path) != NULL || boolVal(linitial(cp->custom_private)))
		return true;
	foreach(lc, path->pathtarget->exprs)
	{
		Node *expr = lfirst(lc);
		VexecSteps steps = {0};

		if (IsA(expr, Var) || IsA(expr, Const) || IsA(expr, Param))
			continue;
		vexec_oracle_expr(NULL, expr, &steps);
		if (steps.lazy || steps.refusal)
			return true;
	}
	return false;
}

/* Only plain text column tests with a deterministic collation can move. */
static text *
text_test_constant(Expr *expr, Oid func)
{
	OpExpr	   *op;
	Const	   *c;

	if (!IsA(expr, OpExpr))
		return NULL;
	op = (OpExpr *) expr;
	if (list_length(op->args) != 2 || !IsA(linitial(op->args), Var) ||
		linitial_node(Var, op->args)->vartype != TEXTOID || !IsA(lsecond(op->args), Const) ||
		(OidIsValid(op->opfuncid) ? op->opfuncid : get_opcode(op->opno)) != func ||
		!OidIsValid(vexec_collation_class(op->inputcollid)))
		return NULL;
	c = lsecond_node(Const, op->args);
	return c->constisnull || c->consttype != TEXTOID ? NULL : DatumGetTextPP(c->constvalue);
}

/*
 * plan_steps() loads columns in qual order.  A nonempty test can discard
 * a whole batch before the source fetches the column for a negative
 * substring search.  Only exchange adjacent, equally privileged tests
 * and leave general LIKE patterns (including invalid escapes) in place.
 * Change the scan's private list, never the planner's RestrictInfos.
 */
static void
order_source_tests(PlannerInfo *root, RelOptInfo *rel, List *clauses, List *quals)
{
	for (int i = 1; i < list_length(quals); i++)
	{
		ListCell   *prev = list_nth_cell(quals, i - 1);
		ListCell   *cur = list_nth_cell(quals, i);
		Expr	   *expr = lfirst(prev);
		text	   *pattern = text_test_constant(expr, F_TEXTNLIKE);
		text	   *value;
		int			kind;
		char	   *lit;
		int			len;
		Relation	relation;
		const VexecSourceRoutine *src;
		const char *how;

		if (!pattern || list_nth_node(RestrictInfo, clauses, i - 1)->security_level !=
			list_nth_node(RestrictInfo, clauses, i)->security_level)
			continue;
		value = text_test_constant(lfirst(cur), F_TEXTNE);
		if (!value || VARSIZE_ANY_EXHDR(value) != 0 ||
			!vexec_like_classify(VARDATA_ANY(pattern), VARSIZE_ANY_EXHDR(pattern), &kind, &lit, &len) ||
			kind != VEXEC_LIKE_CONTAINS)
			continue;
		relation = table_open(planner_rt_fetch(rel->relid, root)->relid, NoLock);
		src = vexec_source_for(relation, &how);
		table_close(relation, NoLock);
		if (!src || !VEXEC_SOURCE_HAS(src, next_rest))
			return;
		lfirst(prev) = lfirst(cur);
		lfirst(cur) = expr;
		i++;
	}
}

/* VecScan's plan: a SeqScan's quals and target list on a CustomScan. */
static Plan *
plan_vecscan(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
			 List *tlist, List *clauses, List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);

	(void) custom_plans;
	cscan->scan.plan.targetlist = tlist;
	/* the clauses as a SeqScan's: RestrictInfos stripped, pseudoconstants gated above */
	cscan->scan.plan.qual = extract_actual_clauses(clauses, false);
	if (vexec_enable_source_steps && vexec_is_scan_path(&best_path->path) &&
		list_length(clauses) == list_length(cscan->scan.plan.qual))
		order_source_tests(root, rel, clauses, cscan->scan.plan.qual);
	cscan->scan.scanrelid = rel->relid;
	cscan->flags = best_path->flags;
	cscan->custom_plans = NIL;
	cscan->custom_exprs = NIL;
	cscan->custom_private = scan_batch_limit(root);
	cscan->custom_scan_tlist = NIL;
	cscan->methods = vexec_scan_methods();
	return &cscan->scan.plan;
}

/* W13: VecScan's plan, the device's read of its units */
static Plan *
plan_vecscan_device(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
					List *tlist, List *clauses, List *custom_plans)
{
	Plan	   *plan = plan_vecscan(root, rel, best_path, tlist, clauses, custom_plans);

	vexec_scan_plan_device((CustomScan *) plan);
	return plan;
}

/*
 * A VecBitmapHeapScan path beside a bitmap heap path of the relation (H9):
 * the same bitmap, the same rows, parameterized as it is.  Its one custom
 * path is a copy of the bitmap heap path -- add_path() frees a bitmap heap
 * path it drops, though not the index paths of its bitmap -- which core
 * plans as it plans a BitmapHeapScan, for the builder to take its bitmap
 * and its conditions from.  Its cost is the bitmap heap path's, its rows'
 * work at the vector factors (cost.c).
 */
Path *
vexec_bitmapscan_path(PlannerInfo *root, RelOptInfo *rel, BitmapHeapPath *bp,
					  const VexecSteps *quals, const VexecSteps *target)
{
	CustomPath *cp = makeNode(CustomPath);
	BitmapHeapPath *copy = makeNode(BitmapHeapPath);
	VexecCost	cost;

	memcpy(copy, bp, sizeof(BitmapHeapPath));
	vexec_cost_bitmapscan(root, rel, &bp->path, quals, target, &cost);
	cp->path.pathtype = T_CustomScan;
	cp->path.parent = rel;
	cp->path.pathtarget = rel->reltarget;
	cp->path.param_info = bp->path.param_info;
	cp->path.parallel_aware = false;
	cp->path.parallel_safe = bp->path.parallel_safe;
	cp->path.parallel_workers = 0;
	cp->path.rows = bp->path.rows;
	cp->path.disabled_nodes = bp->path.disabled_nodes;
	cp->path.startup_cost = cost.startup;
	cp->path.total_cost = cost.total;
	cp->path.pathkeys = NIL;
	cp->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cp->custom_paths = list_make1(copy);
	cp->custom_private = list_make1(makeBoolean(quals->lazy != 0));
	cp->methods = &vecbitmapscan_path_methods;
	return &cp->path;
}

/*
 * VecBitmapHeapScan's plan, from the BitmapHeapScan core made of its custom
 * path: the bitmap's tree, its conditions to recheck (custom_exprs) and its
 * filter, as a scan of the relation; the BitmapHeapScan set aside.
 */
static Plan *
plan_vecbitmapscan(PlannerInfo *root, RelOptInfo *rel, CustomPath *best_path,
				   List *tlist, List *clauses, List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);
	BitmapHeapScan *bhs = list_length(custom_plans) == 1 ? linitial(custom_plans) : NULL;

	(void) root;
	(void) clauses;

	/*
	 * Pseudoconstant clauses: core gates the BitmapHeapScan with a Result
	 * of them, as it gates this node above (create_scan_plan()), and the
	 * inner gate is set aside with the BitmapHeapScan.
	 */
	if (bhs != NULL && IsA(bhs, Result) && ((Result *) bhs)->resconstantqual != NULL &&
		((Result *) bhs)->plan.qual == NIL && outerPlan(bhs) != NULL &&
		IsA(outerPlan(bhs), BitmapHeapScan))
		bhs = (BitmapHeapScan *) outerPlan(bhs);
	if (bhs == NULL || !IsA(bhs, BitmapHeapScan))
		elog(ERROR, "vexec: a VecBitmapHeapScan's path planned without its BitmapHeapScan");
	cscan->scan.plan.targetlist = tlist;
	cscan->scan.plan.qual = bhs->scan.plan.qual;
	cscan->scan.plan.lefttree = bhs->scan.plan.lefttree;
	cscan->scan.scanrelid = rel->relid;
	cscan->flags = best_path->flags;
	cscan->custom_plans = NIL;
	cscan->custom_exprs = bhs->bitmapqualorig;
	cscan->custom_private = scan_batch_limit(root);
	cscan->custom_scan_tlist = NIL;
	cscan->methods = vexec_bitmapscan_methods();
	return &cscan->scan.plan;
}

/*
 * A list of quals ORCA's translator built, as PostgreSQL's planner hands
 * them: each conjunct a qual of its own (§3.22's T2).  The translator makes
 * a filter one qual, its whole condition one AND
 * (pg19/orca/translate/CTranslatorDXLToPlStmt.cpp, TranslateDXLScCondToQual),
 * which heap's prefilter, the split of quals between kernels and
 * PostgreSQL's evaluator, and EXPLAIN's counts would each take as one.  The
 * order is the AND's, and a NULL conjunct fails the list as it fails the
 * AND.
 */
List *
vexec_flat_quals(List *quals)
{
	List	   *flat = NIL;
	ListCell   *lc;

	foreach(lc, quals)
	{
		Node	   *qual = lfirst(lc);

		if (is_andclause(qual))
			flat = list_concat(flat, vexec_flat_quals(((BoolExpr *) qual)->args));
		else
			flat = lappend(flat, qual);
	}
	return flat;
}

/*
 * VecBitmapHeapScan in place of a BitmapHeapScan ORCA's translator built:
 * the same bitmap and conditions, its plan node id, costs and parameters
 * kept.
 */
Plan *
vexec_build_bitmapscan_from_bitmapscan(BitmapHeapScan *bhs)
{
	CustomScan *cscan = makeNode(CustomScan);

	cscan->scan = bhs->scan;
	cscan->scan.plan.type = T_CustomScan;
	cscan->scan.plan.qual = vexec_flat_quals(bhs->scan.plan.qual);
	cscan->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cscan->custom_exprs = vexec_flat_quals(bhs->bitmapqualorig);
	cscan->custom_relids = bms_make_singleton(bhs->scan.scanrelid);
	cscan->methods = vexec_bitmapscan_methods();
	return &cscan->scan.plan;
}

/*
 * VecScan in place of a SeqScan ORCA's translator built: the same scan,
 * its plan node id, costs and parameters kept.
 */
Plan *
vexec_build_scan_from_seqscan(SeqScan *seqscan)
{
	CustomScan *cscan = makeNode(CustomScan);

	cscan->scan = seqscan->scan;
	cscan->scan.plan.type = T_CustomScan;
	cscan->scan.plan.qual = vexec_flat_quals(seqscan->scan.plan.qual);
	cscan->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cscan->methods = vexec_scan_methods();
	/*
	 * The relation it scans, as PostgreSQL's planner gives a custom path's
	 * (create_customscan_plan): EXPLAIN names a CustomScan's relations from
	 * these, and gives each the name it gives the SeqScan's -- t1_2 for a
	 * partition's RTE among several aliased t1.
	 */
	cscan->custom_relids = bms_make_singleton(seqscan->scan.scanrelid);
	return &cscan->scan.plan;
}

/*
 * Vec Append in place of an Append ORCA's translator built (§3.22's T6): a
 * VecResult of the same target list, its first child in lefttree and the
 * others in custom_plans, its plan node id, costs and parameters kept.
 */
Plan *
vexec_build_append_from_append(Append *append)
{
	CustomScan *cscan = makeNode(CustomScan);

	cscan->scan.plan = append->plan;
	cscan->scan.plan.type = T_CustomScan;
	cscan->scan.plan.lefttree = linitial(append->appendplans);
	cscan->scan.plan.righttree = NULL;
	cscan->scan.scanrelid = 0;
	cscan->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cscan->custom_plans = list_delete_first(list_copy(append->appendplans));
	cscan->methods = vexec_result_methods();
	return &cscan->scan.plan;
}

/*
 * VecResult in place of a Result ORCA's translator built: the same
 * projection and filter over the same child.
 */
Plan *
vexec_build_result_from_result(Result *result)
{
	CustomScan *cscan = makeNode(CustomScan);

	cscan->scan.plan = result->plan;
	cscan->scan.plan.type = T_CustomScan;
	cscan->scan.plan.qual = vexec_flat_quals(result->plan.qual);
	cscan->scan.scanrelid = 0;
	cscan->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	cscan->methods = vexec_result_methods();
	return &cscan->scan.plan;
}
