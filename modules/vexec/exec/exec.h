/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * exec.h
 *	  vexec's executor nodes, and how they meet each other and row nodes
 *	  (pg_vector_executor.md §3.6, §3.8, §3.9).
 *
 * Every vector node is a CustomScan, and every one has two interfaces:
 *
 *	rows	ExecCustomScan returns a row a call, through the node's result
 *			slot, for a row parent;
 *	batches	vexec_next_batch() returns the node's next batch of output
 *			columns, for a vector parent, which recognises a vector child by
 *			its methods and calls it as ExecProcNode would: rescanning it on
 *			chgParam, keeping its EXPLAIN ANALYZE figures, checking for
 *			interrupts.
 *
 * Each node holds an input batch -- from its source, or its vector child --
 * evaluates its quals and target list over it (expr/), and then gives its
 * rows out in row order.  What it evaluates ahead of the rows being asked
 * for is pure; what may raise or has side effects -- lazy quals and
 * targets, and the rows a kernel marked -- PostgreSQL's evaluator runs a
 * row at a time, in row order, when the row is asked for (expr/expr.h).
 * So a LIMIT above a node stops it as it stops a row node: no error and no
 * side effect of a row the LIMIT never reads.
 *
 * The batch interface needs every qual and target of the node eager.  A
 * batch it hands up carries its redo rows, which the parent resolves through
 * vexec_resolve_row() when it reaches them, in row order.
 *
 *-------------------------------------------------------------------------
 */
#ifndef VEXEC_EXEC_H
#define VEXEC_EXEC_H

#include "access/tableam.h"
#include "common/hashfn.h"
#include "port/atomics.h"
#include "nodes/execnodes.h"
#include "nodes/extensible.h"
#include "storage/barrier.h"
#include "storage/itemptr.h"
#include "utils/dsa.h"
#include "utils/sortsupport.h"

#include "vexec_source.h"

#include "vexec.h"
#include "batch/batch.h"
#include "exec/profile.h"
#include "expr/expr.h"

#define VEXEC_SCAN_NAME		"VecScan"
#define VEXEC_RESULT_NAME	"VecResult"
#define VEXEC_AGG_NAME		"VecAgg"
#define VEXEC_HASHJOIN_NAME	"VecHashJoin"
#define VEXEC_SORT_NAME		"VecSort"
#define VEXEC_BITMAPSCAN_NAME	"VecBitmapHeapScan"
#define VEXEC_REPART_NAME	"VecRepartition"
#define VEXEC_WINDOW_NAME	"VecWindowHashAgg"
#define VEXEC_INSERT_NAME	"VecInsert"
#define VEXEC_FOREIGN_NAME	"VecForeignScan"
#define VEXEC_CUSTOM_INPUT_NAME "VecBatchInput"
#define VEXEC_INGEST_NAME	"VecIngest"
#define VEXEC_MOTION_SEND_NAME	"VecMotionSend"
#define VEXEC_MOTION_RECV_NAME	"VecMotionRecv"
#define VEXEC_AGGJOIN_NAME	"VecAggJoin"

typedef enum VexecNodeKind
{
	VEXEC_NODE_SCAN,
	VEXEC_NODE_RESULT,
	VEXEC_NODE_AGG,
	VEXEC_NODE_HASHJOIN,
	VEXEC_NODE_SORT,
	VEXEC_NODE_REPART,
	VEXEC_NODE_WINDOW,
	VEXEC_NODE_INSERT,
	VEXEC_NODE_INGEST,
	VEXEC_NODE_MOTION_SEND,
	VEXEC_NODE_MOTION_RECV,
	VEXEC_NODE_STREAM_WINDOW
} VexecNodeKind;

/*
 * VecAgg's plan, as its custom_private holds it (vecagg.c encodes and
 * decodes it).  The scan tuple, which custom_scan_tlist describes, is a
 * group's keys, the columns it keeps from its first row, and its
 * aggregates' results; the node's HAVING qual and target list read it as
 * INDEX_VAR.  The aggregates are in executor form: their arguments and
 * FILTERs read the child's output as OUTER_VAR.
 */
#define VEXEC_AGGCOL_KEY	0	/* outsrc: the key's index */
#define VEXEC_AGGCOL_EXTRA	1	/* outsrc: the child's column, from 1 */
#define VEXEC_AGGCOL_AGG	2	/* outsrc: the aggregate's aggno */

#define VEXEC_AGG_ARRAY_SLOTS (1 << 21)

typedef struct VexecAggPlan
{
	AggStrategy strategy;		/* AGG_PLAIN or AGG_HASHED */
	AggSplit	split;
	double		numgroups;
	List	   *keycols;		/* the child's columns, from 1 */
	List	   *eqops;			/* their grouping operators */
	List	   *collations;
	List	   *outkind;		/* per scan tuple column, VEXEC_AGGCOL_* */
	List	   *outsrc;
	List	   *group_ranges;	/* proven integer ranges in grouping-key order */
	List	   *bitmap_range;	/* bounded distinct: lower bound and number of values */
	List	   *aggrefs;		/* each aggno once, in aggno order */
	int			ntrans;			/* transition states: aggtransno's range */
	int64		topk;			/* C5: the groups a LIMIT without ORDER BY
								 * takes, kept by their hashes; 0: all */
	bool		sorted_input;	/* VC4: hashed, but the input may come in the
								 * keys' order, its scan's source's: taken so
								 * where the scan says so as it begins */
	bool		device;			/* V8b: the device's strategy, priced
								 * cheaper; decided again as the node begins */
	List	   *whole_cols;		/* W1: H3's upper stage the device's whole --
								 * its keys and its distinct count's argument
								 * as columns of its lower stage's scan, from
								 * 1, which it reads itself; NIL: not so */
	double		group_bytes;	/* W45 (pg_vector_executor.md §3.35): a group's
								 * bytes on the device as the planner held them
								 * against its free memory (W42), which the
								 * node's task asks admission for; 0: none */
} VexecAggPlan;

/*
 * VecHashJoin's plan (vechashjoin.c encodes and decodes custom_private).
 * Its scan tuple, which custom_scan_tlist describes, is a join row: the
 * outer child's output columns, 1 to nouter, then the inner child's, from
 * nouter + 1.  The node's target list and qual -- the join's other quals,
 * a HashJoin's plan.qual -- read it as INDEX_VAR, and so does custom_exprs:
 * the hash clauses, the join quals, and the outer and inner hash keys, a
 * list each, at the positions below.
 */
#define VEXEC_JOIN_HASHCLAUSES	0
#define VEXEC_JOIN_JOINQUAL		1
#define VEXEC_JOIN_OUTERKEYS	2
#define VEXEC_JOIN_INNERKEYS	3

typedef struct VexecJoinPlan
{
	JoinType	jointype;		/* inner, left, semi, anti, right */
	bool		inner_unique;	/* an outer row meets one inner row at most */
	int			nouter;			/* the scan tuple's columns from the outer
								 * child */
	int			ninner;			/* and from the inner child */
	List	   *hashoperators;	/* per hash key, its equality operator */
	List	   *hashcollations;
	double		inner_rows;		/* the planner's estimate of the build side */
	bool		device;			/* V8c: the device's probes, priced cheaper;
								 * decided again as the node begins */
	bool		slot_probe;		/* project from a heap slot and a small build */
} VexecJoinPlan;

/*
 * VecSort's plan (vecsort.c encodes and decodes custom_private): its keys,
 * columns of its child's rows from 1, with their operators, collations and
 * NULLS FIRST flags, as a Sort's; and the bound the planner gave it, 0 for
 * none.  Its scan tuple, which custom_scan_tlist describes, is the child's
 * row, which its target list reads as INDEX_VAR.
 */
typedef enum VexecSortPacking
{
	VEXEC_PACK_NONE,
	VEXEC_PACK_INT4,
	VEXEC_PACK_TEXT
} VexecSortPacking;

typedef struct VexecSortPlan
{
	List	   *keycols;
	List	   *operators;
	List	   *collations;
	List	   *nullsfirst;
	int64		bound;

	/*
	 * Late columns (H6): the child, a VecScan of the relation late_relid,
	 * gives the keys and each row's TID, in column late_tidcol, and the
	 * scan tuple -- custom_scan_tlist, its columns over the relation's Vars
	 * -- is computed over each kept row, fetched by its TID.  0: the child
	 * gives the scan tuple.
	 */
	int			late_tidcol;
	Index		late_relid;

	/*
	 * The running bound (H6): the child, a vector scan, checks its rows
	 * against the first key of the sort's N-th row, column bound_attno of
	 * the scan's relation, before the scan's quals where none of them may
	 * raise an error, else after them.  0: none.
	 */
	AttrNumber	bound_attno;
	AttrNumber	bound_second_attno; /* optional fixed-width tie breaker */
	bool		bound_before_quals;
	bool		device;			/* V8d: the device's order, planned;
								 * decided again as the node begins */
	VexecSortPacking packed;	/* private leading int8 */
} VexecSortPlan;

/*
 * A bounded VecSort's running bound (H6, §3.14): the first sort key of the
 * N-th of the rows it holds, once tuplesort keeps them in its bounded heap.
 * A row whose first key is strictly past it is one tuplesort would discard
 * as it came, and the sort's vector scan drops it -- in heap's page reader
 * before its other columns are deformed, or among a batch's rows.  The
 * sort's, lent to the scan below it in the same process.
 */
typedef struct VexecSortBound
{
	AttrNumber	attno;			/* the scan's relation's column */
	AttrNumber	second_attno;
	int			second_col;		/* input vector of second_attno */
	SortSupportData second_ssup;
	NullableDatum second;
	bool		pair_active;	/* first and second came from the same local row */
	bool		before_quals;	/* checked before the scan's quals */
	Oid			sortop;			/* the first key's ordering operator */
	SortSupportData ssup;		/* the first key's order */
	bool		active;			/* a bound is set */
	Datum		value;
	bool		isnull;
	uint64		version;		/* bumped as the bound moves */
	int64		removed;		/* rows the scan dropped, EXPLAIN ANALYZE's */
	int64		typed;			/* rows compared as integers (F18), VERBOSE's */
	MemoryContext tmpcxt;		/* the comparisons' detoasted values */
} VexecSortBound;

/*
 * X6 (§3.18): a VecHashJoin's inner keys, lent to the vector scan on its
 * outer side once the table is built: the range of one integer key's
 * values, and the values themselves -- as a bitmap of the range where it
 * is small enough, else as a Bloom filter.  The scan drops a row whose key
 * no inner row has, which the join would meet with none: only on the outer
 * side of an inner, semi or right join.  Before the scan's quals where
 * none may raise, else after them, as H6's bound.  Off for
 * VEXEC_JOIN_FILTER_OFF batches where it kept more than 70% of a batch's
 * rows, as ClickHouse turns its join's runtime filter off.
 *
 * VC3: a scan whose source takes a join's keys (vexec_source.h,
 * set_join_keys) gives it the range, and the distinct values where there
 * are at most VEXEC_JOIN_KEYS_VALUES of them, for the source to pass over
 * its units by; the version says which build they are of.
 */
#define VEXEC_JOIN_FILTER_OFF	30
#define VEXEC_JOIN_KEYS_VALUES	1024

typedef struct VexecJoinFilter
{
	AttrNumber	attno;			/* the scan's relation's column */
	struct VexecJoinFilter *heap_next; /* other filters lent through inner joins */
	AttrNumber	pair_attno;		/* optional second integer key for the heap reader */
	uint64	   *pair_words;
	uint32		pair_mask;		/* number of words minus one */
	int64		pair_removed;	/* rejected after passing the single-key filter */
	bool		before_quals;	/* checked before the scan's quals */
	bool		active;			/* the table is built */
	int64		min;			/* the inner keys' range */
	int64		max;
	uint64	   *bits;			/* a bit a value of the range, or NULL */
	uint64	   *bloom;			/* else a Bloom filter's bits */
	uint32		bloom_mask;		/* its bits less one */
	uint64		version;		/* bumped at each build lent: 1 the first */
	int			nvalues;		/* VC3: the distinct values, ascending, or 0 */
	int64	   *values;
	int			off;			/* batches left with the filter off */
	int64		removed;		/* rows dropped, EXPLAIN ANALYZE's */
	int64		off_batches;	/* batches the filter was off for */
} VexecJoinFilter;

/* Two bits in the same word keep a pair probe to one random load. */
static inline uint64
vexec_pair_hash(int64 first, int64 second)
{
	return murmurhash64(hash_combine64((uint64) first, (uint64) second));
}

static inline uint64
vexec_pair_bits(uint64 hash)
{
	return (UINT64CONST(1) << (hash >> 58)) |
		(UINT64CONST(1) << ((hash >> 52) & 63));
}

/*
 * Whether an inner row may have key v: within the range, and its bit set,
 * or both of its Bloom bits, two of its hash's.
 */
static inline bool
vexec_join_filter_has(const VexecJoinFilter *f, int64 v)
{
	if (v < f->min || v > f->max)
		return false;
	if (f->bits != NULL)
	{
		uint64		i = (uint64) (v - f->min);

		return (f->bits[i / 64] >> (i % 64)) & 1;
	}
	if (f->bloom != NULL)
	{
		uint64		h = (uint64) v * UINT64CONST(0x9E3779B97F4A7C15);
		uint32		a = (uint32) (h >> 32) & f->bloom_mask;
		uint32		b = (uint32) h & f->bloom_mask;

		return ((f->bloom[a / 64] >> (a % 64)) & 1) && ((f->bloom[b / 64] >> (b % 64)) & 1);
	}
	return true;
}

/*
 * VecRepartition's plan (vecrepart.c): the keys its child's rows are dealt
 * out by among a Gather's participants, columns of the child's rows from 1,
 * with the grouping's equality operators, whose hash functions deal them,
 * and the keys' collations (H5).  Its scan tuple is the child's row, as
 * VecSort's.
 */
typedef struct VexecRepartPlan
{
	List	   *keycols;
	List	   *eqops;
	List	   *collations;
} VexecRepartPlan;

/* VecWindowHashAgg allocation and spill parameters, also used for costing. */
#define VEXEC_WINDOW_INITIAL_ROWS 8
#define VEXEC_WINDOW_FILE_BITS	5
#define VEXEC_WINDOW_MAX_DEPTH	3

/*
 * VecWindowHashAgg's plan (vecwindow.c encodes and decodes custom_private):
 * a hashed window's partition keys, columns of its child's rows from 1, with
 * the window's equality operators and collations; the window's order within
 * a partition, columns with their ordering operators, collations and NULLS
 * FIRST flags; and the keys of the Sort it stands in place of -- the
 * partition's columns, then the window's order -- by which it sorts the
 * rows of a file past its last level.  Its scan tuple is its child's row,
 * as VecSort's.
 */
typedef struct VexecWindowPlan
{
	List	   *partcols;
	List	   *parteqops;
	List	   *partcollations;
	List	   *ordcols;
	List	   *ordops;
	List	   *ordcollations;
	List	   *ordnullsfirst;
	List	   *sortcols;
	List	   *sortops;
	List	   *sortcollations;
	List	   *sortnullsfirst;
} VexecWindowPlan;

/*
 * VecMotionSend's plan (vecmotion.c encodes and decodes custom_private;
 * motion/motion.h): the kind of the Motion above it as ORCA built it --
 * whose frames it sends to the segments its keys hash to, the next segment
 * in turn, every segment or the one gathering -- and, for a Redistribute,
 * its hash functions, one for each key of custom_exprs, which read the
 * child's rows as OUTER_VAR, and whether one is a legacy function.  Its scan
 * tuple, which custom_scan_tlist describes, is the child's row, then the
 * frame's segment and the frame, which its target list gives out.
 */
typedef struct VexecMotionSendPlan
{
	int			motion;			/* VEXEC_GP_MOTION_*: HASH, RANDOM,
								 * BROADCAST or GATHER */
	bool		legacy;			/* a key hashed by a legacy function */
	List	   *hashfuncs;
	int			ncols;			/* the child's columns */
} VexecMotionSendPlan;

typedef struct VexecNode VexecNode;

/* What the node's EXPLAIN ANALYZE counts. */
typedef struct VexecNodeStats
{
	int64		batches;
	int64		rows_in;
	int64		kernel_steps;	/* kernel calls, a batch each */
	int64		fallback_rows;	/* rows the fallback evaluated */
	int64		lazy_rows;		/* rows PostgreSQL's evaluator ran lazily */
	int64		memo_rows;		/* row-by-row targets' results reused */
	int64		redo_rows;		/* rows a kernel sent to it */
	int64		declared_rows;	/* rows declared calls answered */
	int64		vector_calls, vector_rows; /* direct vector callbacks */
	int64		udf_calls, udf_rows; /* successful batch calls and their input rows */
	int64		decoded_rows, decoded_reuses;
	int64		batches_out;	/* handed to a vector parent */
	int64		drained_motions;	/* Motions read to their end, unread */
	int64		drained_rows;
	int64		squelched;		/* subtrees gp_core squelched (V7) */
	int64		text_converted; /* VC14: rows of text kept as a source handed
								 * it, made the format's for PostgreSQL's
								 * evaluator */
	int64		dict_values;	/* VC5: dictionary values subtrees were
								 * evaluated over */
	int64		dict_rows;		/* VC5: rows those results answered */
} VexecNodeStats;

struct VexecNode
{
	CustomScanState css;		/* first */
	VexecNodeKind kind;
	VexecLayoutConfig layout;	/* read when the node began (§3.4.4) */
	MemoryContext mcxt;			/* the node's */

	/* the input: its batch, and where a row of it is loaded */
	bool		(*fetch) (VexecNode *node);	/* the next input batch into in;
											 * false at the end */

	/*
	 * X9: a node whose output is not its input's rows -- VecAgg's groups --
	 * makes its batches for a vector parent itself: the next one, every row
	 * of it selected and none to redo, or NULL at the end; NULL where the
	 * node hands up rows alone, or batches of its input's rows
	 */
	VexecBatch *(*next_out) (VexecNode *node);
	bool		row_input;		/* reads its child's rows, a VecResult over a
								 * child that hands up no batches: it has
								 * none to hand up either */
	VexecBatch *in;
	Index		input_varno;	/* scanrelid, or OUTER_VAR */
	int			ninput;			/* the input's columns */
	AttrNumber *input_attnos;	/* for each input column, the attno it is */
	TupleTableSlot *input_slot; /* the scan slot, or an outer slot */
	int			loaded_row;		/* the input row in input_slot, or -1 */

	/*
	 * VC14: the input batch's columns a scan left in the layout its source
	 * handed them, not the format's (vexec_batch_apply_config_keep_bytes());
	 * and whether PostgreSQL's evaluator reads the input's rows -- a lazy
	 * qual or target, a fallback step -- so that those are made the
	 * format's for it, after the eager quals (node.c)
	 */
	int			in_kept;
	bool		needs_input_datums;

	/* the programs */
	int			nquals;
	bool		adaptive;		/* pure comparisons sampled for selectivity */
	uint32		qual_batches;
	int			qual_order[8];
	VexecTop   *quals;			/* in the plan's order */
	int			first_lazy;		/* the first lazy qual, or nquals */
	int			ntargets;
	VexecTop   *targets;		/* the target list's, in its order */
	bool		any_lazy_target;
	struct VexecRowMemo **row_memo;	/* per target: a lazy one's results by
									 * its one input column's value, or NULL
									 * (node.c) */
	bool	   *target_inexact; /* per target, or NULL: evaluated for rows
								 * PostgreSQL may not evaluate it for, as
								 * an aggregate's argument under a FILTER */
	int			nkernels;		/* compiled */
	int			nfallbacks;
	int			nhashed;		/* IN lists looked up in a set (expr/inset.h) */
	int			nshared;		/* X10: subtrees the targets share */
	List	   *declared;		/* compiled calls bound to kernel packs'
								 * declarations, VexecExpr *, for EXPLAIN */
	ExprContext *eager_econtext;	/* the fallback's and parameters' */

	/*
	 * A bitmap's conditions to recheck, the first nrecheck quals: the rows
	 * they remove are counted apart (EXPLAIN's "Rows Removed by Index
	 * Recheck"), and PostgreSQL's evaluator runs them, recheck_qual, before
	 * the plan's own quals, which core gives ss.ps.qual alone
	 * (ExecInitCustomScan()).
	 */
	int			nrecheck;
	ExprState  *recheck_qual;

	/* the current batch */
	VexecBatch *work;			/* registers */
	uint64	   *candidates;		/* rows past the eager quals */
	uint64	   *redo;			/* rows for PostgreSQL's evaluator */
	uint64	  **qual_pass;		/* per qual after the first lazy one: its
								 * eager result */
	VexecVec  **outputs;		/* per eager target */
	VexecBatch *out;			/* the output batch, for a vector parent */
	int			next_row;
	bool		have_batch;
	bool		finished;

	/* a vector child's redo rows, resolved as the rows are reached */
	VexecNode  *vec_child;
	uint64	   *child_redo;

	/*
	 * Who resolves a row of child_redo where the input is not a vector
	 * child's batch: VecHashJoin, whose join rows still to be decided are
	 * decided as they are reached.  The input row, in input_slot, or NULL
	 * where it gives none.  NULL: the vector child, vexec_resolve_row().
	 */
	TupleTableSlot *(*resolve_input) (VexecNode *node, int row);

	const char *label;			/* EXPLAIN's name in text: NULL, the kind's */

	/*
	 * A VecSort's running bound over this node's rows (H6): a scan's input
	 * column bound_col holds its key; NULL: none.  bound_in_source: heap's
	 * page reader checks it, before the quals.
	 */
	VexecSortBound *bound;
	int			bound_col;
	bool		bound_in_source;

	/*
	 * F19 (§3.38): whether this batch's quals go first though the bound was
	 * planned before them -- its granule not yet seen whole by a VecScan's
	 * condition cache, which then learns it -- NULL for never; what the batch
	 * did, and whether a row passed its eager quals before the bound
	 */
	bool		(*bound_waits) (VexecNode *node);
	bool		bound_waited;
	bool		quals_left;

	/*
	 * X6: a VecHashJoin's inner keys over this scan's rows: the input column
	 * jfilter_col holds the key; NULL: none
	 */
	VexecJoinFilter *jfilter;
	int			jfilter_col;

	/*
	 * PQ21 (pg_vector_executor.md §3.40): per output column, the nested
	 * layout a vector parent's kernels alone read it in -- handed up as it
	 * is (vexec_next_batch()) -- 0 a Datum's; NULL none (vexec_node_parent_nested())
	 */
	uint8	   *out_nested;
	bool		jfilter_in_source;	/* heap's page reader checks it */

	/*
	 * VC2: a scan's input in steps, its source's (vexec_source.h,
	 * VEXEC_SRC_STEPS): nsteps 0 where every column comes at once.  in_step:
	 * per input column, the step it comes in; qual_step: per qual of the
	 * eager prefix, the last step its columns are in; steps_loaded: the
	 * steps of the batch now in `in` read so far, step 0 with it; load_step:
	 * the scan's read of a step, for the rows of `rows` (node.c)
	 */
	int			nsteps;
	int8	   *in_step;
	int8	   *qual_step;
	int			steps_loaded;
	void		(*load_step) (VexecNode *node, int step, const uint64 *rows);

	/*
	 * F7 (§3.28): called as a batch's eager parts are done (node.c,
	 * eval_batch()), its candidates and redo rows known: a VecScan's
	 * condition cache learns its granules' rows there; NULL for none
	 */
	void		(*after_eval) (VexecNode *node);

	/* A blocking consumer may consume all eager targets without registers.
	 * False leaves the ordinary evaluator, including its redo handling, in
	 * charge. The callback must leave its state unchanged when declining. */
	bool		(*consume_targets) (VexecNode *node, const uint64 *active, const uint64 *redo);

	/*
	 * The node read its input in this process.  On a cluster the node a
	 * segment ran is, on the coordinator, a node that never ran: gp_core
	 * brings its Instrumentation from the segments, and nothing of a custom
	 * node's own, so EXPLAIN ANALYZE prints the node's own figures only
	 * where it ran, as PostgreSQL's Hash prints its table's.
	 */
	bool		ran;

	VexecNodeStats stats;
	VexecWorkProfile *profile;	/* optional, local to this executor */
	int64 ctas_batches;

	/*
	 * The segments' figures of the node, on the coordinator, where it did
	 * not run: their sums, and how many reported them (motion/gpcore.c,
	 * GpCoreApi.explain_register).
	 */
	int			segments_seen;
	VexecNodeStats segment_stats;
};

/* Explicit conversions by a blocking operator can run outside profile_batch,
 * including while a parent node owns the active batch scope. */
static inline void
vexec_node_store_row(VexecNode *node, VexecBatch *batch, int row, TupleTableSlot *slot)
{
	vexec_batch_store_row(batch, row, slot);
	if (unlikely(node->profile != NULL))
		node->profile->batch_to_slot_rows++;
}

/* methods.c */
extern void vexec_exec_install(void);
extern bool vexec_is_vector_node(Plan *plan);
extern bool vexec_is_vector_state(PlanState *ps);
extern const CustomScanMethods *vexec_scan_methods(void);
extern const CustomScanMethods *vexec_result_methods(void);
extern const CustomScanMethods *vexec_agg_methods(void);
extern const CustomScanMethods *vexec_hashjoin_methods(void);
extern const CustomScanMethods *vexec_sort_methods(void);
extern const CustomScanMethods *vexec_bitmapscan_methods(void);
extern const CustomScanMethods *vexec_repart_methods(void);
extern const CustomScanMethods *vexec_window_methods(void);
extern const CustomScanMethods *vexec_insert_methods(void);
extern const CustomScanMethods *vexec_foreign_methods(void);
extern const CustomScanMethods *vexec_batch_input_methods(void);
extern const CustomScanMethods *vexec_ingest_methods(void);
extern const CustomScanMethods *vexec_motion_send_methods(void);
extern const CustomScanMethods *vexec_motion_recv_methods(void);
extern const CustomScanMethods *vexec_stream_window_methods(void);
extern const CustomScanMethods *vexec_foreign_window_methods(void);
extern int64 vexec_window_limit(WindowAgg *w);
extern void vexec_foreign_windows(Plan **link, Plan *input, int *next_id, bool bounded, bool force);
extern const CustomScanMethods *vexec_asof_methods(void);
extern const CustomScanMethods *vexec_interval_methods(void);
extern const CustomScanMethods *vexec_adaptive_methods(void);
extern const CustomScanMethods *vexec_trajectory_methods(void);
typedef struct VexecRouteTree VexecRouteTree;
typedef struct VexecRouteStats
{
	uint64		leaf_tests;
	uint64		ties;
	uint64		crossings;
} VexecRouteStats;
extern VexecRouteTree *vexec_route_tree(Datum line, Size available);
extern bool vexec_route_tree_excluded(const VexecRouteTree *a, const VexecRouteTree *b,
									  double minimum, FunctionCallInfo probe,
									  VexecRouteStats *stats);
extern bool vexec_route_crosses(const VexecRouteTree *a, const VexecRouteTree *b,
								FunctionCallInfo probe, VexecRouteStats *stats);
extern bool vexec_route_min_excluded(Datum left, Datum right, double minimum);
extern bool vexec_repeated_motion_metric(List *targets);
extern void vexec_share_motion_metrics(ExprState *state, uint64 *hits);
extern void vexec_share_batch_metrics(VexecNode *node);
typedef struct VexecGeographyDistance VexecGeographyDistance;
extern bool vexec_geography_distance_plan(Plan *plan);
extern VexecGeographyDistance *vexec_geography_distance_begin(PlanState *state);
extern void vexec_geography_distance_explain(VexecGeographyDistance *memo, ExplainState *es);
extern const CustomScanMethods *vexec_spatial_methods(void);
extern const CustomScanMethods *vexec_extent_methods(void);
extern const CustomScanMethods *vexec_spatial_count_methods(void);
extern const CustomScanMethods *vexec_pair_count_methods(void);
extern const CustomScanMethods *vexec_index_reuse_methods(void);
extern const CustomScanMethods *vexec_set_project_methods(void);
extern const CustomScanMethods *vexec_udf_window_methods(void);
extern const CustomScanMethods *vexec_table_methods(void);
extern const CustomScanMethods *vexec_series_methods(void);
extern double vexec_hash_build_bytes(double rows, int width, int ncols, int nkeys);
extern const CustomScanMethods *vexec_aggjoin_methods(void);

/*
 * Each kind's exec methods, which pg_otel_probe's reporter of vector nodes
 * is registered for (vexec_report_install(), node.c).
 */
extern const CustomExecMethods *vexec_scan_exec_methods(void);
extern const CustomExecMethods *vexec_bitmapscan_exec_methods(void);
extern const CustomExecMethods *vexec_result_exec_methods(void);
extern const CustomExecMethods *vexec_agg_exec_methods(void);
extern const CustomExecMethods *vexec_hashjoin_exec_methods(void);
extern const CustomExecMethods *vexec_sort_exec_methods(void);
extern const CustomExecMethods *vexec_repart_exec_methods(void);
extern const CustomExecMethods *vexec_window_exec_methods(void);
extern const CustomExecMethods *vexec_insert_exec_methods(void);
extern const CustomExecMethods *vexec_foreign_exec_methods(void);
extern const CustomExecMethods *vexec_batch_input_exec_methods(void);
extern const CustomExecMethods *vexec_ingest_exec_methods(void);
extern const CustomExecMethods *vexec_motion_send_exec_methods(void);
extern const CustomExecMethods *vexec_motion_recv_exec_methods(void);
struct PgOtelProbeAttrs;
extern void vexec_node_report(PlanState *ps, struct PgOtelProbeAttrs *attrs, int when);
extern void vexec_report_install(void);
extern void vexec_asof_report_install(void);
extern void vexec_interval_report_install(void);
extern void vexec_spatial_report_install(void);
extern void vexec_pair_count_report_install(void);
extern void vexec_set_project_report_install(void);
extern void vexec_series_report_install(void);
extern void vexec_table_report_install(void);
extern void vexec_udf_window_report_install(void);
extern void vexec_index_reuse_report_install(void);
extern void vexec_stream_window_report_install(void);

/*
 * What a vector node's span carries of its kind's own, beside the counts
 * every node keeps (pg_vector_executor.md §3.41, OT1 to OT3 and OT5): its
 * kind's figures function fills them from the node's state alone, as the
 * statement's executor ends or, on_error, on a failed statement's error
 * path -- where it calls nothing that could allocate or raise -- and
 * node.c's reporter makes them pg_otel_probe's attributes.  A count below
 * 0, or a NULL string, is absent.
 */
typedef struct VexecNodeFigures
{
	/*
	 * OT1: a device strategy the node had: the device's name, or "none";
	 * why none, or why the node went back to the CPU; and what its tasks did
	 */
	const char *device;
	const char *device_why;
	int64		device_requests;
	int64		device_bytes_in;	/* its chunks' bytes, to the device */
	int64		device_bytes_out;	/* its answers' bytes */
	double		device_ms;		/* the executor's time on its requests */
	double		device_gpu_ms;	/* of it, the GPU's, by CUDA events (OT10) */
	double		device_wait_ms; /* the node's, waiting for the answers */
	int64		device_rows_redone; /* rows the CPU redid after a refusal */
	/* OT2: memory and spills */
	int64		memory_kb;
	int64		spilled_rows;
	int64		spilled_partitions;
	int64		spill_depth;
	int64		buckets;
	const char *sort_method;
	int64		sort_space_kb;
	/* Join input from a row child, including direct probe rejections. */
	int64		outer_rows_one;
	bool		read_ahead_blocked;
	int64		join_rejected;
	/* OT3: a vector scan's pruning */
	int64		rows_prefiltered;
	int64		granules_passed_over;
	int64		units_not_searched;
	int64		units_from_statistics;
	/* OT5: its source's own (vexec_source.h, scan_figures()) */
	int			nsource;
	VexecSourceFigure source[VEXEC_SOURCE_FIGURES_MAX];
} VexecNodeFigures;

extern void vexec_node_figures(VexecNode *node, VexecNodeFigures *f, bool on_error);
extern void vexec_scan_figures(VexecNode *node, VexecNodeFigures *f, bool on_error);
extern void vexec_agg_figures(VexecNode *node, VexecNodeFigures *f, bool on_error);
extern void vexec_hashjoin_figures(VexecNode *node, VexecNodeFigures *f, bool on_error);
extern void vexec_sort_figures(VexecNode *node, VexecNodeFigures *f, bool on_error);
extern void vexec_window_figures(VexecNode *node, VexecNodeFigures *f, bool on_error);

/* VecAggJoin, a row node: its exec methods, and its groups (OT8) */
extern const CustomExecMethods *vexec_aggjoin_exec_methods(void);
extern void vexec_aggjoin_figures(PlanState *ps, int64 *groups_joined, int64 *inner_groups);

/* node.c: what every node shares */
extern void vexec_check_execute(Oid funcid, Oid roleid);
extern void vexec_node_begin(VexecNode *node, EState *estate);
extern void vexec_result_request_nested(VexecNode *node);
extern int	vexec_node_nested_use(VexecNode *node, int col);
extern void vexec_node_parent_nested(VexecNode *parent, VexecNode *child, const bool *excluded);
extern void vexec_node_compile(VexecNode *node, List *quals, List *tlist);
extern TupleTableSlot *vexec_node_exec(VexecNode *node);
extern void vexec_node_rescan(VexecNode *node);
extern void vexec_node_end(VexecNode *node);
extern void vexec_node_explain(VexecNode *node, List *ancestors, ExplainState *es);
extern void vexec_node_relabel(VexecNode *node, ExplainState *es);
extern void vexec_node_explain_properties(VexecNode *node, List *ancestors, ExplainState *es);
extern void vexec_node_load_input(VexecNode *node, int row);
extern void vexec_node_count_fallback(VexecNode *node, int rows);
extern void vexec_node_count_kernel(VexecNode *node);
extern void vexec_node_count_declared(VexecNode *node, int rows);
extern void vexec_node_explain_declared(VexecNode *node, ExplainState *es);
extern VexecBatch *vexec_next_batch(PlanState *ps);
typedef struct VexecCustomInput VexecCustomInput;
extern bool vexec_custom_readable(PlanState *ps);
extern VexecCustomInput *vexec_custom_input(PlanState *ps);
extern VexecBatch *vexec_custom_next(VexecCustomInput *input, int room);
extern bool vexec_node_batchable(VexecNode *node);
extern TupleTableSlot *vexec_resolve_row(VexecNode *node, int row);
extern TupleTableSlot *vexec_node_unprojected(VexecNode *node, TupleTableSlot *input);
extern bool vexec_node_next_input(VexecNode *node);

/* vecscan.c, vecresult.c, vecagg.c */
extern Node *vexec_create_scan_state(CustomScan *cscan);
extern Node *vexec_create_bitmapscan_state(CustomScan *cscan);
extern bool vexec_scan_can_units(VexecNode *node, bool filters, const char **why);
extern List *vexec_scan_quals(VexecNode *node, Index *varno);
extern bool vexec_scan_literal_like_quals(PlanState *ps);
extern void vexec_scan_units_filtered(VexecNode *node);
extern void vexec_scan_read_unit_bytes(VexecNode *node, const VexecSourceUnit *unit, int stream,
									   uint64 offset, uint64 length, void *dest);
extern int	vexec_scan_attr_unit_column(VexecNode *node, AttrNumber attnum);
extern int	vexec_scan_unit_column(VexecNode *node, int col);
extern Oid	vexec_scan_relid(VexecNode *node);
extern Expr *vexec_scan_output_expr(VexecNode *node, int col);
extern int	vexec_scan_unit_ncols(VexecNode *node);
extern AttrNumber vexec_scan_unit_attnum(VexecNode *node, int uc);
extern bool vexec_scan_next_unit(VexecNode *node, VexecSourceUnit *unit);
/* W21: of a units request the device answered, a unit's granules none of whose rows the filter kept, into the condition cache */
struct VexecDevUnitDesc;
extern void vexec_scan_units_none(VexecNode *node, const struct VexecDevUnitDesc *x, const uint64 *none);
extern void vexec_scan_unit_granules(VexecNode *node, struct VexecDevUnitDesc *x);

/*
 * W13 (§3.27): a VecScan's plan made the device's read of its own units
 * (plan/paths.c), whether one is, and a bounded VecSort's rank lent to it
 * (plan/sort.c): its bound, and its keys, the scan's attributes.
 */
extern void vexec_scan_plan_device(CustomScan *cscan);
extern bool vexec_scan_plan_is_device(CustomScan *cscan);
extern void vexec_scan_plan_rank(CustomScan *cscan, int64 bound, int n, const AttrNumber *attnos,
								 const bool *desc, const bool *nulls_first);
extern void vexec_scan_read_unit(VexecNode *node, const VexecSourceUnit *unit);
extern void vexec_scan_resume(VexecNode *node);
extern bool vexec_scan_can_aggregate(VexecNode *node);
extern bool vexec_scan_can_sum_bytes(VexecNode *node);
extern void vexec_scan_count_under_quals(VexecNode *node);
extern void vexec_scan_count_key(VexecNode *node, int col);

/*
 * F35 and F37 (§3.38): how an expression over a scan reads text columns: uses[i],
 * of the Vars of varno with varattno i + 1, 1 where only length() and comparison
 * with the empty string read it, 2 where anything else does (vexec_length_uses()).
 */
typedef struct VexecLengthUses
{
	Index		varno;
	int			n;
	uint8	   *uses;
} VexecLengthUses;

extern bool vexec_is_length_call(Node *node);
extern bool vexec_length_uses(Node *node, VexecLengthUses *w);
extern void vexec_scan_parent_lengths(VexecNode *node, const bool *outputs, int n);
extern bool vexec_scan_aggregate(VexecNode *node, int nreqs, const VexecSourceAgg *reqs,
								 VexecSourceAggAnswer *answers, int64 *nrows);
extern const char *vexec_scan_source_name(VexecNode *node);
extern int	vexec_scan_ordering(VexecNode *node, int max, AttrNumber *attnums);
extern Node *vexec_create_result_state(CustomScan *cscan);
extern Node *vexec_create_agg_state(CustomScan *cscan);
extern List *vexec_agg_plan_encode(const VexecAggPlan *plan);
extern void vexec_agg_plan_decode(CustomScan *cscan, VexecAggPlan *plan);

/*
 * vecagg.c: VecAgg's hash of a row's keys (C4, §3.19), which VecRepartition
 * deals rows out by and hands up, and a partial VecAgg's groups' hashes,
 * which VecRepartition takes from it.
 */
typedef struct VexecKeyHash VexecKeyHash;
extern VexecKeyHash *vexec_key_hash_create(TupleDesc desc, List *keycols, List *eqops,
										   List *collations);
extern uint32 vexec_key_hash_slot(VexecKeyHash *kh, TupleTableSlot *slot);
extern bool vexec_agg_hashes_keys(VexecNode *node, List *keycols, List *eqops,
								  List *collations, bool *prefix);
extern uint32 vexec_agg_last_hash(VexecNode *node);
/* A resident private join build can reject rows before a two-key grouping. */
typedef int (*VexecGroupFilter) (void *owner, VexecBatch *in, const int cols[2],
								 int *rows, int nrows);
extern bool vexec_agg_join_filter(PlanState *ps, List *keys, VexecGroupFilter filter, void *owner);
extern bool vexec_agg_read_ahead_safe(PlanState *ps);
extern const uint32 *vexec_agg_batch_hashes(VexecNode *node);
extern void vexec_agg_set_topk_shared(VexecNode *node, pg_atomic_uint32 *shared);
extern uint32 vexec_agg_topk_bound(VexecNode *node);
extern uint32 vexec_repart_topk_bound(VexecNode *node);
extern bool vexec_agg_deal(VexecNode *node, int npartitions,
						   int (*deal) (void *arg, uint32 hash), void *arg);
extern bool vexec_agg_frame_shapes(VexecNode *node, VexecBatch *wire);
extern int	vexec_agg_dealt_partition(VexecNode *node);
extern void vexec_agg_allow_freeze(VexecNode *node);

/*
 * D2 (§3.20): a partial VecAgg's groups handed on as they lie -- a group's
 * header, keys, extras and states as the table holds them, a
 * by-reference value's bytes after them, at the offset its Datum then
 * holds -- into a VecRepartition's partitions, which hold them in chunks
 * of the parallel query's shared memory, and a final VecAgg above that
 * merges them as they lie (vecagg.c, vecrepart.c)
 */
typedef struct VexecPackSink VexecPackSink;

/* Keys are immutable after the first successful CAS. Zero means empty. */
#define VEXEC_COUNT_SLOTS (1U << 18)
typedef struct VexecCountSlot
{
	pg_atomic_uint64 id;
	pg_atomic_uint64 count;
} VexecCountSlot;

typedef struct VexecCountTable
{
	pg_atomic_uint32 next;
	VexecCountSlot slots[VEXEC_COUNT_SLOTS];
} VexecCountTable;

extern void vexec_repart_offer_counts(VexecNode *node);
extern VexecCountTable *vexec_pack_counts(VexecPackSink *sink);
extern void vexec_pack_counts_ready(VexecPackSink *sink);
extern char *vexec_pack_alloc(VexecPackSink *sink, int partition, Size len);
extern void vexec_pack_batch_end(VexecPackSink *sink);
extern bool vexec_agg_pack_ok(VexecNode *node);
extern void vexec_agg_pack(VexecNode *node, VexecPackSink *sink, int npartitions,
						   int (*deal) (void *arg, uint32 hash), void *arg);
extern int64 vexec_agg_pack_all(VexecNode *node);

/* exchange.c: blocks of the main shared memory for D2's partitions (M1, §3.21) */
#define VEXEC_EXCHANGE_BLOCK	((Size) 4 * 1024 * 1024)
extern void vexec_exchange_install(void);
extern bool vexec_exchange_enabled(void);
extern int32 vexec_exchange_claim(void);
extern void vexec_exchange_release(int32 block);
extern char *vexec_exchange_block(int32 block);
extern bool vexec_exchange_holds(const void *p);
extern void vexec_exchange_counts(int32 *nfree, int32 *nblocks);

/* condcache.c: the granules no row of which is true of a scan's quals, in shared memory (F7) */
extern int	vexec_condition_cache_size;
extern bool vexec_enable_condition_cache;
extern void vexec_condcache_install(void);
extern bool vexec_condcache_enabled(void);
extern bool vexec_condcache_key(List *quals, Index scanrelid, uint64 *key);
extern int64 vexec_condcache_get(const uint64 *quals, const uint64 *unit, uint32 ngranules, uint32 begin, uint32 end,
								 uint64 *out);
extern int	vexec_condcache_set(const uint64 *quals, const uint64 *unit, int64 granule);
extern int	vexec_condcache_seen(const uint64 *quals, const uint64 *unit, const int32 *granules, int n);
/* F21 (§3.38): a relation's figures under its quals' order-free key, for planning */
extern bool vexec_condcache_tally_key(List *quals, Index scanrelid, uint64 *tkey);
extern void vexec_condcache_tally_add(Oid relid, const uint64 *tkey, int64 seen, int64 none, int64 rows);
extern bool vexec_condcache_tally_get(Oid relid, const uint64 *tkey, uint64 *seen, uint64 *none, uint64 *rows);
extern bool vexec_condcache_all_seen(const uint64 *quals, const uint64 *unit, const int32 *granules, int n);

/* devasked.c: the columns statements have asked the device for, in shared memory (W20) */
extern void vexec_device_asked_install(void);

/* aggsizes.c: the groups VecAgg's tables reached, in shared memory (C6) */
extern void vexec_aggsize_install(void);
extern uint64 vexec_aggsize_key(EState *estate, int plan_node_id);
extern int64 vexec_aggsize_get(uint64 key);
extern void vexec_aggsize_put(uint64 key, int64 groups);
extern bool vexec_agg_set_topn(VexecNode *node, int64 bound, List *keycols, List *sortops,
							   List *collations, List *nullsfirst);

/* vecsort.c */
extern Node *vexec_create_sort_state(CustomScan *cscan);
extern List *vexec_sort_plan_encode(const VexecSortPlan *plan);
extern void vexec_sort_plan_decode(CustomScan *cscan, VexecSortPlan *plan);
extern const char *vexec_sort_device_key(Oid typid, Oid sortop, Oid collation, bool *descending);
extern void vexec_sort_set_bound(CustomScan *cscan, int64 bound);
extern bool vexec_sort_make_late(CustomScan *cscan, bool serial_ok, bool parallel_ok);
extern bool vexec_sort_plan_running_bound(CustomScan *cscan);
extern bool vexec_scan_set_bound(PlanState *ps, VexecSortBound *bound);
extern pg_atomic_uint64 *vexec_scan_shared_bound(PlanState *ps);

/*
 * M4 (§3.21): a parallel bounded VecSort's late columns, fetched for the
 * rows the whole sort can return and by whichever participant is free, in
 * the parallel VecScan's DSM below it: a barrier, the next candidate to
 * fetch, then each participant's count of the rows it publishes, and its
 * entries, n of them (vecsort.c).
 */
typedef struct VexecLateShare
{
	Barrier		barrier;
	int			nslots;			/* the participants planned: the leader 0 */
	int			n;				/* the rows each one publishes, at most */
	pg_atomic_uint32 next;		/* the next candidate to fetch */
} VexecLateShare;

typedef struct VexecLateEntry
{
	uint64		key;			/* the first key, encoded so that less is
								 * better (vecsort.c) */
	ItemPointerData tid;
	dsa_pointer row;			/* the fetched scan tuple, a MinimalTuple */
} VexecLateEntry;

#define VEXEC_LATE_COUNTS(ls)	((int32 *) ((char *) (ls) + MAXALIGN(sizeof(VexecLateShare))))
#define VEXEC_LATE_ENTRIES(ls) \
	((VexecLateEntry *) ((char *) (ls) + MAXALIGN(sizeof(VexecLateShare)) + \
						 MAXALIGN(sizeof(int32) * (ls)->nslots)))

extern void vexec_scan_reserve_late(PlanState *ps, int n);
extern VexecLateShare *vexec_scan_late_share(PlanState *ps);
extern bool vexec_scan_can_filter_heap_pairs(PlanState *ps);
extern bool vexec_scan_can_filter_heap_key(PlanState *ps, AttrNumber attno);
extern void vexec_scan_add_heap_join_filter(PlanState *ps, VexecJoinFilter *filter);
extern bool vexec_scan_set_join_filter(PlanState *ps, VexecJoinFilter *filter);
extern VexecSourceSpatial *vexec_scan_spatial_filter(PlanState *ps, AttrNumber key);
extern bool vexec_scan_takes_join_keys(PlanState *ps, AttrNumber attno);

/* vecrepart.c */
extern Node *vexec_create_repart_state(CustomScan *cscan);
extern List *vexec_repart_plan_encode(const VexecRepartPlan *plan);
extern void vexec_repart_plan_decode(CustomScan *cscan, VexecRepartPlan *plan);
extern bool vexec_repart_hashes_keys(VexecNode *node, List *keycols, List *eqops,
									 List *collations);
extern const uint32 *vexec_repart_batch_hashes(VexecNode *node);
extern int64 vexec_pack_count_filter(VexecPackSink *sink, char **groups, int64 n);
extern void vexec_pack_count_sample(VexecPackSink *sink, int64 groups, int64 rows);
extern void vexec_repart_count_bound(VexecNode *node, int bound, Size stateoff);
extern VexecNode *vexec_repart_child_agg(VexecNode *node, bool prefix);
extern bool vexec_repart_offer_unpack(VexecNode *node);
extern bool vexec_repart_packed(VexecNode *node);
/*
 * pool.c (pg_vector_executor.md §3.28, F3): vexec's long-lived parallel
 * workers -- reserved for a Gather's workers as a parallel-aware node of
 * its fragment makes its shared state, started as the leader first runs a
 * vexec node after it
 */
extern void vexec_pool_install(void);
extern void vexec_pool_reserve(ParallelContext *pcxt, PlanState *ps);
extern void vexec_pool_kick_slow(void);
extern PGDLLIMPORT int vexec_pool_pending;

static inline void
vexec_pool_kick(void)
{
	if (unlikely(vexec_pool_pending > 0))
		vexec_pool_kick_slow();
}

extern bool vexec_repart_next_chunk(VexecNode *node, const char **groups, Size *len, bool *kept);
extern void vexec_repart_keep_chunks(VexecNode *node, bool keep);
extern void vexec_repart_release_kept(VexecNode *node);

/* vecwindow.c */
extern Node *vexec_create_window_state(CustomScan *cscan);
extern List *vexec_window_plan_encode(const VexecWindowPlan *plan);
extern void vexec_window_plan_decode(CustomScan *cscan, VexecWindowPlan *plan);

/* vecinsert.c */
extern Node *vexec_create_insert_state(CustomScan *cscan);

/* vecaggjoin.c: a row node, two aggregations' groups joined by their keys */
extern Node *vexec_create_aggjoin_state(CustomScan *cscan);

/* vecingest.c */
extern Node *vexec_create_ingest_state(CustomScan *cscan);

/* vecmotion.c */
extern Node *vexec_create_motion_send_state(CustomScan *cscan);
extern Node *vexec_create_motion_recv_state(CustomScan *cscan);
extern List *vexec_motion_send_plan_encode(const VexecMotionSendPlan *plan);
extern void vexec_motion_send_plan_decode(CustomScan *cscan, VexecMotionSendPlan *plan);

/* vechashjoin.c */
extern Node *vexec_create_hashjoin_state(CustomScan *cscan);
extern List *vexec_join_plan_encode(const VexecJoinPlan *plan);
extern void vexec_join_plan_decode(CustomScan *cscan, VexecJoinPlan *plan);
extern bool vexec_state_read_ahead_safe(PlanState *ps);

#endif							/* VEXEC_EXEC_H */
