/* SPDX-License-Identifier: Apache-2.0 */
/* A bounded, packed bounding-box tree for inner joins. The kernel pack
 * supplies conservative boxes; the original SQL predicate decides matches. */
#include "postgres.h"

#include <math.h>

#include "catalog/pg_class.h"
#include "catalog/pg_proc.h"
#include "commands/explain_state.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "optimizer/cost.h"
#include "optimizer/clauses.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/restrictinfo.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/tlist.h"
#include "storage/buffile.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"

#include "vexec.h"
#include "vexec_kernels.h"
#include "exec/exec.h"
#include "expr/kernel.h"
#include "plan/plan.h"

#define LEAF_ROWS 8

typedef struct SpatialRow
{
	VexecBox2D	box;
	MinimalTuple tuple;
	pgoff_t		offset;
	int			fileno;
	uint32		len;
} SpatialRow;

typedef struct SpatialState
{
	CustomScanState css;
	VexecJoinBoxReader reader;
	bool		strict;
	AttrNumber	probe_key,
				build_key;
	TupleTableSlot *probe,
			   *build;
	MemoryContext tuples;
	BufFile	   *spill;
	uint64		spilled_rows;
	SpatialRow *rows;
	VexecBox2D *tree;
	int		   *hits;
	int			capacity,
				nrows,
				leaves;
	int			next_hit,
				nhits;
	uint64		blocks_built,
				exact_tests;
	bool		block_ready,
				probed,
				build_done;
} SpatialState;

static VexecJoinBoxReader
box_reader(FuncExpr *predicate, OpExpr *guard)
{
	VexecDeclared bound;
	Var		   *a = linitial_node(Var, predicate->args);
	Var		   *b = lsecond_node(Var, predicate->args);

	if (!func_strict(predicate->funcid) ||
		func_volatile(predicate->funcid) != PROVOLATILE_IMMUTABLE ||
		!vexec_declared_find(predicate->funcid, &bound) ||
		bound.pack->minor < 3 ||
		bound.pack->size < offsetof(VexecKernelPack, join_boxes) + sizeof(bound.pack->join_boxes) ||
		!bound.pack->join_boxes)
		return NULL;
	if (guard)
	{
		VexecDeclared op;

		if (bound.pack->minor < 4 || !VEXEC_KERNEL_PACK_HAS(bound.pack, guarded_join_boxes) ||
			!bound.pack->guarded_join_boxes ||
			!vexec_declared_find(get_opcode(guard->opno), &op) || op.pack != bound.pack)
			return NULL;
		return bound.pack->guarded_join_boxes(bound.decl, op.decl);
	}
	return bound.pack->join_boxes(bound.decl, a->vartypmod, b->vartypmod);
}

static Plan *
spatial_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *target,
			 List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	ListCell   *lc;
	List	   *keys = path->custom_private;

	foreach(lc, children)
	{
		Plan	   *child = lfirst(lc);
		TargetEntry *key = tlist_member(list_nth(keys, foreach_current_index(lc)), child->targetlist);
		ListCell   *tc;

		if (!key)
			elog(ERROR, "spatial join key missing from input");
		scan->custom_private = lappend_int(scan->custom_private, key->resno);
		foreach(tc, child->targetlist)
		{
			TargetEntry *tle = lfirst_node(TargetEntry, tc);

			scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
											  makeTargetEntry(copyObject(tle->expr), list_length(scan->custom_scan_tlist) + 1,
															  NULL, false));
		}
	}
	scan->scan.plan.targetlist = target;
	/* Keep the inexpensive overlap guard first, as in the native plan.
	 * Only pairs for which the guard is true reach the exact predicate. */
	scan->scan.plan.qual = list_length(keys) == 4 ?
		list_make2(lfourth(keys), lthird(keys)) : list_make1(lthird(keys));
	scan->scan.plan.lefttree = linitial(children);
	scan->scan.plan.righttree = lsecond(children);
	scan->methods = vexec_spatial_methods();
	scan->flags = path->flags;
	return &scan->scan.plan;
}

static const CustomPathMethods spatial_path = {
	.CustomName = "SpatialBoxJoin",.PlanCustomPath = spatial_plan
};

/* Half the budget holds the box index and hit array. A payload that
 * exceeds the remaining budget is fetched by file position on a hit. */
static int
block_capacity(void)
{
	return Min(65536, (int64) work_mem * 512 /
			   (sizeof(SpatialRow) + sizeof(VexecBox2D) + sizeof(int)));
}

static bool
plain_input(PlannerInfo *root, RelOptInfo *rel)
{
	RangeTblEntry *rte;
	ListCell   *lc;

	if (rel->reloptkind != RELOPT_BASEREL ||
		!rel->cheapest_total_path || rel->cheapest_total_path->param_info)
		return false;
	rte = root->simple_rte_array[rel->relid];
	if (!rte || rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_RELATION ||
		rte->tablesample || rte->securityQuals)
		return false;
	/* A new block can rescan the probe. Never repeat volatile quals or
	 * subplans, or move a security-barrier restriction. The child path
	 * evaluates its own filters, including index quals. */
	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *ri = lfirst_node(RestrictInfo, lc);

		if (ri->security_level || contain_volatile_functions((Node *) ri->clause) ||
			contain_subplans((Node *) ri->clause))
			return false;
	}
	foreach(lc, rel->cheapest_total_path->pathtarget->exprs)
		if (!IsA(lfirst(lc), Var))
		return false;
	return true;
}

/* A parameterized index using this predicate's lossy support condition
 * tests the same box pairs. Price its exact rechecks identically whichever
 * input our tree packs. The join output estimate is not the estimate used
 * by cost_index() for those calls. */
static double
index_candidates(RelOptInfo *indexed, RelOptInfo *other, RestrictInfo *qual)
{
	ListCell   *lc;

	foreach(lc, indexed->pathlist)
	{
		IndexPath  *ip = lfirst(lc);
		IndexClause *ic;

		if (!IsA(ip, IndexPath) || !bms_equal(PATH_REQ_OUTER(&ip->path), other->relids) ||
			list_length(ip->indexclauses) != 1 || ip->indexinfo->indpred != NIL)
			continue;
		ic = linitial_node(IndexClause, ip->indexclauses);
		if (ic->rinfo == qual && ic->lossy)
			return other->rows * clamp_row_est(indexed->tuples * ip->indexselectivity);
	}
	return -1;
}

void
vexec_consider_spatial(PlannerInfo *root, RelOptInfo *join, RelOptInfo *outer,
					   RelOptInfo *inner, JoinType type, JoinPathExtraData *extra, VexecPlanState *ps)
{
	RestrictInfo *ri;
	FuncExpr   *predicate;
	OpExpr	   *guard = NULL;
	Var		   *a,
			   *b;
	Path	   *probe,
			   *build;
	CustomPath *path;
	QualCost	test;
	double		spill_pages;
	double		blocks,
				levels,
				candidates;

	if ((ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE) ||
		type != JOIN_INNER || IS_GROUPED_REL(join) || join->lateral_relids ||
		root->parse->hasRowSecurity || extra->restrictlist == NIL ||
		list_length(extra->restrictlist) > 2)
		return;
	ri = linitial_node(RestrictInfo, extra->restrictlist);
	if (list_length(extra->restrictlist) == 2)
	{
		RestrictInfo *other = lsecond_node(RestrictInfo, extra->restrictlist);
		RestrictInfo *box = IsA(ri->clause, OpExpr) ? ri : other;

		ri = box == ri ? other : ri;
		if (box->pseudoconstant || box->security_level || !IsA(box->clause, OpExpr))
			return;
		guard = (OpExpr *) box->clause;
	}
	if (ri->pseudoconstant || ri->security_level || !IsA(ri->clause, FuncExpr))
		return;
	predicate = (FuncExpr *) ri->clause;
	if (list_length(predicate->args) != 2 || !IsA(linitial(predicate->args), Var) ||
		!IsA(lsecond(predicate->args), Var) || !plain_input(root, outer) ||
		!plain_input(root, inner))
		return;
	a = linitial(predicate->args);
	b = lsecond(predicate->args);
	if (guard && (list_length(guard->args) != 2 ||
		!((equal(linitial(guard->args), a) && equal(lsecond(guard->args), b)) ||
		  (equal(linitial(guard->args), b) && equal(lsecond(guard->args), a)))))
		return;
	if (guard)
	{
		QualCost box_cost, exact_cost;

		/* With unconstrained SRIDs a disjoint pair could still raise in
		 * the exact predicate. Only prune when PostgreSQL's qual order
		 * tests the certified box operator first. Decline ties. */
		cost_qual_eval_node(&box_cost, (Node *) guard, root);
		cost_qual_eval_node(&exact_cost, (Node *) predicate, root);
		if (box_cost.per_tuple >= exact_cost.per_tuple)
			return;
	}
	if (a->varno == inner->relid)
	{
		Var		   *tmp = a;

		a = b;
		b = tmp;
	}
	probe = outer->cheapest_total_path;
	build = inner->cheapest_total_path;
	if (a->varno != outer->relid || b->varno != inner->relid ||
		a->varattno <= 0 || b->varattno <= 0 ||
		!list_member(probe->pathtarget->exprs, a) || !list_member(build->pathtarget->exprs, b) ||
		(ps->mode == VEXEC_MODE_AUTO && Max(probe->rows, build->rows) < vexec_min_rows) ||
		!box_reader(predicate, guard))
		return;

	blocks = Max(1, ceil(build->rows / block_capacity()));
	levels = log2(Max(2.0, build->rows / blocks));
	cost_qual_eval(&test, extra->restrictlist, root);
	candidates = index_candidates(inner, outer, ri);
	if (candidates < 0)
		candidates = index_candidates(outer, inner, ri);
	if (candidates < 0)
		candidates = Max(join->rows, Min(probe->rows, build->rows));
	/* Charge a sequential write and random reads for spilled payload.
	 * Repeated reads beyond effective_cache_size may miss again. */
	spill_pages = Max(0.0, build->rows * (build->pathtarget->width + SizeofMinimalTupleHeader + 16) -
					  blocks * (double) work_mem * 512) / BLCKSZ;
	path = makeNode(CustomPath);
	path->path.pathtype = T_CustomScan;
	path->path.parent = join;
	path->path.pathtarget = join->reltarget;
	path->path.rows = join->rows;
	path->path.disabled_nodes = probe->disabled_nodes + build->disabled_nodes;
	path->path.startup_cost = build->total_cost / blocks + probe->startup_cost +
		cpu_operator_cost * (build->rows / blocks) * levels + test.startup;
	path->path.total_cost = build->total_cost + blocks * probe->total_cost + test.startup +
		cpu_operator_cost * levels * (build->rows + blocks * probe->rows) +
		candidates * (cpu_tuple_cost + test.per_tuple);
	path->path.total_cost += seq_page_cost * spill_pages + random_page_cost *
		(Min(spill_pages, candidates) + Max(0.0, candidates - spill_pages) *
		 Max(0.0, 1.0 - effective_cache_size / Max(1.0, spill_pages)));
	path->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	path->methods = &spatial_path;
	path->custom_paths = list_make2(probe, build);
	path->custom_private = list_make3(a, b, predicate);
	if (guard)
		path->custom_private = lappend(path->custom_private, guard);
	add_path(join, &path->path);
	ps->joins_built = true;
}

static bool
overlaps(const VexecBox2D *a, const VexecBox2D *b)
{
	return a->xmin <= b->xmax && b->xmin <= a->xmax &&
		a->ymin <= b->ymax && b->ymin <= a->ymax;
}

static VexecBox2D
box_union(VexecBox2D a, VexecBox2D b)
{
	VexecBox2D merged = {Min(a.xmin, b.xmin), Max(a.xmax, b.xmax),
						 Min(a.ymin, b.ymin), Max(a.ymax, b.ymax)};

	return merged;
}

/* False means the strict predicate cannot match a NULL. Unknown boxes visit
 * all candidates, including when a cached plan loses its pack binding. */
static bool
slot_box(SpatialState *s, TupleTableSlot *slot, AttrNumber key, VexecBox2D *box)
{
	bool		isnull;
	Datum		value = slot_getattr(slot, key, &isnull);

	if (isnull && s->strict)
		return false;
	if (isnull || !s->reader || !s->reader(value, box))
		*box = (VexecBox2D) {-INFINITY, INFINITY, -INFINITY, INFINITY};
	return box->xmin <= box->xmax && box->ymin <= box->ymax;
}

static int
order_x(const void *a, const void *b)
{
	double		x = ((const SpatialRow *) a)->box.xmin;
	double		y = ((const SpatialRow *) b)->box.xmin;

	return x < y ? -1 : x > y;
}

static int
order_y(const void *a, const void *b)
{
	double		x = ((const SpatialRow *) a)->box.ymin;
	double		y = ((const SpatialRow *) b)->box.ymin;

	return x < y ? -1 : x > y;
}

/* Sort-tile-recursive packing: x slices, then contiguous leaves in y order. */
static void
pack_tree(SpatialState *s)
{
	int			nleaf = (s->nrows + LEAF_ROWS - 1) / LEAF_ROWS;
	int			slice = LEAF_ROWS * (int) ceil(sqrt((double) nleaf));

	qsort(s->rows, s->nrows, sizeof(SpatialRow), order_x);
	for (int i = 0; i < s->nrows; i += slice)
		qsort(s->rows + i, Min(slice, s->nrows - i), sizeof(SpatialRow), order_y);
	s->leaves = 1;
	while (s->leaves < nleaf)
		s->leaves *= 2;
	for (int i = 0; i < s->leaves; i++)
	{
		VexecBox2D	box = {INFINITY, -INFINITY, INFINITY, -INFINITY};

		for (int j = i * LEAF_ROWS; j < Min(s->nrows, (i + 1) * LEAF_ROWS); j++)
			box = box_union(box, s->rows[j].box);
		s->tree[s->leaves + i] = box;
	}
	for (int i = s->leaves - 1; i > 0; i--)
		s->tree[i] = box_union(s->tree[2 * i], s->tree[2 * i + 1]);
}

static void
search_tree(SpatialState *s, int node, const VexecBox2D *box)
{
	if (!overlaps(&s->tree[node], box))
		return;
	if (node < s->leaves)
	{
		search_tree(s, 2 * node, box);
		search_tree(s, 2 * node + 1, box);
	}
	else
	{
		int			first = (node - s->leaves) * LEAF_ROWS;

		for (int i = first; i < Min(first + LEAF_ROWS, s->nrows); i++)
			if (overlaps(&s->rows[i].box, box))
				s->hits[s->nhits++] = i;
	}
}

static bool
load_block(SpatialState *s)
{
	ExprContext *ec = s->css.ss.ps.ps_ExprContext;
	int64		budget = (int64) work_mem * 1024 -
		s->capacity * (sizeof(SpatialRow) + sizeof(int) + sizeof(VexecBox2D));
	int64		bytes = 0;

	ExecClearTuple(s->build);
	if (s->spill)
	{
		BufFileClose(s->spill);
		s->spill = NULL;
	}
	MemoryContextReset(s->tuples);
	s->nrows = 0;
	while (!s->build_done && s->nrows < s->capacity)
	{
		TupleTableSlot *slot = ExecProcNode(innerPlanState(&s->css));
		SpatialRow *row = &s->rows[s->nrows];
		MemoryContext old;
		bool		matchable;

		CHECK_FOR_INTERRUPTS();
		if (TupIsNull(slot))
		{
			s->build_done = true;
			break;
		}
		ResetExprContext(ec);
		old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
		matchable = slot_box(s, slot, s->build_key, &row->box);
		MemoryContextSwitchTo(old);
		if (!matchable)
			continue;
		old = MemoryContextSwitchTo(s->tuples);
		row->tuple = ExecCopySlotMinimalTuple(slot);
		row->len = row->tuple->t_len;
		if (bytes + MAXALIGN(row->len) + 16 <= budget)
			bytes += MAXALIGN(row->len) + 16;
		else
		{
			if (!s->spill)
				s->spill = BufFileCreateTemp(false);
			BufFileTell(s->spill, &row->fileno, &row->offset);
			BufFileWrite(s->spill, row->tuple, row->len);
			pfree(row->tuple);
			row->tuple = NULL;
			s->spilled_rows++;
		}
		MemoryContextSwitchTo(old);
		s->nrows++;
	}
	if (!s->nrows)
		return false;
	pack_tree(s);
	s->blocks_built++;
	if (s->probed)
		ExecReScan(outerPlanState(&s->css));
	s->probed = true;
	s->block_ready = true;
	return true;
}

static void
spatial_begin(CustomScanState *css, EState *estate, int flags)
{
	SpatialState *s = (SpatialState *) css;
	CustomScan *scan = (CustomScan *) css->ss.ps.plan;
	FuncExpr   *f = castNode(FuncExpr, llast(scan->scan.plan.qual));
	OpExpr	   *guard = list_length(scan->scan.plan.qual) == 2 ?
		linitial_node(OpExpr, scan->scan.plan.qual) : NULL;
	int			max_leaves = 1;

	outerPlanState(css) = ExecInitNode(outerPlan(scan), estate, flags | EXEC_FLAG_REWIND);
	innerPlanState(css) = ExecInitNode(innerPlan(scan), estate, flags);
	s->reader = box_reader(f, guard);
	s->strict = func_strict(f->funcid);
	s->probe_key = linitial_int(scan->custom_private);
	s->build_key = lsecond_int(scan->custom_private);
	s->build = ExecInitExtraTupleSlot(estate, ExecGetResultType(innerPlanState(css)), &TTSOpsMinimalTuple);
	s->capacity = block_capacity();
	while (max_leaves * LEAF_ROWS < s->capacity)
		max_leaves *= 2;
	s->tree = palloc(sizeof(VexecBox2D) * 2 * max_leaves);
	s->rows = palloc(sizeof(SpatialRow) * s->capacity);
	s->hits = palloc(sizeof(int) * s->capacity);
	s->tuples = AllocSetContextCreate(CurrentMemoryContext, "spatial join tuples", ALLOCSET_DEFAULT_SIZES);
}

static TupleTableSlot *
spatial_exec(CustomScanState *css)
{
	SpatialState *s = (SpatialState *) css;
	TupleTableSlot *scan = css->ss.ss_ScanTupleSlot;
	ExprContext *ec = css->ss.ps.ps_ExprContext;

	for (;;)
	{
		VexecBox2D	box;
		MemoryContext old;
		bool		matchable;

		CHECK_FOR_INTERRUPTS();
		ResetExprContext(ec);
		if (s->next_hit < s->nhits)
		{
			int			nprobe = s->probe->tts_tupleDescriptor->natts;
			int			hit = s->hits[s->next_hit++];

			SpatialRow *row = &s->rows[hit];

			if (row->tuple)
				ExecStoreMinimalTuple(row->tuple, s->build, false);
			else
			{
				MinimalTuple tuple;

				if (BufFileSeek(s->spill, row->fileno, row->offset, SEEK_SET) != 0)
					ereport(ERROR, (errcode_for_file_access(),
									errmsg("could not seek in spatial join temporary file")));
				tuple = MemoryContextAlloc(s->build->tts_mcxt, row->len);
				BufFileReadExact(s->spill, tuple, row->len);
				ExecStoreMinimalTuple(tuple, s->build, true);
			}
			slot_getallattrs(s->probe);
			slot_getallattrs(s->build);
			ExecClearTuple(scan);
			for (int i = 0; i < scan->tts_tupleDescriptor->natts; i++)
			{
				TupleTableSlot *src = i < nprobe ? s->probe : s->build;
				int			k = i < nprobe ? i : i - nprobe;

				scan->tts_values[i] = src->tts_values[k];
				scan->tts_isnull[i] = src->tts_isnull[k];
			}
			ExecStoreVirtualTuple(scan);
			ec->ecxt_scantuple = scan;
			s->exact_tests++;
			if (ExecQual(css->ss.ps.qual, ec))
				return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) : scan;
			continue;
		}
		if (!s->block_ready && !load_block(s))
			return NULL;
		s->probe = ExecProcNode(outerPlanState(css));
		if (TupIsNull(s->probe))
		{
			s->block_ready = false;
			continue;
		}
		s->next_hit = s->nhits = 0;
		old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
		matchable = slot_box(s, s->probe, s->probe_key, &box);
		MemoryContextSwitchTo(old);
		if (matchable)
			search_tree(s, 1, &box);
	}
}

static void
spatial_rescan(CustomScanState *css)
{
	SpatialState *s = (SpatialState *) css;

	s->block_ready = s->probed = s->build_done = false;
	s->next_hit = s->nhits = 0;
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
	if (!innerPlanState(css)->chgParam)
		ExecReScan(innerPlanState(css));
}

static void
spatial_end(CustomScanState *css)
{
	SpatialState *s = (SpatialState *) css;

	ExecClearTuple(s->build);
	if (s->spill)
		BufFileClose(s->spill);
	MemoryContextDelete(s->tuples);
	ExecEndNode(outerPlanState(css));
	ExecEndNode(innerPlanState(css));
}

static void
spatial_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	SpatialState *s = (SpatialState *) css;

	if (es->analyze)
	{
		ExplainPropertyUInteger("Build Blocks", NULL, s->blocks_built, es);
		ExplainPropertyUInteger("Spilled Rows", NULL, s->spilled_rows, es);
		ExplainPropertyUInteger("Exact Predicate Tests", NULL, s->exact_tests, es);
	}
}

static const CustomExecMethods spatial_exec_methods = {
	.CustomName = "SpatialBoxJoin",
	.BeginCustomScan = spatial_begin,
	.ExecCustomScan = spatial_exec,
	.ReScanCustomScan = spatial_rescan,
	.EndCustomScan = spatial_end,
	.ExplainCustomScan = spatial_explain
};

static Node *
spatial_create(CustomScan *scan)
{
	SpatialState *s = palloc0(sizeof(*s));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &spatial_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_spatial_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "SpatialBoxJoin",.CreateCustomScanState = spatial_create
	};

	return &methods;
}
