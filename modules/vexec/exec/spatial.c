/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Block-local box indexes for spatial joins. The kernel pack
 * supplies conservative boxes; the original SQL predicate decides matches. */
#include "postgres.h"

#include <math.h>

#include "access/detoast.h"
#include "access/genam.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "common/pg_prng.h"
#include "port/pg_bitutils.h"
#include "commands/defrem.h"
#include "commands/explain_state.h"
#include "commands/explain_format.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "optimizer/cost.h"
#include "optimizer/planmain.h"
#include "optimizer/planner.h"
#include "optimizer/prep.h"
#include "utils/fmgroids.h"
#include "optimizer/clauses.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/restrictinfo.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/tlist.h"
#include "storage/buffile.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"
#include "varatt.h"

#include "vexec.h"
#include "vexec_kernels.h"
#include "vexec_geo_bounds.h"
#include "pg_otel_probe_api.h"
#include "exec/exec.h"
#include "exec/spatial.h"
#include "expr/kernel.h"
#include "plan/plan.h"
#include "source/source.h"

#define PREPARE_AFTER_VISITS 2
#define MIN_PROBE_HITS 4
/* Give up on join-only prefilters if no initial sample resolves a pair. */
#define MAX_UNDECIDED 32

typedef struct SpatialPartition
{
	VexecBox2D bounds;
	BufFile *build;
	BufFile *probe;
} SpatialPartition;

typedef struct SpatialState
{
	CustomScanState css;
	VexecJoinBoxReader reader;
	double		probe_radius;
	VexecDeclared binding;
	int			build_arg;
	int32		probe_typmod;
	uint64		prepared_tests;
	uint64		prepared_rows, prepared_bytes;
	Size		prepare_budget;
	JoinType	jointype;
	bool		strict, emitting;
	int			next_unmatched, remaining;
	AttrNumber	probe_key,
				build_key;
	TupleTableSlot *probe,
			   *build,
			   *keys;
	int			build_key_index;
	MemoryContext tuples;
	BufFile	   *spill;
	uint64		spilled_rows;
	uint64		spill_key_tests, spill_reads;
	bool		can_partition;
	SpatialPartition *parts;
	int			nparts, part;
	TupleTableSlot *disk_probe;
	uint64		partition_count, routed_probes;
	SpatialRow *rows;
	VexecBox2D *tree;
	int			hits[HIT_BATCH];
	int			walk_node, leaf_offset;
	VexecBox2D	probe_box;
	VexecSourceSpatial *filter;
	uint64		candidate_batches, candidates, tuples_formed;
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
	VexecPrepareSpatialKey prepare_build;
	int			undecided;
	VexecPrepareSpatialKey prepare_probe;
	MemoryContext probe_context;
	VexecPreparedPredicate probe_test;
	void	   *probe_state;
	uint64		prepared_probes;
#ifdef VEXEC_SPATIAL_GRID
	SpatialGrid grid;
	uint64		grid_blocks;
#endif
	bool		cache_probe;
	struct varlena *detoasted_probe;
	Size		probe_charge;
	uint64		cached_probes;
} SpatialState;

/* Only the built-in inclusive float8 operators. Leave the OpExpr in the
 * plan so permissions, argument order and the exact comparison are intact. */
static FuncExpr *
distance_call(OpExpr *op, Const **limit)
{
	Node *call, *bound;

	if (op->opno >= FirstNormalObjectId || list_length(op->args) != 2)
		return NULL;
	call = linitial(op->args);
	bound = lsecond(op->args);
	if (IsA(call, Const) && IsA(bound, FuncExpr) && get_opcode(op->opno) == F_FLOAT8GE)
	{
		call = lsecond(op->args);
		bound = linitial(op->args);
	}
	else if (!IsA(call, FuncExpr) || !IsA(bound, Const) || get_opcode(op->opno) != F_FLOAT8LE)
		return NULL;
	if (list_length(((FuncExpr *) call)->args) != 2 || ((FuncExpr *) call)->funcresulttype != FLOAT8OID)
		return NULL;
	*limit = (Const *) bound;
	return (FuncExpr *) call;
}

static VexecJoinBoxReader
radius_reader(FuncExpr *predicate, Const *limit, double *probe_radius,
			  const VexecKernelPack **binding)
{
	Var *a = linitial_node(Var, predicate->args);
	Var *b = lsecond_node(Var, predicate->args);
	Const *c = limit ? limit : lthird(predicate->args);
	const VexecKernelPack *pack;
	const VexecRadiusJoin *join;
	VexecJoinBoxReader reader;
	double radius;

	if (!IsA(c, Const) || c->consttype != FLOAT8OID || c->constisnull ||
		!func_strict(predicate->funcid) || func_volatile(predicate->funcid) != PROVOLATILE_IMMUTABLE)
		return NULL;
	radius = DatumGetFloat8(c->constvalue);
	if (!isfinite(radius) || radius < 0)
		return NULL;
	pack = vexec_radius_pack_find(predicate->funcid, limit != NULL);
	if (!pack)
		return NULL;
	join = limit ? pack->distance_join : pack->radius_join;
	reader = join->boxes(a->vartypmod, b->vartypmod, radius);
	if (reader && probe_radius)
		*probe_radius = nextafter(radius, INFINITY);
	if (binding)
		*binding = pack;
	return reader;
}

static VexecJoinBoxReader
box_reader(FuncExpr *predicate, OpExpr *guard)
{
	VexecDeclared bound;
	Var		   *a = linitial_node(Var, predicate->args);
	Var		   *b = lsecond_node(Var, predicate->args);

	if (!func_strict(predicate->funcid) || func_volatile(predicate->funcid) != PROVOLATILE_IMMUTABLE)
		return NULL;
	if (!vexec_declared_find(predicate->funcid, &bound) ||
		bound.pack->minor < 3 ||
		bound.pack->size < offsetof(VexecKernelPack, join_boxes) + sizeof(bound.pack->join_boxes) ||
		!bound.pack->join_boxes)
		return NULL;
	if (guard)
	{
		VexecDeclared op;
		VexecJoinBoxReader reader;

		if (bound.pack->minor < 4 || !VEXEC_KERNEL_PACK_HAS(bound.pack, guarded_join_boxes) ||
			!bound.pack->guarded_join_boxes ||
			!vexec_declared_find(get_opcode(guard->opno), &op) || op.pack != bound.pack)
			return NULL;
		reader = bound.pack->guarded_join_boxes(bound.decl, op.decl);

		if (reader || op.decl->kind != VEXEC_DECL_NEVER_RAISES ||
			func_volatile(get_opcode(guard->opno)) != PROVOLATILE_IMMUTABLE)
			return reader;
		/* A typed predicate can independently prove a pair cannot match.
		 * The skipped guard must also be safe to omit on that pair. */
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
	scan->custom_private = lappend_int(scan->custom_private, intVal(list_nth(keys, 4)));
	scan->custom_private = lappend_int(scan->custom_private, intVal(llast(keys)));
	scan->scan.plan.qual = lfourth(keys) ?
		list_make2(lfourth(keys), lthird(keys)) : list_make1(lthird(keys));
	if (intVal(list_nth(keys, 4)) == JOIN_LEFT)
		vexec_spatial_join_columns(rel, scan);
	scan->scan.plan.lefttree = linitial(children);
	scan->scan.plan.righttree = lsecond(children);
	scan->methods = vexec_spatial_methods();
	scan->flags = path->flags;
	return &scan->scan.plan;
}

static const CustomPathMethods spatial_path = {
	.CustomName = "SpatialBoxJoin",.PlanCustomPath = spatial_plan
};

/* Half the budget holds the rows and box index. A payload that
 * exceeds the remaining budget is fetched by file position on a hit. */
static int
block_capacity(void)
{
	return Min(65536, (int64) work_mem * 512 /
			   (sizeof(SpatialRow) + sizeof(VexecBox2D)));
}

/* A wide polygon that spills may be read on every matching point.
 * For wide LEFT builds target 40% of work_mem for tuples, leaving room
 * for prepared edges and the tree. Keep small blocks unchanged. Width
 * is an estimate only. load_block still enforces the actual budget. */
static int
join_capacity(JoinType type, int width)
{
	int capacity = block_capacity();

	if (type == JOIN_LEFT && width > 1024)
		capacity = Min(capacity, Max(256, (int64) work_mem * 1024 * 2 / (5 * (int64) width)));
	return capacity;
}

/* Each partition can own two buffered temporary files. Leave most of
 * work_mem available for the block index, tuples and recheck state. */
static int
partition_limit(void)
{
	return Min(32, Max(2, (int64) work_mem * 1024 / (8 * BLCKSZ)));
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

/* An inner box join over plain inputs can itself supply a point column.
 * Keep its row multiplicity and projection. Do not fold a self-join on a
 * trip ID, which would require proof that the ID is unique and non-null. */
static bool
spatial_probe_input(RelOptInfo *rel)
{
	Path	   *path = rel->cheapest_total_path;
	CustomPath *child;
	ListCell   *lc;

	if (rel->reloptkind != RELOPT_JOINREL || !path || path->param_info || !IsA(path, CustomPath))
		return false;
	child = (CustomPath *) path;
	if (child->methods != &spatial_path || intVal(list_nth(child->custom_private, 4)) != JOIN_INNER)
		return false;
	foreach(lc, path->pathtarget->exprs)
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

/* Both index orientations and both box trees recheck the same pairs.
 * A different per-probe estimate must not make scanning extra blocks and
 * spilling their polygons look cheaper than filtering the same build. */
static double
box_candidates(RelOptInfo *a, RelOptInfo *b, RelOptInfo *join, RestrictInfo *qual)
{
	double ab = index_candidates(a, b, qual);
	double ba = index_candidates(b, a, qual);

	if (ab < 0 && ba < 0)
		return Max(join->rows, Min(a->rows, b->rows));
	return Max(ab, ba);
}

/* Filter the polygon input of a nested loop or box join. A statistics
 * estimate chooses the path. Only the executor's probe scan
 * supplies the box used for pruning. */
static Plan *
extent_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *target,
			List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	List *keys = path->custom_private;
	List *positions = NIL;
	ListCell *lc;

	foreach(lc, children)
	{
		Plan *child = lfirst(lc);
		TargetEntry *key = tlist_member(list_nth(keys, foreach_current_index(lc)), child->targetlist);

		if (!key)
			elog(ERROR, "extent key missing from spatial input");
		positions = lappend_int(positions, key->resno);
	}
	/* The probe input contributes no output columns. */
	scan->custom_private = list_make3(positions, lthird(keys), lfourth(keys));
	if (list_length(keys) == 5)
	{
		List *attrs = NIL;

		foreach(lc, ((Plan *) linitial(children))->targetlist)
		{
			Var *v = castNode(Var, lfirst_node(TargetEntry, lc)->expr);

			attrs = lappend_int(attrs, v->varattno);
		}
		scan->custom_private = lappend(scan->custom_private, llast(keys));
		scan->custom_private = lappend(scan->custom_private, attrs);
	}
	scan->custom_scan_tlist = copyObject(((Plan *) linitial(children))->targetlist);
	scan->scan.plan.targetlist = target;
	scan->scan.plan.lefttree = linitial(children);
	scan->scan.plan.righttree = lsecond(children);
	scan->methods = vexec_extent_methods();
	scan->flags = path->flags;
	return &scan->scan.plan;
}

static const CustomPathMethods extent_path = {
	.CustomName = "SpatialExtentFilter", .PlanCustomPath = extent_plan
};

/* Price a real index scan on the sample box, then retain only the index
 * metadata. At execution its single search key comes from the MVCC scan. */
static void
extent_index_path(PlannerInfo *root, CustomPath *filtered, RelOptInfo *polygons,
				  Var *polygon, Expr *restriction, const VexecKernelPack *pack)
{
	ListCell *lc;
	Path *seq = linitial(filtered->custom_paths);
	Cost scan_cost = seq->total_cost + cpu_operator_cost * seq->rows;
	OpExpr *op = castNode(OpExpr, restriction);
	List *chosen = NIL;

	if (root->simple_rte_array[polygons->relid]->inh ||
		pack->minor < 6 || !VEXEC_KERNEL_PACK_HAS(pack, extent_envelope) ||
		!pack->extent_envelope || !OidIsValid(pack->extent_envelope(polygon->vartype)))
		return;
	foreach(lc, seq->pathtarget->exprs)
	{
		Var *v = lfirst(lc);

		if (!IsA(v, Var) || v->varno != polygons->relid || v->varattno <= 0)
			return;
	}
	foreach(lc, polygons->indexlist)
	{
		IndexOptInfo *idx = lfirst(lc);
		IndexClause *ic;
		IndexPath *ip;
		int strategy;
		Cost cost;

		/* GiST and SP-GiST both support a tuple scan. Require the exact
		 * pack-certified overlap operator in this key's own opfamily. */
		if ((idx->relam != GIST_AM_OID && idx->relam != SPGIST_AM_OID) ||
			!idx->amhasgettuple || idx->indpred ||
			idx->indexkeys[0] != polygon->varattno || idx->indexcollations[0] != op->inputcollid)
			continue;
		strategy = get_op_opfamily_strategy(op->opno, idx->opfamily[0]);
		if (!strategy)
			continue;
		ic = makeNode(IndexClause);
		ic->rinfo = make_simple_restrictinfo(root, restriction);
		ic->indexquals = list_make1(ic->rinfo);
		ip = create_index_path(root, idx, list_make1(ic), NIL, NIL, NIL,
							   ForwardScanDirection, false, NULL, 1.0, false);
		cost = ip->path.total_cost + cpu_operator_cost * filtered->path.rows;
		if (ip->path.disabled_nodes > seq->disabled_nodes || cost >= scan_cost)
			continue;
		filtered->path.total_cost += cost - scan_cost;
		filtered->path.pathkeys = NIL;
		scan_cost = cost;
		chosen = list_make4_oid(root->simple_rte_array[polygons->relid]->relid,
								idx->indexoid, get_opcode(op->opno), strategy);
	}
	if (chosen)
		filtered->custom_private = lappend(filtered->custom_private, chosen);
}

/* The parameterized index selectivity averages over all polygons. Runtime
 * extent pruning concentrates the same candidate pairs in fewer probes.
 * Keep the parent's IndexPath intact: other joins still see its own cost. */
static IndexPath *
extent_probe_cost(PlannerInfo *root, RelOptInfo *join, IndexPath *ip,
				  RelOptInfo *points, RelOptInfo *polygons, double probes,
				  RestrictInfo *qual)
{
	Bitmapset *attrs = NULL;
	Cost fetch;
	double average, pairs, per_probe;
	QualCost exact;
	IndexPath *priced;

	pull_varattnos((Node *) points->reltarget->exprs, points->relid, &attrs);
	pull_varattnos((Node *) qual->clause, points->relid, &attrs);
	fetch = vexec_index_fetch_cost(root, points, attrs);
	if (fetch <= 0)
		return ip;
	average = clamp_row_est(points->tuples * ip->indexselectivity);
	pairs = Max(join->rows, polygons->rows * average);
	per_probe = Min(points->tuples, pairs / probes);
	cost_qual_eval_node(&exact, (Node *) qual, root);
	priced = palloc(sizeof(*priced));
	memcpy(priced, ip, sizeof(*priced));
	priced->path.total_cost += Max(0.0, per_probe - average) *
		(fetch + cpu_tuple_cost + exact.per_tuple);
	return priced;
}

static void
add_box_join(PlannerInfo *root, RelOptInfo *join, JoinType type, Path *probe, Path *build,
			 Var *a, Var *b, Expr *qual, OpExpr *guard, JoinPathExtraData *extra, double candidates)
{
	FuncExpr *predicate = IsA(qual, FuncExpr) ? (FuncExpr *) qual : NULL;
	CustomPath *path;
	QualCost test;
	Cost packing, traversal, descent, routing = 0;
	/* Partitioning consumes both children before the first exact check.
	 * In particular, a completed anti block need never visit later probes. */
	bool partition = root->tuple_fraction == 0 &&
		!vexec_expr_may_raise((Node *) extract_actual_clauses(probe->parent->baserestrictinfo, false)) &&
		!vexec_expr_may_raise((Node *) extract_actual_clauses(build->parent->baserestrictinfo, false));
	double probes, spill_pages, spill_reads, blocks, levels;
	double rechecks = candidates;

	if (type == JOIN_SEMI)
	{
		double matched = build->rows * extra->semifactors.outer_match_frac;
		double pairs = matched * extra->semifactors.match_count;

		/* Every matching outer needs only its first true pair. Retain the
		 * cost of false-positive candidates unless we know they can be skipped. */
		candidates = Max(candidates, pairs);
		rechecks = candidates - pairs + matched;
	}
	blocks = Max(1, ceil(build->rows / join_capacity(type, build->pathtarget->width)));
	levels = log2(Max(2.0, build->rows / blocks));
	cost_qual_eval(&test, extra->restrictlist, root);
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
	/* STR packing sorts each block in X, then its sqrt-sized slices
	 * in Y. Probing checks both child boxes at each internal level. */
	packing = cpu_operator_cost * build->rows * (1.5 * levels + 1);
	/* A probe that reaches a leaf can test both children at each
	 * level. Charge rejected probes half a descent: disjoint boxes can
	 * stop anywhere, including at the root. */
	probes = blocks * probe->rows;
	descent = 4 * Max(0.0, levels - log2(LEAF_ROWS)) + LEAF_ROWS;
	traversal = cpu_operator_cost * (2 * probes + 0.5 * (probes + Min(candidates, probes)) * descent);
	if (partition && blocks > 1)
	{
		double parts = Min(blocks, partition_limit());
		double fanout = Min(parts, Max(1.0, candidates / Max(1.0, probe->rows)));
		double build_pages = build->rows * (build->pathtarget->width + sizeof(VexecBox2D) +
											 SizeofMinimalTupleHeader) / BLCKSZ;
		double probe_pages = probe->rows * (probe->pathtarget->width + sizeof(VexecBox2D) +
											 SizeofMinimalTupleHeader) / BLCKSZ;
		double routed = probe->rows * fanout * ceil(blocks / parts);
		Cost routed_traversal = cpu_operator_cost *
			(2 * routed + 0.5 * (routed + Min(candidates, routed)) * descent);

		/* Stage the build, distribute it, then route each probe to the
		 * actual extents. A skewed or oversized partition replays its file. */
		routing = seq_page_cost * (4 * build_pages + probe_pages * fanout *
								  (1 + ceil(blocks / parts))) +
			cpu_operator_cost * parts * (build->rows + probe->rows);
		if (routing + routed_traversal < (blocks - 1) * probe->total_cost + traversal)
		{
			traversal = routed_traversal;
			probes = routed;
		}
		else
		{
			partition = false;
			routing = 0;
		}
	}
	path->path.startup_cost = build->total_cost / blocks + probe->startup_cost +
		packing / blocks + test.startup;
	if (partition && blocks > 1)
		path->path.startup_cost = build->total_cost + probe->total_cost + routing + packing / blocks + test.startup;
	path->path.total_cost = build->total_cost + (partition ? 1 : blocks) * probe->total_cost + routing + test.startup +
		packing + traversal +
		rechecks * (cpu_tuple_cost + test.per_tuple) + (candidates - rechecks) * cpu_operator_cost;
	/* Each block or routed partition starts a new run for a probe. Allow
	 * for the first call and the call that constructs its prepared index. */
	if (type == JOIN_INNER && predicate && list_length(predicate->args) == 2)
	{
		double repeats = candidates - 2 * probes;
		VexecDeclared binding;

		if (repeats > 0 && vexec_declared_find(predicate->funcid, &binding) &&
			binding.pack->minor >= 9 && VEXEC_KERNEL_PACK_HAS(binding.pack, probe_reuse_discount) &&
			binding.pack->probe_reuse_discount)
		{
			int32 pw = get_attavgwidth(root->simple_rte_array[a->varno]->relid, a->varattno);
			int32 bw = get_attavgwidth(root->simple_rte_array[b->varno]->relid, b->varattno);
			double discount = binding.pack->probe_reuse_discount(binding.decl, a->vartypmod,
																b->vartypmod, pw, bw);
			QualCost exact;

			cost_qual_eval_node(&exact, (Node *) predicate, root);
			path->path.total_cost -= repeats * exact.per_tuple * Max(0.0, Min(1.0, discount));
		}
	}
	if (type == JOIN_ANTI)
		path->path.startup_cost += traversal / blocks +
			(partition && blocks > 1 ? 0 : probe->total_cost - probe->startup_cost);
	spill_reads = rechecks + (type == JOIN_INNER ? 0 : join->rows);
	path->path.total_cost += seq_page_cost * spill_pages + random_page_cost *
		(Min(spill_pages, spill_reads) + Max(0.0, spill_reads - spill_pages) *
		 Max(0.0, 1.0 - effective_cache_size / Max(1.0, spill_pages)));
	path->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	path->methods = &spatial_path;
	path->custom_paths = list_make2(probe, build);
	path->custom_private = lappend(list_make5(a, b, qual, guard, makeInteger(type)), makeInteger(partition));
	/* For a fully consumed join, choose the cheapest complete traversal of
	 * these equivalent trees. Their common exact-recheck cost can be large
	 * enough to hide repeated scans and spills within add_path's 1% tie,
	 * where startup would otherwise decide. Keep startup alternatives for
	 * queries that can stop early, and leave all other path types alone. */
	if (type == JOIN_INNER && root->tuple_fraction == 0 && !join->consider_startup)
	{
		ListCell *lc;

		foreach(lc, join->pathlist)
		{
			CustomPath *old = lfirst(lc);

			if (!IsA(old, CustomPath) || old->methods != &spatial_path)
				continue;
			if (compare_path_costs(&old->path, &path->path, TOTAL_COST) <= 0)
				return;
			join->pathlist = foreach_delete_current(join->pathlist, lc);
		}
	}
	add_path(join, &path->path);
}

static void
consider_extent(PlannerInfo *root, RelOptInfo *join, RelOptInfo *polygons,
				RelOptInfo *points, Var *polygon, Var *point, RestrictInfo *ri,
				JoinPathExtraData *extra)
{
	FuncExpr *predicate = (FuncExpr *) ri->clause;
	VexecDeclared bound;
	VariableStatData stats;
	Datum sample_box;
	Path *poly_scan = polygons->cheapest_total_path;
	Path *point_scan = points->cheapest_total_path;
	CustomPath *filtered;
	Oid opclass, overlap;
	OpExpr *guard;
	Expr *restriction;
	Const *constant;
	Selectivity fraction;
	double candidates;
	int16 typlen;
	bool typbyval;
	ListCell *lc;
	bool have_stats;
	bool indexed_only = false;
	bool small_probe = point_scan->rows < vexec_min_rows;
	Oid relid;

	/* A full batch of local lines can prune a much larger indexed build.
	 * Keep small lookups on their existing paths and require the indexed
	 * estimate below, including its memory and index cost checks. */
	if (root->parse->commandType != CMD_SELECT || root->parse->rowMarks ||
		root->parse->hasModifyingCTE || points->baserestrictinfo || polygons->baserestrictinfo ||
		(small_probe && (point_scan->rows < vexec_batch_rows ||
						 poly_scan->rows < vexec_min_rows || !polygons->indexlist)) ||
		!vexec_declared_find(predicate->funcid, &bound) ||
		bound.pack->minor < 5 || !VEXEC_KERNEL_PACK_HAS(bound.pack, estimate_point_extent) ||
		!bound.pack->estimate_point_extent)
		return;
	examine_variable(root, (Node *) point, points->relid, &stats);
	have_stats = HeapTupleIsValid(stats.statsTuple) && stats.acl_ok;
	ReleaseVariableStats(stats);
	if (!have_stats)
		return;
	relid = root->simple_rte_array[points->relid]->relid;
	if (small_probe ||
		!bound.pack->estimate_point_extent(relid, point->varattno, point->vartype,
										   point->vartypmod, &sample_box))
	{
		/* When a full polygon build would spill, the opposite orientation
		 * can already reuse polygon probes without a second line scan. */
		double bytes = poly_scan->rows * (poly_scan->pathtarget->width + SizeofMinimalTupleHeader + 16);
		int capacity = block_capacity();

		if (!polygons->indexlist || poly_scan->rows > capacity ||
			bytes + capacity * (sizeof(SpatialRow) + sizeof(VexecBox2D)) > (int64) work_mem * 1024 ||
			bound.pack->minor < 17 || !VEXEC_KERNEL_PACK_HAS(bound.pack, estimate_indexed_extent) ||
			!bound.pack->estimate_indexed_extent ||
			!bound.pack->estimate_indexed_extent(bound.decl, relid, point->varattno, point->vartype,
												 point->vartypmod, polygon->vartypmod, &sample_box))
			return;
		indexed_only = true;
	}

	/* The build can also be filtered when the points have no index. Accept
	 * only an overlap operator certified for this predicate by its pack. */
	opclass = GetDefaultOpClass(polygon->vartype, GIST_AM_OID);
	if (!OidIsValid(opclass))
		return;
	overlap = get_opfamily_member(get_opclass_family(opclass), polygon->vartype,
								  point->vartype, RTOverlapStrategyNumber);
	if (!OidIsValid(overlap))
		return;
	guard = (OpExpr *) make_opclause(overlap, BOOLOID, false, (Expr *) polygon,
									 (Expr *) point, InvalidOid, predicate->inputcollid);
	if (!box_reader(predicate, guard))
		return;

	get_typlenbyval(point->vartype, &typlen, &typbyval);
	constant = makeConst(point->vartype, -1, point->varcollid, typlen,
						 sample_box, false, typbyval);
	restriction = make_opclause(overlap, BOOLOID, false, (Expr *) polygon,
								(Expr *) constant, InvalidOid, guard->inputcollid);
	fraction = clause_selectivity(root, (Node *) restriction, polygons->relid, JOIN_INNER, NULL);
	/* For the below-threshold case, only pay for the extra scan when
	 * pruning is expected to make the polygon side the smaller input. */
	if (small_probe && poly_scan->rows * fraction >= point_scan->rows)
		return;
	filtered = makeNode(CustomPath);
	filtered->path.pathtype = T_CustomScan;
	filtered->path.parent = polygons;
	filtered->path.pathtarget = poly_scan->pathtarget;
	filtered->path.rows = clamp_row_est(poly_scan->rows * fraction);
	filtered->path.disabled_nodes = poly_scan->disabled_nodes + point_scan->disabled_nodes;
	filtered->path.pathkeys = poly_scan->pathkeys;
	filtered->path.startup_cost = point_scan->total_cost + cpu_operator_cost * point_scan->rows +
		poly_scan->startup_cost;
	filtered->path.total_cost = filtered->path.startup_cost + poly_scan->total_cost -
		poly_scan->startup_cost + cpu_operator_cost * poly_scan->rows;
	filtered->methods = &extent_path;
	filtered->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	filtered->custom_paths = list_make2(poly_scan, point_scan);
	filtered->custom_private = list_make4(polygon, point, predicate, makeBoolean(indexed_only));
	extent_index_path(root, filtered, polygons, polygon, restriction, bound.pack);
	if (indexed_only && list_length(filtered->custom_private) != 5)
		return;

	/* Only the statistics box affects the cost. The build child gathers
	 * the actual visible probe extent before returning any polygons. */
	if (filtered->path.rows < poly_scan->rows)
	{
		candidates = box_candidates(points, polygons, join, ri);
		candidates = Min(candidates, point_scan->rows * filtered->path.rows);
		add_box_join(root, join, JOIN_INNER, point_scan, &filtered->path, point, polygon,
					 ri->clause, NULL, extra, candidates);
	}

	if (indexed_only)
		return;
	foreach(lc, points->pathlist)
	{
		IndexPath *ip = lfirst(lc);
		IndexClause *ic;
		RestrictInfo *index_qual;
		OpExpr *op;
		JoinCostWorkspace workspace;

		if (!IsA(ip, IndexPath) || ip->path.pathtype != T_IndexScan ||
			!bms_equal(PATH_REQ_OUTER(&ip->path), polygons->relids) ||
			list_length(ip->indexclauses) != 1)
			continue;
		ic = linitial_node(IndexClause, ip->indexclauses);
		if (!ic->lossy || ic->rinfo != ri || list_length(ic->indexquals) != 1)
			continue;
		index_qual = linitial_node(RestrictInfo, ic->indexquals);
		if (!IsA(index_qual->clause, OpExpr))
			continue;
		op = (OpExpr *) index_qual->clause;
		if (!equal(linitial(op->args), point) || !equal(lsecond(op->args), polygon) ||
			op->opno != overlap || op->inputcollid != guard->inputcollid)
			continue;

		ip = extent_probe_cost(root, join, ip, points, polygons, filtered->path.rows, ri);
		initial_cost_nestloop(root, &workspace, JOIN_INNER,
							  PGS_NESTLOOP_PLAIN | PGS_CONSIDER_NONPARTIAL,
							  &filtered->path, &ip->path, extra);
		add_path(join, (Path *) create_nestloop_path(root, join, JOIN_INNER,
													 &workspace, extra, &filtered->path,
													 &ip->path, extra->restrictlist,
													 filtered->path.pathkeys, NULL));
	}
}

/* A large search disk can cover nearly every pair. Use the larger
 * input's statistics only to choose a plan, never to prune a row. */
static bool
selective_radius(PlannerInfo *root, const VexecKernelPack *pack, VexecJoinBoxReader reader,
				 Var *point, double radius)
{
	VariableStatData stats;
	bool have_stats;
	Datum extent;
	VexecBox2D box;
	Oid relid = root->simple_rte_array[point->varno]->relid;

	if (!pack->estimate_point_extent)
		return false;
	examine_variable(root, (Node *) point, point->varno, &stats);
	have_stats = HeapTupleIsValid(stats.statsTuple) && stats.acl_ok;
	ReleaseVariableStats(stats);
	if (!have_stats ||
		!pack->estimate_point_extent(relid, point->varattno, point->vartype,
									 point->vartypmod, &extent) ||
		!reader(extent, &box))
		return false;
	/* Require the diameter to cover less than half the longer axis. */
	return Max(box.xmax - box.xmin, box.ymax - box.ymin) > 4 * radius;
}

void
vexec_consider_spatial(PlannerInfo *root, RelOptInfo *join, RelOptInfo *outer,
					   RelOptInfo *inner, JoinType type, JoinPathExtraData *extra, VexecPlanState *ps)
{
	RestrictInfo *ri;
	FuncExpr   *predicate;
	Const	   *limit = NULL;
	OpExpr	   *guard = NULL;
	Var		   *a,
			   *b;
	Path	   *probe,
			   *build;
	double candidates;
	bool below_min;
	bool chained;

	if ((ps->mode != VEXEC_MODE_AUTO && ps->mode != VEXEC_MODE_FORCE) ||
		(type != JOIN_INNER && type != JOIN_LEFT && type != JOIN_ANTI && type != JOIN_SEMI) ||
		IS_GROUPED_REL(join) || join->lateral_relids ||
		root->parse->hasRowSecurity || extra->restrictlist == NIL ||
		list_length(extra->restrictlist) > 2)
		return;
	/* A post-join filter must see null-extended rows. We only implement
	 * ON clauses here, so leave any pushed-down filters to core. */
	if (type == JOIN_ANTI || type == JOIN_LEFT)
	{
		ListCell *lc;

		foreach(lc, extra->restrictlist)
			if (RINFO_IS_PUSHED_DOWN(lfirst_node(RestrictInfo, lc), join->relids))
				return;
	}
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
	if (ri->pseudoconstant || ri->security_level)
		return;
	if (IsA(ri->clause, FuncExpr))
		predicate = (FuncExpr *) ri->clause;
	else if (!guard && type == JOIN_INNER && IsA(ri->clause, OpExpr))
		predicate = distance_call((OpExpr *) ri->clause, &limit);
	else
		return;
	if (!predicate || (list_length(predicate->args) != 2 && list_length(predicate->args) != 3) ||
		!IsA(linitial(predicate->args), Var) ||
		!IsA(lsecond(predicate->args), Var))
		return;
	chained = outer->reloptkind == RELOPT_JOINREL;
	if (chained)
	{
		if (type != JOIN_INNER || guard || limit || list_length(predicate->args) != 2 ||
			!spatial_probe_input(outer))
			return;
	}
	else if (!plain_input(root, outer))
		return;
	if (!plain_input(root, inner))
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
	below_min = ps->mode == VEXEC_MODE_AUTO && Max(probe->rows, build->rows) < vexec_min_rows;
	/* The first tree already passed its size gate. Its estimated output
	 * can be small even when a nested loop would test millions of pairs. */
	if (below_min && chained && vexec_min_rows == VEXEC_DEFAULT_MIN_ROWS &&
		probe->rows * build->rows >= vexec_min_rows)
		below_min = false;
	/* One full batch against many anchors can still require hundreds
	 * of thousands of exact tests. Respect a raised row cutoff. */
	if (below_min && (vexec_min_rows > VEXEC_DEFAULT_MIN_ROWS ||
					  probe->rows < VEXEC_BATCH_ROWS_SETTING_MAX || type != JOIN_INNER ||
					  (!limit && list_length(predicate->args) != 3)))
		return;
	if (!bms_is_member(a->varno, outer->relids) || b->varno != inner->relid ||
		a->varattno <= 0 || b->varattno <= 0 ||
		!list_member(probe->pathtarget->exprs, a) || !list_member(build->pathtarget->exprs, b))
		return;

	if (limit || list_length(predicate->args) == 3)
	{
		const VexecKernelPack *pack;
		VexecJoinBoxReader reader;

		if (guard)
			return;
		reader = radius_reader(predicate, limit, NULL, &pack);
		if (!reader)
			return;
		/* Build on the smaller side. The scalar comparison's generic
		 * selectivity can otherwise make sorting the larger side look cheap. */
		if ((limit || below_min) && ps->mode == VEXEC_MODE_AUTO)
		{
			Const *bound = limit ? limit : lthird_node(Const, predicate->args);
			double radius = DatumGetFloat8(bound->constvalue);

			if (root->tuple_fraction > 0 || outer->baserestrictinfo || inner->baserestrictinfo ||
				build->rows > probe->rows || build->rows < HIT_BATCH)
				return;
			/* Restrict the exception to the same typed point pairs as
			 * the distance comparison, even for a broader predicate. */
			if (!limit)
			{
				const VexecRadiusJoin *distance = vexec_pack_radius(pack, true);

				if (!distance || !distance->boxes(a->vartypmod, b->vartypmod, radius))
					return;
			}
			if (!selective_radius(root, pack, reader, a, radius))
				return;
		}
	}
	else
	{
		if (!box_reader(predicate, guard))
			return;
		if (!guard && type == JOIN_INNER && !chained)
			consider_extent(root, join, outer, inner, a, b, ri, extra);
	}

	/* Pack preserved rows for LEFT, EXISTS and NOT EXISTS. Each physical outer
	 * row owns one match bit in its block, including when partitions spill. */
	if (type != JOIN_INNER)
	{
		Var *tmp = a;

		/* Filling a block can read beyond a LIMIT's first match. */
		if ((type == JOIN_SEMI || type == JOIN_LEFT) && root->tuple_fraction > 0 &&
			vexec_expr_may_raise((Node *) extract_actual_clauses(outer->baserestrictinfo, false)))
			return;
		a = b;
		b = tmp;
		probe = inner->cheapest_total_path;
		build = outer->cheapest_total_path;
	}
	candidates = box_candidates(inner, outer, join, ri);
	add_box_join(root, join, type, probe, build, a, b, ri->clause, guard,
				 extra, candidates);
	ps->joins_built = true;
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

static bool
probe_bounds(SpatialState *s, TupleTableSlot *slot, VexecBox2D *box)
{
	if (!slot_box(s, slot, s->probe_key, box))
		return false;
	if (s->probe_radius > 0)
	{
		/* Round outward even when subtracting nearly equal values.
		 * PostGIS measures distance in floating point too. */
		box->xmin = nextafter(box->xmin - s->probe_radius, -INFINITY);
		box->ymin = nextafter(box->ymin - s->probe_radius, -INFINITY);
		box->xmax = nextafter(box->xmax + s->probe_radius, INFINITY);
		box->ymax = nextafter(box->ymax + s->probe_radius, INFINITY);
	}
	return true;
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

/* Grid offsets and row IDs reuse the tree allocation. A failed attempt
 * leaves the build rows intact for sort-tile-recursive packing. */
static void
pack_block(SpatialState *s)
{
	int			nleaf = (s->nrows + LEAF_ROWS - 1) / LEAF_ROWS;
	int			slice = LEAF_ROWS * (int) ceil(sqrt((double) nleaf));
	SpatialPacking packing = SPATIAL_STR;

#ifdef VEXEC_SPATIAL_GRID
	if (s->jointype == JOIN_INNER && s->nrows >= GRID_MIN_ROWS && !s->spill && !s->nparts)
		packing = vexec_grid_build(&s->grid, s->rows, s->nrows, s->tree);
	if (packing == SPATIAL_GRID)
	{
		s->grid_blocks++;
		s->leaves = 0;
		return;
	}
#endif
	if (packing == SPATIAL_SORT_Y)
		slice = s->nrows;
	else
		qsort(s->rows, s->nrows, sizeof(SpatialRow), order_x);
	if (packing != SPATIAL_SORT_X)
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

/* One probe can span multiple candidate batches and calls of spatial_exec.
 * Its state lives until the next probe, never in the per-pair context. */
static void
prepare_probe_key(SpatialState *s)
{
	MemoryContext old;
	int k = s->probe_key - 1;

	if (s->keys->tts_isnull[k] || s->prepare_budget <= ALLOCSET_SMALL_INITSIZE)
		return;
	MemoryContextReset(s->probe_context);
	old = MemoryContextSwitchTo(s->probe_context);
	s->probe_test = s->prepare_probe(s->keys->tts_values[k], s->prepare_budget, &s->probe_state);
	MemoryContextSwitchTo(old);
	if (s->probe_test && MemoryContextMemAllocated(s->probe_context, true) <= s->prepare_budget)
		s->prepared_probes++;
	else
	{
		MemoryContextReset(s->probe_context);
		s->probe_test = NULL;
		if (!s->prepared_tests)
			s->undecided++;
	}
}

/* Repeated checks against prepared build keys can fetch and decompress
 * the same probe many times. Only replace the predicate slot's copy,
 * leaving the projected value in the child slot untouched. */
static pg_noinline void
cache_probe_datum(SpatialState *s)
{
	int k = s->probe_key - 1;
	Datum value = s->keys->tts_values[k];
	struct varlena *v = (struct varlena *) DatumGetPointer(value);
	MemoryContext old;
	Size size;

	/* A suspended walk keeps the same key. Only the first batch of a
	 * new probe gets here, after the slot has been filled again. */
	if (s->detoasted_probe)
	{
		s->prepare_budget += s->probe_charge;
		pfree(s->detoasted_probe);
		s->detoasted_probe = NULL;
	}
	if (s->nhits < 2 || s->keys->tts_isnull[k] ||
		!(VARATT_IS_EXTERNAL_ONDISK(v) || VARATT_IS_COMPRESSED(v)))
		return;
	size = toast_raw_datum_size(value);
	if (size > 1024 * 1024)
		return;
	/* Budget the AllocSet size class plus the same chunk overhead as
	 * retained build keys. Large chunks may actually use less. */
	s->probe_charge = pg_nextpower2_size_t(MAXALIGN(size)) + 16;
	if (s->probe_charge > s->prepare_budget)
		return;
	s->prepare_budget -= s->probe_charge;
	old = MemoryContextSwitchTo(s->tuples);
	s->detoasted_probe = detoast_attr(v);
	MemoryContextSwitchTo(old);
	s->keys->tts_values[k] = PointerGetDatum(s->detoasted_probe);
	s->cached_probes++;
}

/* Traverse left to right and suspend at a leaf when the candidate buffer
 * fills. Exact checks consume these positions only as the parent asks for
 * matches, including when LIMIT stops partway through the batch. */
static void
next_candidates(SpatialState *s)
{
	int node = s->walk_node;
	bool first_batch = node == 1 && !s->leaf_offset;

	s->next_hit = s->nhits = 0;
#ifdef VEXEC_SPATIAL_GRID
	if (!s->leaves)
	{
		/* Grid cursor stays in the block. Reserve node 1 for a fresh probe. */
		s->nhits = vexec_grid_hits(&s->grid, s->rows, &s->probe_box, first_batch, s->hits);
		node = s->nhits == HIT_BATCH ? 2 : 0;
		goto done;
	}
#endif
	while (node)
	{
		if (s->leaf_offset || overlaps(&s->tree[node], &s->probe_box))
		{
			int first;

			if (node < s->leaves)
			{
				node *= 2;
				continue;
			}
			first = (node - s->leaves) * LEAF_ROWS;
			while (s->leaf_offset < LEAF_ROWS && first + s->leaf_offset < s->nrows)
			{
				int i = first + s->leaf_offset++;

				if (overlaps(&s->rows[i].box, &s->probe_box))
				{
					s->hits[s->nhits++] = i;
					if (s->nhits == HIT_BATCH)
						goto done;
				}
			}
			s->leaf_offset = 0;
		}
		/* Advance to the next right sibling, ascending past finished subtrees. */
		while (node & 1)
			node >>= 1;
		if (node)
			node++;
	}
done:
	s->walk_node = node;
	s->candidate_batches += s->nhits > 0;
	s->candidates += s->nhits;
	if (s->prepare_probe && first_batch && s->nhits >= MIN_PROBE_HITS && s->undecided < MAX_UNDECIDED)
		prepare_probe_key(s);
	if (s->cache_probe && first_batch && (s->nhits > 1 || s->detoasted_probe))
		cache_probe_datum(s);
}

/* Keep retained geometry and edge indexes for this build block only. */
static void
prepare_build_row(SpatialState *s, SpatialRow *row, Datum value)
{
	MemoryContext ctx, old;
	Size		used;
	const VexecKernelPack *pack = s->binding.pack;

	ctx = AllocSetContextCreate(s->tuples, "prepared spatial join row", ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(ctx);
	if (s->prepare_build)
		row->test = s->prepare_build(value, s->prepare_budget, &row->prepared);
	else
		row->test = pack->prepare_join(s->binding.decl, s->build_arg, value, s->prepare_budget, &row->prepared);
	MemoryContextSwitchTo(old);
	used = MemoryContextMemAllocated(ctx, true);
	if (row->test && used <= s->prepare_budget)
	{
		s->prepare_budget -= used;
		s->prepared_rows++;
		s->prepared_bytes += used;
		return;
	}
	MemoryContextDelete(ctx);
	row->test = NULL;
}

static void load_build_tuple(SpatialState *s, SpatialRow *row);

static int
compare_centers(const void *left, const void *right)
{
	double a = *(const double *) left, b = *(const double *) right;

	return (a > b) - (a < b);
}

static void
rewind_file(BufFile *file)
{
	if (BufFileSeek(file, 0, 0, SEEK_SET) != 0)
		ereport(ERROR, (errcode_for_file_access(), errmsg("could not rewind spatial join partition")));
}

/* Store the full child projection along with its conservative box. The
 * tuple's own length delimits the next record, even across BufFile segments. */
static void
write_record(BufFile *file, const VexecBox2D *box, MinimalTuple tuple)
{
	BufFileWrite(file, box, sizeof(*box));
	BufFileWrite(file, tuple, tuple->t_len);
}

static TupleTableSlot *
read_record(BufFile *file, VexecBox2D *box, TupleTableSlot *slot)
{
	uint32 len;
	MinimalTuple tuple;

	ExecClearTuple(slot);
	if (!BufFileReadMaybeEOF(file, box, sizeof(*box), true))
		return NULL;
	BufFileReadExact(file, &len, sizeof(len));
	if (len < SizeofMinimalTupleHeader || !AllocSizeIsValid(len))
		elog(ERROR, "invalid spatial join partition tuple length");
	tuple = MemoryContextAlloc(slot->tts_mcxt, len);
	tuple->t_len = len;
	BufFileReadExact(file, (char *) tuple + sizeof(len), len - sizeof(len));
	return ExecStoreMinimalTuple(tuple, slot, true);
}

static void
close_partitions(SpatialState *s)
{
	for (int i = 0; i < s->nparts; i++)
	{
		if (s->parts[i].build)
			BufFileClose(s->parts[i].build);
		if (s->parts[i].probe)
			BufFileClose(s->parts[i].probe);
	}
	if (s->parts)
		pfree(s->parts);
	s->parts = NULL;
	s->part = s->nparts = 0;
}

/* Sample centers over the entire build, including physically sorted input.
 * Only the choice of splitters depends on the sample. Each build tuple has
 * exactly one owner, and routing uses the actual union of its owner's boxes. */
static void
partition_inputs(SpatialState *s, TupleTableSlot *extra)
{
	ExprContext *ec = s->css.ss.ps.ps_ExprContext;
	MemoryContext query = s->css.ss.ps.state->es_query_cxt;
	MemoryContext caller = MemoryContextSwitchTo(query);
	BufFile *staged = BufFileCreateTemp(false);
	double sample[2][128];
	uint64 finite = 0, total = 0;
	bool have_matchable = false;
	pg_prng_state rng;
	int n, axis = 0;
	VexecBox2D box;
	TupleTableSlot *slot;

	pg_prng_seed(&rng, 1);
	for (int i = 0;;)
	{
		MinimalTuple tuple;
		bool owned;

		CHECK_FOR_INTERRUPTS();
		ResetExprContext(ec);
		if (i < s->nrows)
		{
			load_build_tuple(s, &s->rows[i]);
			slot = s->build;
			box = s->rows[i++].box;
		}
		else
		{
			bool matchable;

			/* The lookahead slot belongs to the build child. */
			slot = extra ? extra : ExecProcNode(innerPlanState(&s->css));
			extra = NULL;
			if (TupIsNull(slot))
				break;
			MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
			matchable = slot_box(s, slot, s->build_key, &box);
			MemoryContextSwitchTo(query);
			if (!matchable)
			{
				if (s->jointype != JOIN_ANTI && s->jointype != JOIN_LEFT)
					continue;
				box = (VexecBox2D){INFINITY, -INFINITY, INFINITY, -INFINITY};
			}
		}
		tuple = ExecFetchSlotMinimalTuple(slot, &owned);
		write_record(staged, &box, tuple);
		have_matchable |= box.xmin <= box.xmax;
		if (owned)
			pfree(tuple);
		total++;
		if (isfinite(box.xmin) && isfinite(box.xmax) && isfinite(box.ymin) && isfinite(box.ymax))
		{
			uint64 k = finite < lengthof(sample[0]) ? finite : pg_prng_uint64_range(&rng, 0, finite);

			finite++;
			if (k < lengthof(sample[0]))
			{
				sample[0][k] = box.xmin * 0.5 + box.xmax * 0.5;
				sample[1][k] = box.ymin * 0.5 + box.ymax * 0.5;
			}
		}
	}
	MemoryContextSwitchTo(query);
	ExecClearTuple(s->build);
	if (s->spill)
		BufFileClose(s->spill);
	s->spill = NULL;
	MemoryContextReset(s->tuples);
	n = Min(finite, lengthof(sample[0]));
	s->nparts = Min(partition_limit(), (total - 1) / s->capacity + 1);
	if (n)
	{
		qsort(sample[0], n, sizeof(double), compare_centers);
		qsort(sample[1], n, sizeof(double), compare_centers);
		axis = sample[1][n - 1] - sample[1][0] > sample[0][n - 1] - sample[0][0];
		s->nparts = Min(s->nparts, n);
	}
	else
		s->nparts = 1;
	s->parts = palloc0(s->nparts * sizeof(SpatialPartition));
	for (int i = 0; i < s->nparts; i++)
	{
		s->parts[i].bounds = (VexecBox2D){INFINITY, -INFINITY, INFINITY, -INFINITY};
		s->parts[i].build = BufFileCreateTemp(false);
		s->parts[i].probe = BufFileCreateTemp(false);
	}
	rewind_file(staged);
	while (read_record(staged, &box, s->build))
	{
		double center = axis ? box.ymin * 0.5 + box.ymax * 0.5 : box.xmin * 0.5 + box.xmax * 0.5;
		int i = 0;

		CHECK_FOR_INTERRUPTS();
		while (i + 1 < s->nparts && center > sample[axis][n * (i + 1) / s->nparts])
			i++;
		s->parts[i].bounds = box_union(s->parts[i].bounds, box);
		write_record(s->parts[i].build, &box, ((MinimalTupleTableSlot *) s->build)->mintuple);
	}
	BufFileClose(staged);
	while (have_matchable)
	{
		MinimalTuple tuple = NULL;
		bool owned = false;

		slot = ExecProcNode(outerPlanState(&s->css));
		if (TupIsNull(slot))
			break;
		CHECK_FOR_INTERRUPTS();
		ResetExprContext(ec);
		MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
		if (probe_bounds(s, slot, &box))
			for (int i = 0; i < s->nparts; i++)
				if (s->parts[i].bounds.xmin <= s->parts[i].bounds.xmax &&
					overlaps(&box, &s->parts[i].bounds))
				{
					if (!tuple)
						tuple = ExecFetchSlotMinimalTuple(slot, &owned);
					write_record(s->parts[i].probe, &box, tuple);
					s->routed_probes++;
				}
		if (owned)
			pfree(tuple);
		MemoryContextSwitchTo(query);
	}
	for (int i = 0; i < s->nparts; i++)
		rewind_file(s->parts[i].build);
	s->partition_count += s->nparts;
	MemoryContextSwitchTo(caller);
}

/* The broad root has already matched. Descend without disturbing the
 * join's probe cursor. Use the same outward rounding as the source. */
static inline bool
unit_overlaps(const double unit[4], const VexecBox2D *b)
{
	const double box[4] = {b->xmin, b->xmax, b->ymin, b->ymax};

	return vexec_geo_boxes_overlap(unit, box);
}

static bool
probe_unit(void *arg, const double unit[4])
{
	const SpatialState *s = arg;
	int			node = 1;

	while (node)
	{
		if (node == 1 || unit_overlaps(unit, &s->tree[node]))
		{
			int			first;

			if (node < s->leaves)
			{
				node *= 2;
				continue;
			}
			first = (node - s->leaves) * LEAF_ROWS;
			for (int i = first; i < Min(first + LEAF_ROWS, s->nrows); i++)
				if (unit_overlaps(unit, &s->rows[i].box))
					return true;
		}
		while (node & 1)
			node >>= 1;
		if (node)
			node++;
	}
	return false;
}

/* Publish one conservative cover of this block, never a subset of its
 * rows. Small, dispersed groups benefit from separate bounds. Unknown
 * boxes cover all space and disable pruning. A routed probe is already
 * on disk, so there is nothing to send to its source. */
static void
probe_filter(SpatialState *s)
{
	VexecSourceSpatial *f = s->filter;
	bool separate = s->nrows <= VEXEC_MAX_JOIN_BOXES;

	f->nboxes = 0;
	f->may_match = NULL;
	/* A large packed tree already has the union in its root. */
	if (!separate && s->leaves == 0)
		return;
	for (int i = 0; i < (separate ? s->nrows : 1); i++)
	{
		VexecBox2D box = separate ? s->rows[i].box : s->tree[1];
		double *dest;

		if (box.xmin > box.xmax || box.ymin > box.ymax)
			continue;
		if (!isfinite(box.xmin) || !isfinite(box.xmax) ||
			!isfinite(box.ymin) || !isfinite(box.ymax))
		{
			f->nboxes = 0;
			return;
		}
		dest = f->boxes[f->nboxes++];
		dest[0] = box.xmin;
		dest[1] = box.xmax;
		dest[2] = box.ymin;
		dest[3] = box.ymax;
	}
	if (!separate && f->nboxes)
	{
		f->may_match = probe_unit;
		f->arg = s;
	}
}

static bool
load_block(SpatialState *s)
{
	ExprContext *ec = s->css.ss.ps.ps_ExprContext;
	TupleDesc	desc = s->build->tts_tupleDescriptor;
	bool		varlen_key = desc->natts > 1 && TupleDescAttr(desc, s->build_key - 1)->attlen == -1;
	int			expected = (int) Min(s->capacity, innerPlanState(&s->css)->plan->plan_rows);
	/* STR leaves contain several rows. Charge the allocated index, leaving
	 * any space it saved for payloads in the current partition. */
	int64		index_bytes = (int64) s->capacity * sizeof(SpatialRow) +
		2 * pg_nextpower2_32((s->capacity + LEAF_ROWS - 1) / LEAF_ROWS) * sizeof(VexecBox2D);
	int64		budget;
	int64		payload_budget;
	int64		bytes;


next_partition:
	budget = Max((int64) 0, (int64) work_mem * 1024 -
				 index_bytes - (int64) 2 * (s->nparts - s->part) * (BLCKSZ + 256));
	bytes = 0;
	payload_budget = budget;
	/* Keep room for one reusable probe even when build payloads spill. */
	if (s->prepare_probe)
		payload_budget -= Min(budget / 32, 64 * 1024);

	ExecClearTuple(s->build);
	if (s->spill)
	{
		BufFileClose(s->spill);
		s->spill = NULL;
	}
	MemoryContextReset(s->tuples);
	s->detoasted_probe = NULL;
	s->nrows = s->remaining = 0;
	while (s->nrows < s->capacity && !s->build_done)
	{
		TupleTableSlot *slot;
		SpatialRow *row = &s->rows[s->nrows];
		MemoryContext old;
		bool		matchable;
		struct varlena *key = NULL;
		Size		key_bytes = 0;
		int64		reserve = 0;
		int			left = Max(1, expected - s->nrows);

		CHECK_FOR_INTERRUPTS();
		if (s->nparts)
			slot = read_record(s->parts[s->part].build, &row->box, s->build);
		else
			slot = ExecProcNode(innerPlanState(&s->css));
		if (TupIsNull(slot))
		{
			s->build_done = true;
			break;
		}
		ResetExprContext(ec);
		old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
		matchable = s->nparts ? row->box.xmin <= row->box.xmax : slot_box(s, slot, s->build_key, &row->box);
		row->test = NULL;
		row->visits_to_prepare = 0;
		/* For type-selected keys, defer even inspecting the value until
		 * reuse. Only spend space left after keeping projected tuples. */
		if (matchable && s->prepare_build)
			row->visits_to_prepare = PREPARE_AFTER_VISITS;
		else if (matchable && s->binding.pack && budget - bytes > ALLOCSET_SMALL_INITSIZE)
		{
			bool isnull;
			Datum key_value = slot_getattr(slot, s->build_key, &isnull);

			if (!isnull && s->binding.pack->estimate_prepared(s->binding.decl, s->build_arg,
															 key_value, s->probe_typmod))
			{
				row->visits_to_prepare = PREPARE_AFTER_VISITS;
				/* Leave some space for hot keys even if later projected rows spill. */
				payload_budget = Max(bytes, budget - budget / 4);
			}
		}
		MemoryContextSwitchTo(old);
		if (!matchable)
		{
			if (s->jointype != JOIN_ANTI && s->jointype != JOIN_LEFT)
				continue;
			row->box = (VexecBox2D){INFINITY, -INFINITY, INFINITY, -INFINITY};
		}
		s->remaining += matchable;
		row->matched = false;
		old = MemoryContextSwitchTo(s->tuples);
		row->tuple = ExecCopySlotMinimalTuple(slot);
		row->len = row->tuple->t_len;
		row->spill_key = NULL;
		/* When the projected rows would exhaust this block, leave room
		 * for small geometry keys from subsequent spilled rows. Use the
		 * stored size, including an on-disk TOAST pointer where present. */
		if (varlen_key && matchable && MAXALIGN(row->len) + 16 > (payload_budget - bytes) / left)
		{
			bool isnull;
			Datum value = slot_getattr(slot, s->build_key, &isnull);

			if (!isnull)
			{
				key = (struct varlena *) DatumGetPointer(value);
				if (!VARATT_IS_EXTERNAL(key) || VARATT_IS_EXTERNAL_ONDISK(key))
					key_bytes = MAXALIGN(VARSIZE_ANY(key)) + 16;
				if (key_bytes > row->len / 2)
					key_bytes = 0;
				reserve = Min(payload_budget / 2, (int64) key_bytes * (left - 1));
			}
		}
		if (bytes + MAXALIGN(row->len) + 16 <= payload_budget - reserve)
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
			if (key_bytes && bytes + key_bytes <= payload_budget)
			{
				row->spill_key = palloc(VARSIZE_ANY(key));
				memcpy(row->spill_key, key, VARSIZE_ANY(key));
				bytes += key_bytes;
			}
		}
		MemoryContextSwitchTo(old);
		s->nrows++;
	}
	if (!s->nrows)
	{
		if (s->nparts && s->part + 1 < s->nparts)
		{
			BufFileClose(s->parts[s->part].build);
			BufFileClose(s->parts[s->part].probe);
			s->parts[s->part].build = s->parts[s->part].probe = NULL;
			s->part++;
			s->build_done = false;
			goto next_partition;
		}
		return false;
	}
	if (s->can_partition && !s->nparts && !s->probed && !s->build_done)
	{
		TupleTableSlot *extra = ExecProcNode(innerPlanState(&s->css));

		if (!TupIsNull(extra))
		{
			partition_inputs(s, extra);
			goto next_partition;
		}
		s->build_done = true;
	}
	s->prepare_budget = budget - bytes;
	if (s->prepare_probe && s->prepare_budget > ALLOCSET_SMALL_INITSIZE)
		s->probe_context = AllocSetContextCreate(s->tuples, "prepared spatial probe", ALLOCSET_SMALL_SIZES);
	pack_block(s);
	s->blocks_built++;
	if (s->nparts)
		rewind_file(s->parts[s->part].probe);
	else if (s->probed)
		ExecReScan(outerPlanState(&s->css));
	if (!s->nparts && s->filter)
		probe_filter(s);
	s->probed = true;
	s->block_ready = true;
	return true;
}

static void
spatial_begin(CustomScanState *css, EState *estate, int flags)
{
	SpatialState *s = (SpatialState *) css;
	CustomScan *scan = (CustomScan *) css->ss.ps.plan;
	Expr	   *qual = llast(scan->scan.plan.qual);
	Const	   *limit = NULL;
	FuncExpr   *f = IsA(qual, OpExpr) ? distance_call((OpExpr *) qual, &limit) : castNode(FuncExpr, qual);
	OpExpr	   *guard = list_length(scan->scan.plan.qual) == 2 ?
		linitial_node(OpExpr, scan->scan.plan.qual) : NULL;
	int			max_leaves = 1;

	outerPlanState(css) = ExecInitNode(outerPlan(scan), estate, flags | EXEC_FLAG_REWIND);
	innerPlanState(css) = ExecInitNode(innerPlan(scan), estate, flags);
	if (!f)
		elog(ERROR, "invalid spatial join comparison");
	s->reader = limit || list_length(f->args) == 3 ?
		radius_reader(f, limit, &s->probe_radius, NULL) : box_reader(f, guard);
	s->strict = func_strict(f->funcid);
	s->probe_key = linitial_int(scan->custom_private);
	s->build_key = lsecond_int(scan->custom_private);
	s->jointype = lthird_int(scan->custom_private);
	s->can_partition = list_nth_int(scan->custom_private, 3);
	s->disk_probe = ExecInitExtraTupleSlot(estate, ExecGetResultType(outerPlanState(css)), &TTSOpsMinimalTuple);
	if (!guard && !limit && s->reader && list_length(f->args) == 2)
	{
		VexecDeclared binding;
		Var *first = linitial_node(Var, f->args);
		TupleDesc desc = ExecGetResultType(outerPlanState(css));

		s->filter = vexec_scan_spatial_filter(outerPlanState(css), s->probe_key);
		if (vexec_declared_find(f->funcid, &binding))
		{
			const VexecKernelPack *pack = binding.pack;

			if (VEXEC_KERNEL_PACK_HAS(pack, prepare_join) && pack->prepare_join && pack->estimate_prepared)
				s->binding = binding;
			s->build_arg = first->varattno > desc->natts ? 0 : 1;
			s->probe_typmod = TupleDescAttr(desc, s->probe_key - 1)->atttypmod;
			if (pack->minor >= 16 && VEXEC_KERNEL_PACK_HAS(pack, spatial_key) && pack->spatial_key)
			{
				TupleDesc build = ExecGetResultType(innerPlanState(css));
				int32 typmod = TupleDescAttr(build, s->build_key - 1)->atttypmod;

				s->prepare_build = pack->spatial_key(binding.decl, s->build_arg, typmod, s->probe_typmod);
				s->cache_probe = s->prepare_build && s->jointype == JOIN_INNER &&
					TupleDescAttr(desc, s->probe_key - 1)->attlen == -1;
				if (!s->prepare_build)
					s->prepare_probe = pack->spatial_key(binding.decl, 1 - s->build_arg, s->probe_typmod, typmod);
				if (s->prepare_probe)
					s->binding.pack = NULL;	/* prepare only one side */
			}
		}
	}
	s->build = ExecInitExtraTupleSlot(estate, ExecGetResultType(innerPlanState(css)), &TTSOpsMinimalTuple);
	s->capacity = join_capacity(s->jointype, innerPlan(scan)->plan_width);
	while (max_leaves * LEAF_ROWS < s->capacity)
		max_leaves *= 2;
	s->tree = palloc(sizeof(VexecBox2D) * 2 * max_leaves);
	s->rows = palloc(sizeof(SpatialRow) * s->capacity);
	s->keys = ExecInitExtraTupleSlot(estate, css->ss.ss_ScanTupleSlot->tts_tupleDescriptor, &TTSOpsVirtual);
	memset(s->keys->tts_isnull, true, s->keys->tts_tupleDescriptor->natts * sizeof(bool));
	s->build_key_index = ExecGetResultType(outerPlanState(css))->natts + s->build_key - 1;
	ExecStoreVirtualTuple(s->keys);
	s->tuples = AllocSetContextCreate(CurrentMemoryContext, "spatial join tuples", ALLOCSET_DEFAULT_SIZES);
}

static void
load_build_tuple(SpatialState *s, SpatialRow *row)
{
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
		s->spill_reads++;
		ExecStoreMinimalTuple(tuple, s->build, true);
	}
}

static TupleTableSlot *
spatial_tuple(SpatialState *s, TupleTableSlot *probe)
{
	CustomScanState *css = &s->css;
	TupleTableSlot *scan = css->ss.ss_ScanTupleSlot;
	ExprContext *ec = css->ss.ps.ps_ExprContext;
	int nprobe = ExecGetResultType(outerPlanState(css))->natts;

	s->tuples_formed++;
	if (probe)
		slot_getallattrs(probe);
	slot_getallattrs(s->build);
	ExecClearTuple(scan);
	for (int i = 0; i < scan->tts_tupleDescriptor->natts; i++)
	{
		TupleTableSlot *src = i < nprobe ? probe : s->build;
		int			k = i < nprobe ? i : i - nprobe;

		scan->tts_isnull[i] = !src || src->tts_isnull[k];
		scan->tts_values[i] = src ? src->tts_values[k] : (Datum) 0;
	}
	ExecStoreVirtualTuple(scan);
	ec->ecxt_scantuple = scan;
	return scan;
}

static void
load_build_key(SpatialState *s, SpatialRow *row)
{
	TupleTableSlot *keys = s->keys;
	int k = s->build_key_index;

	if (row->spill_key)
	{
		keys->tts_values[k] = PointerGetDatum(row->spill_key);
		keys->tts_isnull[k] = false;
	}
	else
	{
		load_build_tuple(s, row);
		keys->tts_values[k] = slot_getattr(s->build, s->build_key, &keys->tts_isnull[k]);
	}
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
			SpatialRow *row = &s->rows[s->hits[s->next_hit++]];

			bool decided = false;
			bool match = false;
			bool key_loaded = false;

			if (row->matched && s->jointype != JOIN_LEFT)
				continue;
			if (row->visits_to_prepare && --row->visits_to_prepare == 0 &&
				s->prepare_budget > ALLOCSET_SMALL_INITSIZE && s->undecided < MAX_UNDECIDED)
			{
				load_build_key(s, row);
				key_loaded = true;
				prepare_build_row(s, row, s->keys->tts_values[s->build_key_index]);
				if (!row->test && s->prepare_build && !s->prepared_tests)
					s->undecided++;
			}
			if ((row->test || s->probe_test) && s->undecided < MAX_UNDECIDED)
			{
				int k;
				VexecPreparedPredicate test;
				void *state;

				if (row->test)
				{
					k = s->probe_key - 1;
					test = row->test;
					state = row->prepared;
				}
				else
				{
					load_build_key(s, row);
					key_loaded = true;
					k = s->build_key_index;
					test = s->probe_test;
					state = s->probe_state;
				}
				old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
				decided = !s->keys->tts_isnull[k] && test(state, s->keys->tts_values[k], &match);
				MemoryContextSwitchTo(old);
				if (decided)
				{
					s->prepared_tests++;
					if (!match)
						continue;
				}
				else if ((s->prepare_build || s->prepare_probe) && !s->prepared_tests)
					s->undecided++;
			}
			if (!decided)
			{
				if (!key_loaded)
					load_build_key(s, row);
				key_loaded = true;
				if (row->spill_key)
					s->spill_key_tests++;
				ec->ecxt_scantuple = s->keys;
				s->exact_tests++;
				match = ExecQual(css->ss.ps.qual, ec);
			}
			if (match)
			{
				/* LEFT emits every true pair. Only its unmatched pass uses
				 * the bit. Semi/anti can stop after the first true pair. */
				if (s->jointype == JOIN_LEFT)
					row->matched = true;
				else if (s->jointype != JOIN_INNER)
				{
					row->matched = true;
					if (--s->remaining == 0)
					{
						s->next_hit = s->nhits;
						s->walk_node = s->leaf_offset = 0;
					}
					if (s->jointype == JOIN_ANTI)
						continue;
				}
				if (!key_loaded || row->spill_key)
					load_build_tuple(s, row);
				scan = spatial_tuple(s, s->jointype == JOIN_SEMI ? NULL : s->probe);
				return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) : scan;
			}
			continue;
		}
		if (s->walk_node)
		{
			next_candidates(s);
			continue;
		}
		if (s->emitting)
		{
			while (s->next_unmatched < s->nrows)
			{
				SpatialRow *row = &s->rows[s->next_unmatched++];

				if (row->matched)
					continue;
				load_build_tuple(s, row);
				scan = spatial_tuple(s, NULL);
				return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) : scan;
			}
			s->emitting = false;
		}
		if (!s->block_ready && !load_block(s))
			return NULL;
		if (s->jointype != JOIN_INNER && !s->remaining)
			s->probe = NULL;
		else if (s->nparts)
			s->probe = read_record(s->parts[s->part].probe, &box, s->disk_probe);
		else
			s->probe = ExecProcNode(outerPlanState(css));
		if (TupIsNull(s->probe))
		{
			s->block_ready = false;
			s->emitting = s->jointype == JOIN_ANTI || s->jointype == JOIN_LEFT;
			s->next_unmatched = 0;
			continue;
		}
		s->next_hit = s->nhits = 0;
		s->probe_test = NULL;
		old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
		matchable = s->nparts || probe_bounds(s, s->probe, &box);
		MemoryContextSwitchTo(old);
		if (matchable)
		{
			s->probe_box = box;
			s->walk_node = 1;
			s->keys->tts_values[s->probe_key - 1] = slot_getattr(s->probe, s->probe_key,
				&s->keys->tts_isnull[s->probe_key - 1]);
		}
	}
}

static void
spatial_rescan(CustomScanState *css)
{
	SpatialState *s = (SpatialState *) css;

	close_partitions(s);
	if (s->filter)
		s->filter->nboxes = 0;
	s->emitting = s->block_ready = s->probed = s->build_done = false;
	s->next_hit = s->nhits = s->walk_node = s->leaf_offset = 0;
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
	close_partitions(s);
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

	if (s->jointype == JOIN_ANTI)
		ExplainPropertyText("Join Type", "Anti", es);
	else if (s->jointype == JOIN_LEFT)
		ExplainPropertyText("Join Type", "Left", es);
	else if (s->jointype == JOIN_SEMI)
		ExplainPropertyText("Join Type", "Semi", es);
	if (es->analyze)
	{
		ExplainPropertyUInteger("Build Blocks", NULL, s->blocks_built, es);
		if (s->filter && s->filter->skipped)
			ExplainPropertyUInteger("Spatial Probe Units Skipped", NULL, s->filter->skipped, es);
		if (s->partition_count)
		{
			ExplainPropertyUInteger("Spatial Partitions", NULL, s->partition_count, es);
			ExplainPropertyUInteger("Routed Probe Tuples", NULL, s->routed_probes, es);
		}
#ifdef VEXEC_SPATIAL_GRID
		if (s->grid_blocks)
			ExplainPropertyUInteger("Grid Blocks", NULL, s->grid_blocks, es);
#endif
		ExplainPropertyUInteger("Box Candidates", NULL, s->candidates, es);
		ExplainPropertyUInteger("Candidate Batches", NULL, s->candidate_batches, es);
		ExplainPropertyUInteger("Joined Tuples Formed", NULL, s->tuples_formed, es);
		ExplainPropertyUInteger("Spilled Rows", NULL, s->spilled_rows, es);
		if (s->spilled_rows)
		{
			ExplainPropertyUInteger("Spilled Key Rechecks", NULL, s->spill_key_tests, es);
			ExplainPropertyUInteger("Spill Payload Reads", NULL, s->spill_reads, es);
		}
		if (s->prepared_tests)
			ExplainPropertyUInteger("Prepared Predicate Tests", NULL, s->prepared_tests, es);
		if (s->prepared_probes)
			ExplainPropertyUInteger("Prepared Probe Rows", NULL, s->prepared_probes, es);
		if (s->cached_probes)
			ExplainPropertyUInteger("Detoasted Probe Rows", NULL, s->cached_probes, es);
		if (s->prepared_rows)
		{
			ExplainPropertyUInteger("Prepared Build Rows", NULL, s->prepared_rows, es);
			ExplainPropertyUInteger("Prepared Bytes", NULL, s->prepared_bytes, es);
		}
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

static void
spatial_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const SpatialState *s = (const SpatialState *) ps;

	attrs->add_int(attrs, "vexec.spatial.join.build_blocks", s->blocks_built);
	attrs->add_int(attrs, "vexec.spatial.join.box_candidates", s->candidates);
	attrs->add_int(attrs, "vexec.spatial.join.candidate_batches", s->candidate_batches);
	attrs->add_int(attrs, "vexec.spatial.join.joined_tuples", s->tuples_formed);
	attrs->add_int(attrs, "vexec.spatial.join.prepared_tests", s->prepared_tests);
	attrs->add_int(attrs, "vexec.spatial.join.exact_tests", s->exact_tests);
	attrs->add_int(attrs, "vexec.spatial.join.spilled_rows", s->spilled_rows);
}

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

typedef struct ExtentState
{
	CustomScanState css;
	VexecJoinBoxReader reader;
	AttrNumber polygon_key, point_key;
	VexecBox2D bounds;
	bool ready, have_points;
	uint64 skipped;
	Relation heap, index;
	IndexScanDesc index_scan;
	TupleTableSlot *heap_slot;
	List *attrs;
	Oid envelope, overlap;
	StrategyNumber strategy;
	bool use_index;
	uint64 index_searches;
	MemoryContext search_context;
} ExtentState;

static void
extent_begin(CustomScanState *css, EState *estate, int flags)
{
	ExtentState *s = (ExtentState *) css;
	CustomScan *plan = (CustomScan *) css->ss.ps.plan;

	outerPlanState(css) = ExecInitNode(outerPlan(plan), estate, flags);
	innerPlanState(css) = ExecInitNode(innerPlan(plan), estate, flags);
	s->reader = box_reader(lsecond_node(FuncExpr, plan->custom_private), NULL);
	s->polygon_key = linitial_int(linitial(plan->custom_private));
	s->point_key = lsecond_int(linitial(plan->custom_private));
	if (list_length(plan->custom_private) == 5 && s->reader)
	{
		FuncExpr *f = lsecond_node(FuncExpr, plan->custom_private);
		List *index = lfourth(plan->custom_private);
		VexecDeclared bound;

		if (vexec_declared_find(f->funcid, &bound) && bound.pack->minor >= 6 &&
			VEXEC_KERNEL_PACK_HAS(bound.pack, extent_envelope) && bound.pack->extent_envelope)
			s->envelope = bound.pack->extent_envelope(exprType(linitial(f->args)));
		if (OidIsValid(s->envelope))
		{
			const VexecSourceRoutine *src;
			const char *how;

			s->heap = table_open(linitial_oid(index), NoLock);
			s->index = index_open(lsecond_oid(index), AccessShareLock);
			s->heap_slot = table_slot_create(s->heap, &estate->es_tupleTable);
			s->overlap = lthird_oid(index);
			s->strategy = lfourth_oid(index);
			s->attrs = llast(plan->custom_private);
			src = vexec_source_for(s->heap, &how);
			if (src && VEXEC_SOURCE_HAS(src, fetch_columns))
			{
				Bitmapset *needed = NULL;
				AttrNumber *attrs = palloc(sizeof(AttrNumber) * list_length(s->attrs));
				ListCell *lc;
				int n = 0, i = -1;

				foreach(lc, s->attrs)
					needed = bms_add_member(needed, lfirst_int(lc));
				while ((i = bms_next_member(needed, i)) >= 0)
					attrs[n++] = i;
				src->fetch_columns(s->heap, s->heap_slot, n, attrs);
				bms_free(needed);
				pfree(attrs);
			}
			s->search_context = AllocSetContextCreate(estate->es_query_cxt,
													  "spatial extent index key", ALLOCSET_SMALL_SIZES);
		}
	}
}

static bool
extent_box(ExtentState *s, Datum value, bool isnull, VexecBox2D *box)
{
	if (isnull)
		return false;
	if (!s->reader || !s->reader(value, box))
		*box = (VexecBox2D){-INFINITY, INFINITY, -INFINITY, INFINITY};
	return box->xmin <= box->xmax && box->ymin <= box->ymax;
}

static void
include_point(ExtentState *s, Datum value, bool isnull)
{
	VexecBox2D box;

	if (extent_box(s, value, isnull, &box))
	{
		s->bounds = s->have_points ? box_union(s->bounds, box) : box;
		s->have_points = true;
	}
}

static void
collect_extent(ExtentState *s)
{
	PlanState *points = innerPlanState(&s->css);
	ExprContext *ec = s->css.ss.ps.ps_ExprContext;
	bool isnull;
	Datum point;

	if (vexec_is_vector_state(points) && vexec_node_batchable((VexecNode *) points))
	{
		VexecNode *child = (VexecNode *) points;
		VexecBatch *batch;

		while ((batch = vexec_next_batch(points)) != NULL)
		{
			MemoryContext old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);

			for (int i = 0; i < batch->nrows; i++)
			{
				if ((child->redo && vexec_bit(child->redo, i)) ||
					(child->child_redo && vexec_bit(child->child_redo, i)))
				{
					TupleTableSlot *slot = vexec_resolve_row(child, i);

					if (!slot)
						continue;
					point = slot_getattr(slot, s->point_key, &isnull);
				}
				else if (!batch->selection || vexec_bit(batch->selection, i))
					point = vexec_vec_datum(batch, &batch->cols[s->point_key - 1], i, &isnull);
				else
					continue;
				include_point(s, point, isnull);
			}
			MemoryContextSwitchTo(old);
			ResetExprContext(ec);
		}
	}
	else
	{
		for (;;)
		{
			TupleTableSlot *slot = ExecProcNode(points);
			MemoryContext old;

			if (TupIsNull(slot))
				break;
			CHECK_FOR_INTERRUPTS();
			old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
			point = slot_getattr(slot, s->point_key, &isnull);
			include_point(s, point, isnull);
			MemoryContextSwitchTo(old);
			ResetExprContext(ec);
		}
	}
}

static TupleTableSlot *
extent_exec(CustomScanState *css)
{
	ExtentState *s = (ExtentState *) css;
	ExprContext *ec = css->ss.ps.ps_ExprContext;
	TupleTableSlot *slot;
	VexecBox2D box;

	if (!s->ready)
	{
		collect_extent(s);
		/* Unknown boxes widen the union to infinity. Keep the sequential
		 * path in that case, just as when the pack binding is unavailable. */
		if (s->index && s->have_points && isfinite(s->bounds.xmin) && isfinite(s->bounds.xmax) &&
			isfinite(s->bounds.ymin) && isfinite(s->bounds.ymax))
		{
			MemoryContext old = MemoryContextSwitchTo(s->search_context);
			ScanKeyData key;
			Datum extent = OidFunctionCall5(s->envelope,
				Float8GetDatum(s->bounds.xmin), Float8GetDatum(s->bounds.ymin),
				Float8GetDatum(s->bounds.xmax), Float8GetDatum(s->bounds.ymax), Int32GetDatum(0));

			ScanKeyInit(&key, 1, s->strategy, s->overlap, extent);
			s->index_scan = index_beginscan(s->heap, s->index, css->ss.ps.state->es_snapshot,
											NULL, 1, 0, SO_NONE);
			index_rescan(s->index_scan, &key, 1, NULL, 0);
			s->index_searches++;
			s->use_index = true;
			MemoryContextSwitchTo(old);
		}
		s->ready = true;
	}
	while (s->have_points)
	{
		MemoryContext old;
		bool match, isnull;
		Datum polygon;

		if (s->use_index)
		{
			ListCell *lc;
			int i = 0;

			if (!index_getnext_slot(s->index_scan, ForwardScanDirection, s->heap_slot))
				break;
			slot = ExecClearTuple(css->ss.ss_ScanTupleSlot);
			foreach(lc, s->attrs)
			{
				slot->tts_values[i] = slot_getattr(s->heap_slot, lfirst_int(lc), &slot->tts_isnull[i]);
				i++;
			}
			ExecStoreVirtualTuple(slot);
		}
		else
			slot = ExecProcNode(outerPlanState(css));
		if (TupIsNull(slot))
			break;
		CHECK_FOR_INTERRUPTS();
		ResetExprContext(ec);
		old = MemoryContextSwitchTo(ec->ecxt_per_tuple_memory);
		polygon = slot_getattr(slot, s->polygon_key, &isnull);
		match = extent_box(s, polygon, isnull, &box) && overlaps(&s->bounds, &box);
		MemoryContextSwitchTo(old);
		if (match)
		{
			ec->ecxt_scantuple = s->use_index ? slot : ExecCopySlot(css->ss.ss_ScanTupleSlot, slot);
			return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) :
				css->ss.ss_ScanTupleSlot;
		}
		s->skipped++;
	}
	return NULL;
}

static void
extent_rescan(CustomScanState *css)
{
	ExtentState *s = (ExtentState *) css;

	if (s->index_scan)
	{
		index_endscan(s->index_scan);
		s->index_scan = NULL;
		ExecClearTuple(s->heap_slot);
		MemoryContextReset(s->search_context);
	}
	s->use_index = s->have_points = s->ready = false;
	if (!innerPlanState(css)->chgParam)
		ExecReScan(innerPlanState(css));
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static void
extent_end(CustomScanState *css)
{
	ExtentState *s = (ExtentState *) css;

	if (s->index_scan)
		index_endscan(s->index_scan);
	if (s->index)
	{
		ExecClearTuple(s->heap_slot);
		index_close(s->index, AccessShareLock);
		table_close(s->heap, NoLock);
		MemoryContextDelete(s->search_context);
	}
	ExecEndNode(outerPlanState(css));
	ExecEndNode(innerPlanState(css));
}

static void
extent_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	ExtentState *s = (ExtentState *) css;

	if (s->index)
	{
		ExplainPropertyText("Extent Index", RelationGetRelationName(s->index), es);
		if (es->analyze)
			ExplainPropertyUInteger("Extent Index Searches", NULL, s->index_searches, es);
	}
	if (es->analyze)
	{
		CustomScan *plan = (CustomScan *) css->ss.ps.plan;

		ExplainPropertyUInteger(boolVal(lthird(plan->custom_private)) ?
								"Rows Outside Probe Extent" : "Rows Outside Point Extent", NULL, s->skipped, es);
	}
}

static const CustomExecMethods extent_exec_methods = {
	.CustomName = "SpatialExtentFilter",
	.BeginCustomScan = extent_begin, .ExecCustomScan = extent_exec,
	.ReScanCustomScan = extent_rescan, .EndCustomScan = extent_end,
	.ExplainCustomScan = extent_explain
};

static void
extent_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	const ExtentState *s = (const ExtentState *) ps;

	attrs->add_int(attrs, "vexec.spatial.extent.rows_skipped", s->skipped);
	attrs->add_int(attrs, "vexec.spatial.extent.index_searches", s->index_searches);
}

static Node *
extent_create(CustomScan *scan)
{
	ExtentState *s = palloc0(sizeof(ExtentState));

	NodeSetTag(s, T_CustomScanState);
	s->css.methods = &extent_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_extent_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "SpatialExtentFilter", .CreateCustomScanState = extent_create
	};

	return &methods;
}

/* Count under the parameterized point index scan, once per polygon row.
 * The final native combining aggregate handles repeated and NULL group keys. */
static Plan *
count_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *target,
		   List *clauses, List *children)
{
	CustomScan *scan = makeNode(CustomScan);
	NestLoop *loop = linitial_node(NestLoop, children);
	Plan *inner = innerPlan(loop);
	TargetEntry *partial = lsecond_node(TargetEntry, target);
	Agg *agg = make_agg(list_make1(makeTargetEntry(copyObject(partial->expr), 1, NULL, false)),
						NIL, AGG_PLAIN, AGGSPLIT_INITIAL_SERIAL, 0, NULL, NULL, NULL,
						NIL, NIL, 1, 0, inner);

	agg->plan.startup_cost = agg->plan.total_cost = inner->total_cost + cpu_operator_cost * inner->plan_rows;
	agg->plan.plan_rows = 1;
	agg->plan.plan_width = sizeof(int64);
	innerPlan(loop) = &agg->plan;
	loop->join.plan.targetlist = copyObject(target);
	loop->join.plan.plan_rows = path->path.rows;
	loop->join.plan.total_cost = path->path.total_cost;
	scan->scan.plan.lefttree = &loop->join.plan;
	scan->scan.plan.targetlist = target;
	scan->custom_scan_tlist = copyObject(target);
	scan->methods = vexec_spatial_count_methods();
	return &scan->scan.plan;
}

static const CustomPathMethods count_path = {
	.CustomName = "SpatialCellCount", .PlanCustomPath = count_plan
};

void
vexec_consider_spatial_count(PlannerInfo *root, RelOptInfo *input, RelOptInfo *output,
							 GroupPathExtraData *extra)
{
	SortGroupClause *group;
	Var *key;
	Aggref *count = NULL;
	ListCell *lc;
	AggClauseCosts final_costs = {0};

	if (list_length(root->processed_groupClause) != 1 || root->parse->groupingSets ||
		extra->havingQual || !(extra->flags & GROUPING_CAN_USE_HASH) ||
		list_length(output->reltarget->exprs) != 2)
		return;
	group = linitial_node(SortGroupClause, root->processed_groupClause);
	key = (Var *) get_sortgroupclause_expr(group, root->processed_tlist);
	if (!IsA(key, Var))
		return;
	foreach(lc, output->reltarget->exprs)
	{
		Expr *e = lfirst(lc);

		if (equal(e, key))
			continue;
		if (!IsA(e, Aggref) || count)
			return;
		count = (Aggref *) e;
	}
	if (!count || count->aggfnoid != F_COUNT_ || !count->aggstar ||
		count->aggfilter || count->aggorder || count->aggdistinct || count->agglevelsup)
		return;
	get_agg_clause_costs(root, AGGSPLIT_FINAL_DESERIAL, &final_costs);
	foreach(lc, input->pathlist)
	{
		NestPath *nest = lfirst(lc);
		CustomPath *outer;
		CustomPath *partial;
		Aggref *state;
		Path *inner;

		if (!IsA(nest, NestPath) || nest->jpath.jointype != JOIN_INNER ||
			nest->jpath.joinrestrictinfo || nest->jpath.path.param_info)
			continue;
		outer = (CustomPath *) nest->jpath.outerjoinpath;
		inner = nest->jpath.innerjoinpath;
		if (!IsA(outer, CustomPath) || outer->methods != &extent_path ||
			outer->path.parent->relid != key->varno || !IsA(inner, IndexPath))
			continue;
		state = copyObject(count);
		mark_partial_aggref(state, AGGSPLIT_INITIAL_SERIAL);
		partial = makeNode(CustomPath);
		partial->path.pathtype = T_CustomScan;
		partial->path.parent = input;
		partial->path.pathtarget = create_empty_pathtarget();
		add_column_to_pathtarget(partial->path.pathtarget, (Expr *) key, group->tleSortGroupRef);
		add_column_to_pathtarget(partial->path.pathtarget, (Expr *) state, 0);
		set_pathtarget_cost_width(root, partial->path.pathtarget);
		partial->path.rows = outer->path.rows;
		partial->path.disabled_nodes = nest->jpath.path.disabled_nodes;
		partial->path.startup_cost = outer->path.startup_cost + inner->total_cost;
		partial->path.total_cost = outer->path.total_cost + outer->path.rows *
			(inner->total_cost + cpu_operator_cost * inner->rows + cpu_tuple_cost);
		partial->custom_paths = list_make1(nest);
		partial->methods = &count_path;
		add_path(output, (Path *) create_agg_path(root, output, &partial->path, output->reltarget,
			AGG_HASHED, AGGSPLIT_FINAL_DESERIAL, root->processed_groupClause, NIL, &final_costs,
			partial->path.rows));
	}
}

static void
count_begin(CustomScanState *css, EState *estate, int flags)
{
	outerPlanState(css) = ExecInitNode(outerPlan(css->ss.ps.plan), estate, flags);
}

static TupleTableSlot *
count_exec(CustomScanState *css)
{
	TupleTableSlot *slot;
	bool isnull;

	/* The inner aggregate also produces a zero for a polygon with no match.
	 * Such a polygon contributed no row to the original inner join. */
	for (;;)
	{
		slot = ExecProcNode(outerPlanState(css));
		if (TupIsNull(slot))
			return NULL;
		if (DatumGetInt64(slot_getattr(slot, 2, &isnull)) != 0)
		{
			css->ss.ps.ps_ExprContext->ecxt_scantuple = slot;
			return css->ss.ps.ps_ProjInfo ? ExecProject(css->ss.ps.ps_ProjInfo) : slot;
		}
	}
}

static void
count_end(CustomScanState *css)
{
	ExecEndNode(outerPlanState(css));
}

static void
count_rescan(CustomScanState *css)
{
	if (!outerPlanState(css)->chgParam)
		ExecReScan(outerPlanState(css));
}

static const CustomExecMethods count_exec_methods = {
	.CustomName = "SpatialCellCount", .BeginCustomScan = count_begin,
	.ExecCustomScan = count_exec, .ReScanCustomScan = count_rescan, .EndCustomScan = count_end
};

static void
count_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	PlanState  *input = outerPlanState(ps);
	double		skipped;

	if (input == NULL || input->instrument == NULL || ps->instrument == NULL)
		return;

	/* Each input tuple is passed through or dropped when its count is zero. */
	skipped = (input->instrument->ntuples + input->instrument->tuplecount) -
		(ps->instrument->ntuples + ps->instrument->tuplecount);
	if (skipped >= 0 && skipped < (double) PG_INT64_MAX)
		attrs->add_int(attrs, "vexec.spatial.cell_count.empty_groups_skipped", (int64) skipped);
}

void
vexec_spatial_report_install(void)
{
	pg_otel_probe_register_node_reporter(&spatial_exec_methods, spatial_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
	pg_otel_probe_register_node_reporter(&extent_exec_methods, extent_report,
										 PG_OTEL_PROBE_ABORT_SAFE);
	pg_otel_probe_register_node_reporter(&count_exec_methods, count_report, 0);
}

static Node *
count_create(CustomScan *scan)
{
	CustomScanState *s = makeNode(CustomScanState);

	s->methods = &count_exec_methods;
	return (Node *) s;
}

const CustomScanMethods *
vexec_spatial_count_methods(void)
{
	static const CustomScanMethods methods = {
		.CustomName = "SpatialCellCount", .CreateCustomScanState = count_create
	};
	return &methods;
}
