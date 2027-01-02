/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * cost.c
 *	  The vector cost model (pg_vector_executor.md §3.3.2).
 *
 * It works in PostgreSQL's cost units, so that a vector path and a row path
 * compare directly in add_path, and ORCA's vector prices sit on the same
 * scale as its others.
 *
 *	- Derived from the row cost.  A vector alternative costs what its row
 *	  counterpart costs, computed by PostgreSQL's own cost functions, with
 *	  vexec.cpu_tuple_factor and vexec.cpu_operator_factor on the work the
 *	  kernels do.  Fallback steps keep the full cpu_operator_cost.  Because
 *	  the row terms are PostgreSQL's own, they align with its costs by
 *	  construction (§6.8's check).
 *	- Columnar sources read only their columns: a registered source's
 *	  estimate gives the bytes of the needed columns after pruning, in place
 *	  of every page.  Heap keeps its page term, plus the transposition of each
 *	  needed column of each row (vexec.convert_cost).
 *	- Crossing between rows and batches is charged where it happens: a
 *	  vector alternative over row inputs pays to transpose their rows, and
 *	  every vector alternative carries the cost of handing its rows to a row
 *	  parent, which a vector parent subtracts.  This is the converter
 *	  discount of Calcite's adapters
 *	  (calcite/core/src/main/java/org/apache/calcite/adapter/jdbc/JdbcToEnumerableConverter.java:88-95).
 *	- Startup: vexec.batch_setup_cost a node.
 *
 * The batch format changes the crossing terms: the PostgreSQL format costs
 * nothing at PostgreSQL's own boundaries, the Arrow format a conversion
 * there.  Until the factors are measured (before V2), both formats are
 * priced alike; the planner records the format it priced (§3.4.4).
 *
 * Bad factors move work between the row and the vector executor; they
 * never change an answer.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/paths.h"
#include "utils/rel.h"
#include "utils/spccache.h"

#include "vexec.h"
#include "exec/exec.h"
#include "plan/plan.h"

/*
 * The share of a partial path's work each participant does, as
 * get_parallel_divisor() (PG19:src/backend/optimizer/path/costsize.c)
 * computes it, which is static there: the workers, and the leader's part
 * where it takes one.
 */
double
vexec_parallel_divisor(Path *path)
{
	double		divisor = path->parallel_workers;

	if (parallel_leader_participation)
	{
		double		leader = 1.0 - (0.3 * path->parallel_workers);

		if (leader > 0)
			divisor += leader;
	}
	return divisor;
}

/*
 * A sequential scan's vector alternative.  rowpath is PostgreSQL's
 * sequential scan of the relation (create_seqscan_path), whose terms are
 * those of cost_seqscan (PG19:src/backend/optimizer/path/costsize.c): a
 * page term, cpu_tuple_cost and the quals a tuple, the target an output
 * row.  source_bytes, when a registered source gave it, replaces the page
 * term with the needed columns' bytes, and source_rows the relation's
 * tuples in the CPU terms with the rows its pruning leaves (VC13): a
 * MergeTree scan of a key's range reads its granules, not the table.  For
 * a partial path (V4) the CPU terms are divided among the participants as
 * cost_seqscan divides them, and the page term is not, and its rows are
 * each participant's.
 */
void
vexec_cost_scan(PlannerInfo *root, RelOptInfo *rel, Path *rowpath,
				const VexecSteps *quals, const VexecSteps *target,
				int ncols_in, int ncols_out, double source_rows, double source_bytes,
				VexecCost *cost)
{
	double		tuples = source_rows >= 0 ? source_rows : rel->tuples;
	double		rows = rowpath->rows;
	double		divisor = rowpath->parallel_workers > 0 ? vexec_parallel_divisor(rowpath) : 1.0;
	Cost		qual_total = rel->baserestrictcost.per_tuple;
	Cost		qual_kernel = Min(quals->kernel_cost, qual_total);
	Cost		target_total = rowpath->pathtarget->cost.per_tuple;
	Cost		target_kernel = Min(target->kernel_cost, target_total);
	Cost		row_cpu;
	Cost		disk;
	Cost		cpu;

	memset(cost, 0, sizeof(VexecCost));
	cost->row_startup = rowpath->startup_cost;
	cost->row_total = rowpath->total_cost;
	cost->rows = rows;

	row_cpu = (cpu_tuple_cost + qual_total) * rel->tuples / divisor + target_total * rows;
	disk = Max(rowpath->total_cost - rowpath->startup_cost - row_cpu, 0);
	if (source_bytes >= 0)
	{
		double		spc_seq_page_cost;

		get_tablespace_page_costs(rel->reltablespace, NULL, &spc_seq_page_cost);
		disk = spc_seq_page_cost * ceil(source_bytes / BLCKSZ);
	}

	/* A lazy filter still loads and evaluates each input row through the
	 * row executor. Batching its transport does not save that tuple work. */
	cpu = (cpu_tuple_cost * (quals->lazy ? 1.0 : vexec_cpu_tuple_factor) +
		   qual_kernel * vexec_cpu_operator_factor + (qual_total - qual_kernel)) * tuples / divisor +
		(target_kernel * vexec_cpu_operator_factor + (target_total - target_kernel)) * rows;
	if (quals->lazy)
		cpu += cpu_operator_cost * quals->lazy * tuples / divisor;

	/* the slot path and heap: each needed column of each row, transposed */
	cost->convert_in = source_bytes >= 0 ? 0 : vexec_convert_cost * ncols_in * tuples / divisor;
	cost->rowout = vexec_convert_cost * ncols_out * rows;
	cost->startup = rowpath->startup_cost + vexec_batch_setup_cost;
	cost->total = cost->startup + disk + cpu + cost->convert_in + cost->rowout;
}

/*
 * W13 (§3.27): a VecScan whose units the device reads itself (exec/vecscan.c),
 * its quals the units' filter: the vector CPU's work of each row -- its
 * tuple and its quals, at vexec.cpu_tuple_factor and
 * vexec.cpu_operator_factor, as vexec_cost_scan() prices a VecScan's -- at
 * vexec.gpu_operator_factor, as a VecAgg the device takes is priced
 * (vexec_cost_agg_device()); the units' bytes the device reads, as
 * units_input() prices them, and the rows it keeps back over the bus, each
 * made a batch's row here and handed out.  Its start is all of it but the
 * rows' making: the device hands back its rows once it has read every unit.
 * ClickBench's Q19 took 6.9 ms so on mergetree, its column kept, where 16
 * workers took 17.5; on Parquet 6.8, where they took 127.
 */
void
vexec_cost_scan_device(PlannerInfo *root, RelOptInfo *rel, double bytes, double rows,
					   int ncols_out, double width_out, VexecCost *cost)
{
	Cost		own = (cpu_tuple_cost * vexec_cpu_tuple_factor +
					   rel->baserestrictcost.per_tuple * vexec_cpu_operator_factor) * rel->tuples;

	(void) root;
	memset(cost, 0, sizeof(VexecCost));
	cost->rows = rows;
	cost->rowout = vexec_convert_cost * Max(ncols_out, 1) * rows;
	cost->startup = vexec_batch_setup_cost + vexec_gpu_setup_cost +
		vexec_gpu_transfer_cost * (bytes + rows * Max(width_out, 8)) + vexec_gpu_operator_factor * own;
	cost->total = cost->startup + cpu_tuple_cost * rows + cost->rowout;
	cost->row_startup = cost->startup;
	cost->row_total = cost->total;
}

/*
 * A bitmap heap scan's vector alternative (H9).  rowpath is PostgreSQL's
 * bitmap heap path (cost_bitmap_heap_scan): the bitmap's index scans, the
 * pages it fetches, cpu_tuple_cost and the quals a fetched tuple, the
 * target an output row.  The vector alternative fetches the same pages;
 * its rows' tuple cost and its kernels' share of the quals and the target
 * take the vector factors, each fetched row's columns are transposed, and
 * its rows are handed out.  The tuples fetched are not on the path, so the
 * output rows stand for them: an estimate until measured.
 */
void
vexec_cost_bitmapscan(PlannerInfo *root, RelOptInfo *rel, Path *rowpath,
					  const VexecSteps *quals, const VexecSteps *target, VexecCost *cost)
{
	double		rows = rowpath->rows;
	Cost		qual_total = rel->baserestrictcost.per_tuple;
	Cost		qual_kernel = Min(quals->kernel_cost, qual_total);
	Cost		target_total = rowpath->pathtarget->cost.per_tuple;
	Cost		target_kernel = Min(target->kernel_cost, target_total);
	Cost		save;

	(void) root;
	memset(cost, 0, sizeof(VexecCost));
	cost->row_startup = rowpath->startup_cost;
	cost->row_total = rowpath->total_cost;
	cost->rows = rows;
	save = ((quals->lazy ? 0 : 1.0 - vexec_cpu_tuple_factor) * cpu_tuple_cost +
			(1.0 - vexec_cpu_operator_factor) * qual_kernel +
			(1.0 - vexec_cpu_operator_factor) * target_kernel) * rows;
	cost->convert_in = vexec_convert_cost * Max(list_length(rel->reltarget->exprs), 1) * rows;
	cost->rowout = vexec_convert_cost * Max(list_length(rel->reltarget->exprs), 1) * rows;
	cost->startup = rowpath->startup_cost + vexec_batch_setup_cost;
	cost->total = Max(rowpath->total_cost - save, rowpath->startup_cost) +
		vexec_batch_setup_cost + cost->convert_in + cost->rowout;
	if (quals->lazy)
		cost->total += cpu_operator_cost * quals->lazy * rows;
}

/* Columns a path hands its parent. */
static int
path_width_cols(Path *path)
{
	return Max(list_length(path->pathtarget->exprs), 1);
}

/*
 * What a vector path's cost carries for handing its rows to a row parent
 * (vexec_cost_scan()'s rowout), which a vector parent reading its batches
 * gives back (vexec_cost_sort()'s convert_in).
 */
Cost
vexec_cost_rowout(Path *path)
{
	return vexec_convert_cost * path_width_cols(path) * path->rows;
}

/* An external column source pays its own transport and decoding costs.
 * It needs no slot packing by this consumer, and has no vexec row output
 * charge to refund. Only our own batch paths carry that charge. */
static Cost
input_conversion(PlannerInfo *root, Path *path, bool vector, bool batch_allowed)
{
	Cost		packing = vexec_cost_rowout(path);

	if (vector && !vexec_scan_path_row_output(path))
		return -packing;
	if (!vector && batch_allowed && vexec_custom_batch_path(root, path))
		return 0;
	return packing;
}

/*
 * final_cost_hashjoin() charges cpu_tuple_cost for tuples passing the hash
 * clauses.  Its estimate can be smaller than the join relation's row
 * estimate, especially when the latter describes a multiway join.  Use
 * the same estimate as core (approx_tuple_count), including its early-stop
 * cases, to bound the credit for emitting output tuples.
 */
static double
hash_join_tuple_count(PlannerInfo *root, HashPath *path,
					  const JoinPathExtraData *extra)
{
	Path	   *outer = path->jpath.outerjoinpath;
	Path	   *inner = path->jpath.innerjoinpath;
	SpecialJoinInfo sjinfo;
	Selectivity selectivity = 1.0;

	if (path->jpath.jointype == JOIN_SEMI || path->jpath.jointype == JOIN_ANTI ||
		extra->inner_unique)
	{
		double		matched = rint(outer->rows * extra->semifactors.outer_match_frac);

		return path->jpath.jointype == JOIN_ANTI ? outer->rows - matched : matched;
	}
	init_dummy_sjinfo(&sjinfo, outer->parent->relids, inner->parent->relids);
	foreach_ptr(Node, clause, path->path_hashclauses)
		selectivity *= clause_selectivity(root, clause, 0, JOIN_INNER, &sjinfo);
	return clamp_row_est(selectivity * outer->rows * inner->rows);
}

/*
 * A hash join's vector alternative.  rowpath is PostgreSQL's HashPath for
 * the same inputs (initial_cost_hashjoin, final_cost_hashjoin): a
 * cpu_operator_cost a hash clause and a cpu_tuple_cost an inner row to
 * build, a cpu_operator_cost a hash clause an outer row to probe, and a
 * cpu_tuple_cost an output row.  The kernels' share of the hashing, and the
 * tuple costs, take the vector factors.  A row input's rows are
 * transposed; a vector input's batches are read as they are, and the
 * handing out of its rows that its cost carries is saved.
 */
void
vexec_cost_hashjoin(PlannerInfo *root, Path *rowpath, Path *outer, Path *inner,
					int nclauses, int nclauses_kernel, bool outer_vector, bool inner_vector,
					const JoinPathExtraData *extra, VexecCost *cost)
{
	double		save_op = (1.0 - vexec_cpu_operator_factor) * cpu_operator_cost * nclauses_kernel;
	double		save_tuple = (1.0 - vexec_cpu_tuple_factor) * cpu_tuple_cost;
	Cost		conv_outer;
	Cost		conv_inner;
	Cost		save_startup;
	Cost		save_run;
	double		hash_rows;
	JoinType	jointype = castNode(HashPath, rowpath)->jpath.jointype;

	memset(cost, 0, sizeof(VexecCost));
	cost->row_startup = rowpath->startup_cost;
	cost->row_total = rowpath->total_cost;
	cost->rows = rowpath->rows;

	save_startup = (save_op + save_tuple) * inner->rows;
	hash_rows = hash_join_tuple_count(root, castNode(HashPath, rowpath), extra);
	/* An index-only probe has already paid for handing out every row.
	 * A left join can emit the preserved rows as batches even when they
	 * miss the hash table. Credit that work up to the probe cardinality,
	 * since core's match estimate omits null-extended tuples. */
	if (jointype == JOIN_LEFT && outer->pathtype == T_IndexOnlyScan)
		hash_rows = Max(hash_rows, outer->rows);
	save_run = save_op * outer->rows + save_tuple * Min(rowpath->rows, hash_rows);
	/* A vector scan with a lazy qual/target returns slots, not batches.
	 * Its row output is already charged in the child; add the parent's
	 * packing cost instead of subtracting a boundary that still happens. */
	conv_outer = input_conversion(root, outer, outer_vector,
								  !rowpath->parallel_aware && vexec_batch_probe_allowed(root));
	conv_inner = input_conversion(root, inner, inner_vector, !rowpath->parallel_aware);

	cost->convert_in = conv_outer + conv_inner;
	cost->rowout = vexec_convert_cost * path_width_cols(rowpath) * rowpath->rows;
	cost->startup = rowpath->startup_cost - save_startup + vexec_batch_setup_cost + conv_inner;
	cost->total = rowpath->total_cost - save_startup - save_run + vexec_batch_setup_cost +
		cost->convert_in + cost->rowout;
	/* PostgreSQL priced its own hash table. When that fits but the vector
	 * table does not, grace partitioning writes and reads both inputs.
	 * A private parallel build takes the full inner in every worker. */
	if (IsA(rowpath, HashPath) && ((HashPath *) rowpath)->num_batches == 1 &&
		vexec_hash_build_bytes(inner->rows, inner->pathtarget->width,
							   list_length(inner->pathtarget->exprs), nclauses) > get_hash_memory_limit())
	{
		double build_pages = ceil(inner->rows * (inner->pathtarget->width +
												SizeofMinimalTupleHeader + sizeof(uint32)) / BLCKSZ);
		double probe_pages = ceil(outer->rows * (outer->pathtarget->width +
													SizeofMinimalTupleHeader + sizeof(uint32)) / BLCKSZ);

		cost->startup += seq_page_cost * (build_pages + probe_pages);
		cost->total += 2 * seq_page_cost * (build_pages + probe_pages);
	}

}

/*
 * An aggregation's vector alternative, plain or hashed.  rowpath is
 * PostgreSQL's AggPath over the same input (cost_agg): a cpu_operator_cost
 * a grouping column an input row to hash, the transition functions an
 * input row, a cpu_tuple_cost a group.  The kernels' share of the hashing
 * and of the transitions take the operator factor -- aggregates without a
 * vector transition call theirs through fmgr, row by row, at full cost --
 * and the groups the tuple factor.
 */
void
vexec_cost_agg(PlannerInfo *root, Path *rowpath, Path *input, bool input_vector,
			   int ngroupcols, int ngroupcols_kernel, int naggs_kernel,
			   double numgroups, VexecCost *cost)
{
	double		save_hash = (1.0 - vexec_cpu_operator_factor) * cpu_operator_cost *
		ngroupcols_kernel * input->rows;
	double		save_trans = (1.0 - vexec_cpu_operator_factor) * cpu_operator_cost *
		naggs_kernel * input->rows;
	double		save_groups = (1.0 - vexec_cpu_tuple_factor) * cpu_tuple_cost * numgroups;
	AggPath    *agg = IsA(rowpath, AggPath) ? (AggPath *) rowpath : NULL;

	(void) ngroupcols;
	memset(cost, 0, sizeof(VexecCost));
	cost->row_startup = rowpath->startup_cost;
	cost->row_total = rowpath->total_cost;
	cost->rows = rowpath->rows;

	/*
	 * Rows in are transposed; a vector child's batches are read as they are,
	 * and the handing out of its rows that its cost carries is saved.
	 */
	cost->convert_in = input_conversion(root, input, input_vector,
										 agg && agg->aggsplit == AGGSPLIT_SIMPLE &&
										 (agg->aggstrategy == AGG_PLAIN || agg->aggstrategy == AGG_HASHED));
	cost->rowout = vexec_convert_cost * path_width_cols(rowpath) * rowpath->rows;
	cost->startup = rowpath->startup_cost - save_hash - save_trans +
		vexec_batch_setup_cost + cost->convert_in;
	cost->total = rowpath->total_cost - save_hash - save_trans - save_groups +
		vexec_batch_setup_cost + cost->convert_in + cost->rowout;
}

/*
 * VecAgg's device strategy (§3.11, "Planned, then decided at the node's
 * start"; V8b, V8e): its own cost past the CPU strategy's input -- a task's
 * start, vexec.gpu_setup_cost; the bytes that cross the bus, or that the
 * device reads, and the groups' back, vexec.gpu_transfer_cost a byte; and
 * the device's hashing and transitions, vexec.gpu_operator_factor of the
 * CPU strategy's own (cpu).  agg.c sets it beside the CPU strategy's.
 */
Cost
vexec_cost_agg_device(Cost cpu, double bytes, double group_bytes)
{
	return vexec_gpu_setup_cost + vexec_gpu_transfer_cost * (bytes + group_bytes) +
		vexec_gpu_operator_factor * cpu;
}

/*
 * A sort's vector alternative.  It sorts through PostgreSQL's tuplesort,
 * as the row Sort does, so rowpath -- PostgreSQL's SortPath over the same
 * input, bounded as the VecSort is (cost_sort) -- gives its sorting; its
 * gain is the island it keeps whole (§3.8), which shows as the crossings
 * its parent and its child no longer pay: a vector input's batches are read
 * as they are, and the handing out of its rows that its cost carries is
 * saved.
 */
void
vexec_cost_sort(PlannerInfo *root, Path *rowpath, Path *input, bool input_vector,
				VexecCost *cost)
{
	memset(cost, 0, sizeof(VexecCost));
	cost->row_startup = rowpath->startup_cost;
	cost->row_total = rowpath->total_cost;
	cost->rows = rowpath->rows;

	cost->convert_in = input_conversion(root, input, input_vector, true);
	cost->rowout = vexec_convert_cost * path_width_cols(rowpath) * rowpath->rows;
	cost->startup = rowpath->startup_cost + vexec_batch_setup_cost + cost->convert_in;
	cost->total = rowpath->total_cost + vexec_batch_setup_cost + cost->convert_in + cost->rowout;
}

/*
 * Like cost_sort(), price the blocking work at startup and extraction at
 * cpu_operator_cost per row. Hash and store every row, then sort partitions
 * of the estimated average size. A row child already supplies slots.
 */
void
vexec_cost_hash_window(SortPath *sort, WindowClause *wc, double groups, VexecCost *cost)
{
	Path	   *input = sort->subpath;
	double		rows = Max(input->rows, 1.0);
	int			nkeys = list_length(wc->partitionClause);
	int			norder = list_length(wc->orderClause);
	double		bytes = rows * (MAXALIGN(input->pathtarget->width) + MAXALIGN(SizeofMinimalTupleHeader));
	/* Row arrays double as partitions grow. Allow for unused capacity. */
	double		slots = Max(1.5 * rows, groups * VEXEC_WINDOW_INITIAL_ROWS);
	double		memory = bytes + slots * sizeof(MinimalTuple) +
		groups * (128 + nkeys * sizeof(Datum));
	double		limit = get_hash_memory_limit();
	Cost		hash = rows * (cpu_tuple_cost + nkeys * cpu_operator_cost);
	Cost		order = 0;
	Cost		local = hash + groups * cpu_tuple_cost;

	memset(cost, 0, sizeof(*cost));
	/* sort_part() also deforms each stored tuple and extracts its keys. */
	if (!nkeys)
		/* Two linear passes over a single int2 key and its bucket offsets. */
		order = cpu_operator_cost * (2 * rows + 65537);
	else if (norder > 0)
		order = cpu_operator_cost * rows * (1 + norder + 2 * log2(rows / groups));
	if (memory > limit)
	{
		/* Each pass writes and re-reads the rows, hashing them again.
		 * A partition too large on its own reaches the final tuplesort. */
		double		passes = ceil(log2(memory / limit) / VEXEC_WINDOW_FILE_BITS);

		if (memory / groups > limit || passes > VEXEC_WINDOW_MAX_DEPTH)
		{
			passes = VEXEC_WINDOW_MAX_DEPTH;
			order = sort->path.startup_cost - input->total_cost;
		}
		local += passes * (hash + 2 * seq_page_cost * ceil(bytes / BLCKSZ));
	}
	cost->rows = input->rows;
	cost->row_startup = sort->path.startup_cost;
	cost->row_total = sort->path.total_cost;
	if (vexec_is_vector_path(input) && !vexec_scan_path_row_output(input))
		cost->convert_in = -Min(vexec_cost_rowout(input), input->total_cost - input->startup_cost);
	cost->startup = input->total_cost + cost->convert_in + vexec_batch_setup_cost + local + order;
	cost->total = cost->startup + (sort->path.total_cost - sort->path.startup_cost);
}

/*
 * C3 (§3.19): a bounded VecSort over a VecAgg that finalizes, which keeps
 * the bound's best groups inside (vexec_agg_set_topn()): every qualifying
 * group is ranked, and only the winners are fully projected and handed up.
 * So the sort's cost, PostgreSQL's over every group, gives back a
 * tuple's cost and the cost of projecting non-key expressions for each
 * group past the bound. The rank keys are evaluated before that decision.
 * W2 (§3.26): a VecAgg the device takes ranks its answer there, by the sort's
 * keys where it orders them as PostgreSQL does -- a count, a sum, a key,
 * which ClickBench's groupings sort by: the groups past the bound cross no
 * bus, and none is compared on the CPU -- the bounded sort's comparisons,
 * which C3's heap makes for every group -- (agg.c's price, W3).
 */
void
vexec_cost_topn(PlannerInfo *root, VexecCost *cost, Path *input, List *keys,
			   int64 bound)
{
	double		skipped = Max(input->rows - (double) bound, 0);
	Cost		projection = 0;
	Cost		save;

	foreach_ptr(Node, expr, input->pathtarget->exprs)
	{
		QualCost	expr_cost;

		if (keys == NIL)
			break;
		if (list_member(keys, expr))
			continue;
		cost_qual_eval_node(&expr_cost, expr, root);
		projection += expr_cost.per_tuple;
	}
	save = skipped * (cpu_tuple_cost + projection);
	if (vexec_agg_path_device(input))
		save += skipped * (2.0 * cpu_operator_cost * log2(2.0 * Max((double) bound, 1.0)) +
						   vexec_gpu_transfer_cost * Max(input->pathtarget->width, 8));

	cost->startup = Max(cost->startup - save, 0);
	cost->total = Max(cost->total - save, cost->startup);
}

/*
 * A Sort ORCA's translator built, priced as a row Sort and as VecSort in
 * PostgreSQL's units: the same sort, its rows transposed in from a row
 * child, read as they are from a vector one, and handed out.  ORCA's
 * choices are its own until V5; in auto mode its Sort becomes VecSort where
 * this prices it lower: over a vector child.
 */
void
vexec_cost_plan_sort(Plan *sort, bool input_vector, VexecCost *cost)
{
	Plan	   *input = sort->lefttree;
	double		in_rows = input ? Max(input->plan_rows, 1) : 1;
	double		rows = Max(sort->plan_rows, 1);
	int			in_cols = input ? Max(list_length(input->targetlist), 1) : 1;
	Cost		sorting = Max(sort->total_cost - (input ? input->total_cost : 0), 0);

	memset(cost, 0, sizeof(VexecCost));
	cost->rows = rows;
	cost->row_startup = sorting;
	cost->row_total = sorting;
	cost->convert_in = vexec_convert_cost * in_cols * in_rows * (input_vector ? -1 : 1);
	cost->rowout = vexec_convert_cost * Max(list_length(sort->targetlist), 1) * rows;
	cost->startup = vexec_batch_setup_cost + sorting + cost->convert_in;
	cost->total = cost->startup + cost->rowout;
}

/*
 * A scan ORCA's translator built, priced as a row scan and as a vector scan
 * in PostgreSQL's units: the table's pages, its tuples, and the oracle's
 * counts of the quals' and the target's steps, at cpu_operator_cost a step,
 * a kernel step's scaled by vexec.cpu_operator_factor.
 * ORCA's own costs are in its units, and its choices in V1 are its own; in
 * auto mode its scan becomes a vector scan where this prices it lower (V5's
 * CCostModelVec prices vector operators inside ORCA's search).
 */
void
vexec_cost_plan_scan(Relation rel, const VexecSteps *quals, const VexecSteps *target,
					 int ncols_in, int ncols_out, double rows, VexecCost *cost)
{
	double		tuples = Max(rel->rd_rel->reltuples, rows);
	double		pages = Max(rel->rd_rel->relpages, 0);
	double		disk = seq_page_cost * pages;
	double		qual_ops = quals->kernel + quals->fallback + quals->declared;
	double		target_ops = target->kernel + target->fallback + target->declared;
	Cost		row_cpu;
	Cost		cpu;

	memset(cost, 0, sizeof(VexecCost));
	row_cpu = (cpu_tuple_cost + cpu_operator_cost * qual_ops) * tuples +
		cpu_operator_cost * target_ops * rows;
	cpu = cpu_tuple_cost * vexec_cpu_tuple_factor * tuples +
		cpu_operator_cost * (quals->kernel * vexec_cpu_operator_factor +
							 quals->fallback + quals->declared) * tuples +
		cpu_operator_cost * (target->kernel * vexec_cpu_operator_factor +
							 target->fallback + target->declared) * rows;
	cost->rows = rows;
	cost->row_startup = 0;
	cost->row_total = disk + row_cpu;
	cost->convert_in = vexec_convert_cost * ncols_in * tuples;
	cost->rowout = vexec_convert_cost * ncols_out * rows;
	cost->startup = vexec_batch_setup_cost;
	cost->total = cost->startup + disk + cpu + cost->convert_in + cost->rowout;
}

/*
 * An Agg ORCA's translator built, priced as a row Agg and as VecAgg in
 * PostgreSQL's units, as cost_agg() would price it (costsize.c): a
 * cpu_operator_cost a grouping column and an aggregate an input row, a
 * cpu_tuple_cost a group; the vector transitions and the keys' hashing at
 * the operator factor.  ORCA's choices are its own until V5; in auto mode
 * its Agg becomes VecAgg where this prices it lower.
 */
void
vexec_cost_plan_agg(Plan *agg, int ngroupcols, int naggs, int naggs_kernel,
					bool input_vector, VexecCost *cost)
{
	Plan	   *input = agg->lefttree;
	double		in_rows = input ? Max(input->plan_rows, 1) : 1;
	double		groups = Max(agg->plan_rows, 1);
	int			in_cols = input ? Max(list_length(input->targetlist), 1) : 1;
	Cost		row_cpu;
	Cost		cpu;

	memset(cost, 0, sizeof(VexecCost));
	row_cpu = cpu_operator_cost * (ngroupcols + naggs) * in_rows + cpu_tuple_cost * groups;
	cpu = cpu_operator_cost * (ngroupcols * vexec_cpu_operator_factor +
							   naggs_kernel * vexec_cpu_operator_factor +
							   (naggs - naggs_kernel)) * in_rows +
		cpu_tuple_cost * vexec_cpu_tuple_factor * groups;
	cost->rows = groups;
	cost->row_startup = row_cpu;
	cost->row_total = row_cpu;
	cost->convert_in = vexec_convert_cost * in_cols * in_rows * (input_vector ? -1 : 1);
	cost->rowout = vexec_convert_cost * Max(list_length(agg->targetlist), 1) * groups;
	cost->startup = vexec_batch_setup_cost + cpu + cost->convert_in;
	cost->total = cost->startup + cost->rowout;
}

/*
 * A HashJoin ORCA's translator built, priced as a row hash join and as
 * VecHashJoin in PostgreSQL's units, as cost_hashjoin() would price its CPU
 * (costsize.c): a cpu_operator_cost a hash clause and a cpu_tuple_cost an
 * inner row to build, a cpu_operator_cost a hash clause an outer row to
 * probe, a cpu_tuple_cost an output row; the kernels' share of the
 * clauses at the operator factor, the tuples at the tuple factor.  ORCA's
 * choices are its own until V5; in auto mode its HashJoin becomes
 * VecHashJoin where this prices it lower.
 */
void
vexec_cost_plan_hashjoin(Plan *join, Plan *outer, Plan *inner, int nclauses,
						 int nclauses_kernel, VexecCost *cost)
{
	double		outer_rows = Max(outer->plan_rows, 1);
	double		inner_rows = Max(inner->plan_rows, 1);
	double		rows = Max(join->plan_rows, 1);
	int			outer_cols = Max(list_length(outer->targetlist), 1);
	int			inner_cols = Max(list_length(inner->targetlist), 1);
	bool		outer_vector = vexec_is_vector_node(outer);
	bool		inner_vector = vexec_is_vector_node(inner);
	Cost		row_cpu;
	Cost		cpu;

	memset(cost, 0, sizeof(VexecCost));
	row_cpu = (cpu_operator_cost * nclauses + cpu_tuple_cost) * inner_rows +
		cpu_operator_cost * nclauses * outer_rows + cpu_tuple_cost * rows;
	cpu = (cpu_operator_cost * (nclauses_kernel * vexec_cpu_operator_factor +
								(nclauses - nclauses_kernel)) +
		   cpu_tuple_cost * vexec_cpu_tuple_factor) * inner_rows +
		cpu_operator_cost * (nclauses_kernel * vexec_cpu_operator_factor +
							 (nclauses - nclauses_kernel)) * outer_rows +
		cpu_tuple_cost * vexec_cpu_tuple_factor * rows;
	cost->rows = rows;
	cost->row_startup = row_cpu;
	cost->row_total = row_cpu;
	cost->convert_in = vexec_convert_cost * (outer_cols * outer_rows * (outer_vector ? -1 : 1) +
											 inner_cols * inner_rows * (inner_vector ? -1 : 1));
	cost->rowout = vexec_convert_cost * Max(list_length(join->targetlist), 1) * rows;
	cost->startup = vexec_batch_setup_cost + cpu + cost->convert_in;
	cost->total = cost->startup + cost->rowout;
}
