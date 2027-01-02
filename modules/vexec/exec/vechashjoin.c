/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * vechashjoin.c
 *	  VecHashJoin: a hash join, PostgreSQL's HashJoin and its Hash in one
 *	  node, its build side read into a table of columns and its probe side a
 *	  batch at a time (pg_vector_executor.md §3.8).
 *	  A row consumer can also probe a small build directly from heap slots.
 *
 * The node is written from PostgreSQL's own (nodeHashjoin.c, nodeHash.c),
 * and keeps its order of reads and of evaluation:
 *
 *	- the outer side's first row is fetched before the table is built where
 *	  PostgreSQL fetches it (nodeHashjoin.c:288-332): for a left or anti
 *	  join, or where the outer side starts cheaper than the inner side costs;
 *	  an outer side with no row then leaves the inner side unread;
 *	- the inner side is read whole into the table; one with no row to match
 *	  leaves the outer side unread but for that first row, unless the join
 *	  keeps its outer rows (nodeHashjoin.c:350-375);
 *	- for each outer row in order, the inner rows of its hash value in the
 *	  order PostgreSQL's bucket holds them, the last inserted first
 *	  (nodeHash.c, ExecHashTableInsert): the hash clauses, then the join
 *	  quals, decide a pair, and a semi join, an anti join and an inner-unique
 *	  join stop at an outer row's first match (nodeHashjoin.c:540-605);
 *	- a left or anti join's outer row that met no inner row is null-extended
 *	  after its pairs; a right join's inner rows that met none come after
 *	  the outer side; then a left or anti join's outer rows of a NULL key,
 *	  then a right join's inner rows of a NULL key, which PostgreSQL 19
 *	  keeps aside as it meets them (nodeHashjoin.c:609-760, 1135-1160).
 *
 * Two levels of evaluation, as PostgreSQL's:
 *
 *	1. the hash clauses and the join quals decide whether a pair of rows
 *	   matches.  The keys are hashed and compared a batch at a time: as
 *	   integers, bits or bytes where the operator compares them so, else by
 *	   its own functions.  Where the hash clauses are not the keys'
 *	   equalities, or join quals remain, they are compiled over the
 *	   candidate pairs as a vector node's quals are (expr/), in their order;
 *	2. the join's other quals and its target list, over the rows the join
 *	   gives -- the pairs that matched, and null-extended rows -- are the
 *	   node's own quals and targets (node.c), over join rows: the scan
 *	   tuple of the outer side's columns and then the inner side's.
 *
 * What PostgreSQL would evaluate for a pair in its order, and what may
 * raise or has side effects, runs in that order.  A pair the first level
 * could not decide ahead -- a kernel could not compute it, a row-by-row qual
 * decides it -- is a join row still to be decided, and so is every row of
 * the same outer row whose fate depends on it: a semi join's later pairs, an
 * outer join's null-extended row.  Such rows reach the consumer, in row
 * order, as rows still to be resolved (child_redo), and resolve_input
 * decides each as it is reached, through PostgreSQL's evaluator.  An outer
 * row the outer side still resolves, or whose keys only PostgreSQL's
 * evaluator computes, is taken only once every row before it has been
 * consumed: a batch of join rows never reaches past it.  A row child is read
 * a batch ahead only where reading early costs nothing but time
 * (vexec_state_read_ahead_safe()), else a row at a time.
 *
 * The table is held to get_hash_memory_limit().  Past it the join is a
 * grace hash join: the inner rows go to partitions on disk by bits of their
 * hash, the outer rows follow them, and each partition is joined in turn,
 * split again by the next bits where it still does not fit, as far as the
 * bits go.  Rows then come out in partition order, as PostgreSQL's come out
 * in its batches' order; and the outer side is read whole before the first
 * row comes out, where PostgreSQL's first batch would interleave.
 *
 * A parallel-aware VecHashJoin shares its table among a Gather's
 * participants, as PostgreSQL's Parallel Hash does (nodeHash.c,
 * ExecParallelHashTableAlloc() and its kin; ch_table_engines.md §8 item
 * 15): gp_orca's pass on one node makes it so where vexec says it may
 * (gp_orca_vec.h, shares_table), its inner side split among the
 * participants as its outer side is.  Each participant puts its share of
 * the inner rows into chunks of its own, as the table's (above), and copies
 * each chunk as it fills into the query's DSA area, its values past their
 * Datums into blocks of its own there; past a barrier one participant
 * allocates the buckets, each links its chunks' rows into them, and past
 * another, each probes the one table with its share of the outer rows,
 * through views of the chunks: their columns read in place, but where
 * they are Datums -- or keys that point -- which a view points at the
 * values in its process's mapping of the area.  A participant that comes
 * once the table is built probes it; one that comes while it is built
 * helps.  The shared table holds an inner, a left, a semi or an anti join,
 * an inner row's matches not counted; it is never spilled: vexec shares it
 * where its estimate fits the memory the participants' tables hold
 * together (plan/orca.c), and past that it grows on, as PostgreSQL's table
 * grows past its limit where its batches cannot split.  As PostgreSQL's
 * shared table, it reads the inner side before any outer row, and a
 * participant's rows come out in no order the others' keep.  Without the
 * DSM -- the Gather's plan run without workers -- the join builds its own
 * table, its inner side read whole.
 *
 * Where PostgreSQL leaves a side unread and the side receives a Motion,
 * gp_core's executor would squelch it (pg19/modules/gp_core/gp_motion.c:
 * 1869-1896, 2062-2079), or its senders wait.  A VecHashJoin is no node
 * gp_core's wrappers squelch: a vector parent takes its batches without
 * ExecProcNode.  From V7 it asks gp_core to squelch its subtree
 * (GpCoreApi.squelch_subtree, §3.10), which gp_core does in a fragment
 * whose slices stream, where the join is never run again; elsewhere -- on
 * the coordinator, below a nested loop's inner side -- it reads such a
 * side's Motions to their end, and EXPLAIN ANALYZE counts them.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/detoast.h"
#include "access/htup_details.h"
#include "access/parallel.h"
#include "access/tupmacs.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "common/hashfn.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "port/atomics.h"
#include "port/pg_bitutils.h"
#include "storage/barrier.h"
#include "storage/buffile.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/dsa.h"
#include "utils/fmgroids.h"
#include "utils/injection_point.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/ruleutils.h"
#include "utils/tuplestore.h"
#include "utils/wait_event.h"
#include "varatt.h"

#include "cb_explain.h"
#include "gp_core_api.h"

#include "vexec.h"
#include "vexec_resource.h"
#include "batch/batch.h"
#include "exec/device.h"
#include "exec/exec.h"
#include "exec/keyhash.h"
#include "expr/expr.h"
#include "motion/motion.h"
#include "plan/plan.h"
#include "source/source.h"

/* the grace join's partitions: five bits of the hash a level */
#define HJ_PARTITION_BITS	5
#define HJ_PARTITIONS		(1 << HJ_PARTITION_BITS)
#define HJ_MAX_DEPTH		(32 / HJ_PARTITION_BITS)

/*
 * Rows of the table a chunk holds, a power of two: a row id's low bits its
 * place in its chunk.  The chunk's own, not a batch's (F24).
 */
#define HJ_CHUNK_SHIFT		10
#define HJ_CHUNK_ROWS		(1 << HJ_CHUNK_SHIFT)

/* gp_core's Motion (pg19/include/gp_motion.h) */
#define HJ_MOTION_NAME		"GpMotion"

/* How a key is hashed and compared. */
typedef enum HjKeyKind
{
	HJ_KEY_INT,					/* integers of any width, as int64 */
	HJ_KEY_BITS,				/* one by-value type, equal where its bits are */
	HJ_KEY_BYTES,				/* text of a deterministic collation, bytea */
	HJ_KEY_FMGR					/* the operator's own hash and equality */
} HjKeyKind;

typedef struct HjKey
{
	HjKeyKind	kind;
	VexecDictHashCache dictionaries[2];
	Oid			hashop;
	Oid			collation;
	Oid			type[2];		/* the outer side's key type, the inner's */
	int16		typlen[2];
	bool		typbyval[2];
	bool		eq_pure;		/* its equality may run ahead of PostgreSQL's
								 * order */
	FmgrInfo	hash[2];		/* FMGR: each side's hash function */
	FmgrInfo	eq;				/* FMGR: the operator's function */
} HjKey;

/* A row's key, normalized. */
typedef struct HjKeyVal
{
	union
	{
		int64		i;			/* INT, BITS */
		Datum		d;			/* FMGR */
		const char *p;			/* BYTES */
	}			u;
	int32		len;			/* BYTES */
} HjKeyVal;

/* One directory slot per distinct hash. Full equality is checked against
 * its chain, including different keys with the same 32-bit fingerprint. */
typedef struct HjFingerprint
{
	uint32 hash;
	uint32 head;
} HjFingerprint;

/*
 * A batch of one side's rows, with their keys: a vector child's own batch, a
 * row child's rows, a row resolved alone, or rows read back from a file.
 */
typedef struct HjBatch
{
	VexecBatch *batch;			/* the side's columns */
	int			nrows;
	uint64	   *rows;			/* the rows there are */
	uint64	   *child_dirty;	/* rows the vector child still resolves, or
								 * NULL */
	uint64	   *key_dirty;		/* rows whose keys PostgreSQL's evaluator
								 * computes, as they are reached */
	uint64	   *nullkey;		/* rows with a NULL key: they meet no row */
	uint32	   *hashes;			/* per row */
	uint32	   *probe_heads;	/* clean rows looked up together, in keycxt */
	const VexecVec *probe_dict;	/* outer dictionary for a unique, private build */
	HjKeyVal   *keys;			/* nkeys a row */
	uint8	   *matched;		/* an outer batch's: per row, it met a row */
	MemoryContext keycxt;		/* what the keys point at, beyond the batch */
} HjBatch;

/* One side: its child, its keys, its batches. */
typedef struct HjSide
{
	PlanState  *ps;
	bool		inner;
	int			sidx;			/* 0 outer, 1 inner */
	int			ncols;
	int			first_attno;	/* the scan tuple's attno of its column 1 */
	TupleDesc	desc;			/* the child's result type */
	VexecType **types;
	bool		batches;		/* a vector child that hands up batches */
	bool		read_ahead;		/* a row child read a batch ahead */
	bool		done;			/* the child gave its last row */
	bool		touched;		/* the child was read, or drained */
	VexecBatch *rowbatch;		/* a row child's rows, a file's, a store's */
	VexecNode  *eval;			/* the keys' programs over the side's batch */
	VexecTop   *keys;			/* per key */
	bool		any_lazy_key;
	HjBatch		cur;			/* the child's batch, or rows read */
	HjBatch		one;			/* a row resolved alone */
	VexecBatch *onebatch;
	AttrNumber	spill_key_col;	/* payload attribute holding the int4 key, or 0 */
	int			spill_hash_col;	/* zero-based hash column in the spill tuple */
	TupleDesc	spilldesc;		/* the side's columns, its keys, the hash */
	TupleTableSlot *spillslot;	/* virtual */
	TupleTableSlot *readslot;	/* virtual for fixed spills, otherwise minimal */
	uint32		fixed_spill_size;	/* pointer-free spill record, or zero */
	char	   *spill_record;	/* raw record for repartition */
	char	   *spill_buffer;	/* reusable space for small variable records */
	TupleTableSlot *rowslot;	/* the child's row type, virtual */
	TupleTableSlot *nullslot;	/* the child's row type, minimal */
	Tuplestorestate *nullrows;	/* rows of a NULL key a join keeps */
} HjSide;

/*
 * A chunk of the table: inner rows, their hashes, keys and matches, a
 * HJ_CHUNK_ROWS of each; a shared table's view of one of its chunks points
 * into it, and counts no matches.
 */
typedef struct HjChunk
{
	int64	   *minimum;		/* per-key extrema for an integer <> join qual */
	int64	   *maximum;
	VexecBatch *batch;			/* the inner side's columns, in store shapes */
	int			nrows;
	uint32	   *hashes;
	uint32	   *next;			/* the bucket's next row: rid + 1 */
	uint64	   *matched;		/* VEXEC_WORDS(HJ_CHUNK_ROWS) */
	HjKeyVal   *keys;			/* nkeys a row */
} HjChunk;

/* The barrier's phases of a shared table. */
#define HJS_BUILD		0		/* each participant puts its inner rows in */
#define HJS_ALLOCATE	1		/* one allocates the buckets */
#define HJS_LINK		2		/* each links its chunks' rows into them */
#define HJS_PROBE		3		/* each probes the table with its outer rows */

/* the bytes of a block of a shared table's values, the least */
#define HJS_BLOCK_SIZE	(1024 * 1024)

/* A parallel-aware VecHashJoin's chunk of the DSM: its shared table. */
typedef struct HjShared
{
	Barrier		barrier;
	pg_atomic_uint32 nchunks;	/* chunks numbered */
	pg_atomic_uint64 nrows;		/* rows in them */
	pg_atomic_uint64 memory;	/* their bytes, and their values' blocks' */
	dsa_pointer_atomic chunks;	/* the last chunk copied in, the first of a
								 * list through each one's "next" */
	dsa_pointer_atomic blocks;	/* the last block of values, likewise */
	dsa_pointer heads;			/* a pg_atomic_uint32 a bucket: its first
								 * row, rid + 1 */
	uint32		mask;
} HjShared;

/*
 * A shared table's chunk in the DSA area: a HjChunk's rows, which the
 * participant that made it links (HJS_LINK); then, at offsets HjState
 * keeps, each column's layout and whether it has NULLs, each column's
 * validity and values, and the keys.  A column of Datums holds the
 * dsa_pointers of its values, a key that points the dsa_pointer of its
 * bytes.
 */
typedef struct HjSharedChunk
{
	dsa_pointer next;			/* copied in before it, or InvalidDsaPointer */
	uint32		chunkno;
	int			nrows;
	uint32		hashes[HJ_CHUNK_ROWS];
	uint32		next_row[HJ_CHUNK_ROWS];
} HjSharedChunk;

/* A block of a shared table's values, in the DSA area. */
typedef struct HjSharedBlock
{
	dsa_pointer next;			/* allocated before it */
	Size		size;			/* its bytes, the header's too */
} HjSharedBlock;

#define HJS_BLOCK_HEADER	MAXALIGN(sizeof(HjSharedBlock))

/* A partition of the grace join: its inner rows' file and its outer rows'. */
typedef struct HjPart
{
	BufFile    *inner;
	BufFile    *outer;
	int			depth;			/* the level its rows were split at */
	bool		blocked;		/* join this inner file in bounded blocks */
	bool		more;			/* unread inner rows may follow this block */
} HjPart;

typedef enum HjPhase
{
	HJ_BUILD,					/* the table to build */
	HJ_PROBE,					/* outer rows: the child's, or a partition's */
	HJ_FILL_INNER,				/* right: the table's rows that met none */
	HJ_NEXT_PART,				/* grace: the next partition */
	HJ_NULL_OUTER,				/* left, anti: outer rows of a NULL key */
	HJ_NULL_INNER,				/* right: inner rows of a NULL key */
	HJ_DONE
} HjPhase;

/* a candidate pair's first level */
#define HJ_C_EVAL		0		/* to be evaluated */
#define HJ_C_MATCH		1
#define HJ_C_NO			2
#define HJ_C_UNDECIDED	3

/* a join row */
#define HJ_JR_PAIR		0		/* an outer row and an inner row */
#define HJ_JR_FILL		1		/* an outer row, the inner side NULL */
#define HJ_JR_INNER		2		/* an inner row, the outer side NULL */

#define HJ_JR_UND		0x01	/* still to be decided, as it is reached */
#define HJ_JR_KNOWN		0x02	/* its first level known to match */

/* where a round's inner rows come from */
#define HJ_SRC_NONE		0
#define HJ_SRC_TABLE	1
#define HJ_SRC_BATCH	2

typedef struct HjState
{
	VexecNode	node;			/* first: the join rows, the other quals, the
								 * target list */
	VexecJoinPlan plan;
	JoinType	jointype;
	bool		fill_outer;		/* left, anti */
	bool		fill_inner;		/* right */
	bool		single_match;	/* semi, or inner_unique */
	int			nscan;			/* the scan tuple's columns */
	VexecType **scantypes;
	TupleDesc	scandesc;

	HjSide		side[2];		/* outer, inner */

	/* the keys */
	int			nkeys;
	HjKey	   *keys;
	bool		simple;			/* the hash clauses are the keys' equalities */

	/* the first level: the hash clauses, unless simple, then the join quals */
	List	   *hashclauses;
	List	   *joinqual;
	ExprState  *hashclauses_state;
	ExprState  *joinqual_state;
	VexecNode  *match;			/* their columns and programs */
	int			nl1;
	VexecTop   *l1;
	int			l1_first_lazy;

	/* the table */
	MemoryContext tablecxt;
	Size		memlimit;
	VexecShape *store_shape;	/* per inner column */
	bool	   *store_uniform;	/* every chunk holds it in its store shape */
	HjChunk   **chunks;
	int			nchunks;
	int			maxchunks;
	int64		nrows;			/* rows in the table */
	int64		dense_min;		/* first integer represented in heads */
	uint64		dense_width;	/* nonzero for a direct-address table */
	bool		dense_duplicates;
	uint32	   *dense_rids;	/* high fanout: row IDs between consecutive head offsets */
	uint32		range_at;	/* next row ID position for a partly consumed probe */
	AttrNumber	unequal_col[2]; /* outer and inner residual columns, from 1 */
	AttrNumber	direct_probe_key;
	AttrNumber	direct_probe_qual[2];
	uint64		direct_probe_rejected;
	AttrNumber	slot_key;
	AttrNumber *slot_targets;
	Datum	   *slot_values;
	bool	   *slot_nulls;
	bool		slot_probe_active;
	PlanState  *slot_fallback;
	int			slot_eflags;
	uint64	   *member_bits;	/* exact key-only build, one bit per integer */
	int64		member_first;	/* signed word number of bit zero */
	int			member_words;
	bool		key_only;		/* one entry per distinct key; no inner payload */
	HjFingerprint *fingerprints; /* private sparse build */
	uint64		fingerprint_batches;
	bool		prefetch_probes;
	bool		cache_dict_probes;
	Bitmapset  *defer_outer;		/* input columns projected directly into a parent join */
	int64		deferred_values;
	uint64		probe_dict_id;
	uint32	   *dict_matches;	/* indexed by code: 0 unseen, UINT32_MAX absent, else rid + 1 */
	int			dict_capacity;
	uint64		dict_probes;
	uint32	   *heads;			/* per bucket: its first row, rid + 1 */
	uint32		mask;
	bool		built;			/* the table is made: PostgreSQL's
								 * hj_HashTable */
	Bitmapset  *inner_key_params;	/* PARAM_EXEC ids the inner keys read: a
									 * Hash node's own chgParam */
	bool		outer_not_empty;	/* hj_OuterNotEmpty */
	Size		peak_memory;

	/*
	 * X6: the inner keys lent to the vector scan on the outer side
	 * (exec.h): key jf_key, the scan's relation's column jf_attno; -1 where
	 * none can be lent
	 */
	int			jf_key;
	int			jf_pair_key;
	AttrNumber	jf_attno;
	VexecJoinFilter *jfilter;
	PlanState  *jf_scan;		/* direct probe scan, or a lower join's build scan */
	bool		jf_chain;
	bool		jf_through_probe;
	bool		group_filter;
	bool		filtered_build;	/* a parent may change the keys between rescans */
	bool		jf_lent;
	bool		jf_spill;
	bool		jf_source;		/* VC3: the scan's source takes them */

	/*
	 * a shared table: the DSM's chunk, or NULL for a table of the
	 * participant's own; the chunks it copied in, which it links; its block
	 * of values, and the layout of a chunk in the area
	 */
	HjShared   *shared;
	dsa_area   *area;
	dsa_pointer *own;
	int			nown;
	int			maxown;
	dsa_pointer block;
	char	   *block_base;
	Size		block_used;
	Size		block_size;
	Size		sc_size;
	Size		sc_layout;		/* uint8 a column, then bool a column */
	Size	   *sc_validity;	/* per column */
	Size	   *sc_values;
	Size		sc_keys;
	bool		keys_in_place;	/* no key points: a view reads them there */
	int64		shared_rows;	/* the table's, all participants' */

	/* the grace join */
	bool		spilled;
	int			level;			/* of the files being written */
	BufFile    *parts[2][HJ_PARTITIONS];
	List	   *pending;		/* HjPart, to join, in order */
	HjPart	   *curpart;
	MemoryContext readcxt;		/* a file's rows, read back */
	int			max_depth;
	int64		spilled_parts;
	int64		blocked_builds;
	int64		spilled_rows;

	/* where the join is */
	HjPhase		phase;
	HjBatch    *ob;				/* the outer batch probed, or NULL */
	int			opos;			/* its next row */
	bool		in_one;			/* ob is a resolved row's: cur resumes at
								 * cur_resume */
	int			cur_resume;
	int			inprog;			/* the row whose bucket a round left part
								 * way, or -1 */
	uint32		inprog_next;	/* next link (rid + 1), or remaining range length */
	int64		fill_rid;		/* right: the next table row to look at */

	/* a round: its candidates, its outer rows, its join rows */
	int			c_n;
	int		   *c_outer;
	uint32	   *c_rid;
	uint8	   *c_status;
	int		   *c_idx;
	int			r_n;
	int		   *r_row;
	int		   *r_first;
	int		   *r_count;
	bool	   *r_complete;
	int			jr_n;
	int		   *jr_outer;		/* row of jr_ob, or -1 */
	int		   *jr_inner;		/* rid + 1, or row + 1 of jr_ib, or 0 */
	uint8	   *jr_kind;
	uint8	   *jr_flags;
	int		   *jr_tmp;
	HjBatch    *jr_ob;
	int			jr_src;			/* HJ_SRC_* */
	HjBatch    *jr_ib;
	VexecBatch *candbatch;

	/* figures */
	int64		inner_rows;		/* put in the table */
	int64		join_filtered;	/* pairs the first level turned down */
	bool		squelched;		/* gp_core stopped its sides' Motions; the
								 * counts are the node's stats, which the
								 * coordinator's EXPLAIN prints from the
								 * segments' */
	int64		outer_rows_one; /* outer rows read a row at a time */
	int64		rounds;

	/*
	 * The device strategy (V8c): the node's device side where it may take
	 * it as it begins, else why not; the in-progress row's probe chunk row,
	 * -1 where it walks its bucket; the batch a resolved row's returns to
	 */
	struct HjDevice *dev;
	const char *dev_why;
	int32		inprog_k;
	HjBatch    *resume_ob;
} HjState;

static void hj_begin(CustomScanState *css, EState *estate, int eflags);
static bool prepare_dict_matches(HjState *s, const VexecVec *v);
static TupleTableSlot *hj_exec(CustomScanState *css);
static void hj_end(CustomScanState *css);
static void hj_rescan(CustomScanState *css);
static void hj_explain(CustomScanState *css, List *ancestors, ExplainState *es);
static Size hj_estimate_dsm(CustomScanState *css, ParallelContext *pcxt);
static void hj_initialize_dsm(CustomScanState *css, ParallelContext *pcxt, void *coordinate);
static void hj_reinitialize_dsm(CustomScanState *css, ParallelContext *pcxt, void *coordinate);
static void hj_initialize_worker(CustomScanState *css, shm_toc *toc, void *coordinate);

static const CustomExecMethods hj_exec_methods = {
	.CustomName = VEXEC_HASHJOIN_NAME,
	.BeginCustomScan = hj_begin,
	.ExecCustomScan = hj_exec,
	.EndCustomScan = hj_end,
	.ReScanCustomScan = hj_rescan,
	.EstimateDSMCustomScan = hj_estimate_dsm,
	.InitializeDSMCustomScan = hj_initialize_dsm,
	.ReInitializeDSMCustomScan = hj_reinitialize_dsm,
	.InitializeWorkerCustomScan = hj_initialize_worker,
	.ExplainCustomScan = hj_explain,
};

/* the wait at a shared table's barrier, as pg_stat_activity names it */
static uint32 hj_wait_event = 0;

/* Its methods, for pg_otel_probe's reporter of vector nodes (node.c). */
const CustomExecMethods *
vexec_hashjoin_exec_methods(void)
{
	return &hj_exec_methods;
}

Node *
vexec_create_hashjoin_state(CustomScan *cscan)
{
	HjState    *s = palloc0(sizeof(HjState));

	NodeSetTag(s, T_CustomScanState);
	s->node.css.methods = &hj_exec_methods;
	s->node.kind = VEXEC_NODE_HASHJOIN;
	return (Node *) s;
}

/* ---------------------------------------------------------------------
 * The plan's private list (plan/join.c writes it)
 * ---------------------------------------------------------------------
 */

/*
 * A plan travels as text, to parallel workers and to the segments; a Float
 * is written with its point, or it reads back as an Integer.
 */
List *
vexec_join_plan_encode(const VexecJoinPlan *plan)
{
	List	   *head = list_make5(makeInteger(plan->jointype), makeBoolean(plan->inner_unique),
								  makeInteger(plan->nouter), makeInteger(plan->ninner),
								  makeBoolean(plan->device));

	if (plan->slot_probe)
		head = lappend(head, makeBoolean(true));
	return list_make4(head,
					  plan->hashoperators,
					  plan->hashcollations,
					  makeFloat(psprintf("%.1f", plan->inner_rows)));
}

void
vexec_join_plan_decode(CustomScan *cscan, VexecJoinPlan *plan)
{
	List	   *priv = cscan->custom_private;
	List	   *head;

	if (list_length(priv) != 4)
		elog(ERROR, "vexec: a VecHashJoin plan of %d private items", list_length(priv));
	head = linitial(priv);
	plan->jointype = intVal(linitial(head));
	plan->inner_unique = boolVal(lsecond(head));
	plan->nouter = intVal(lthird(head));
	plan->ninner = intVal(lfourth(head));
	plan->device = list_length(head) > 4 && boolVal(list_nth(head, 4));
	plan->slot_probe = list_length(head) > 5 && boolVal(list_nth(head, 5));
	plan->hashoperators = lsecond(priv);
	plan->hashcollations = lthird(priv);
	plan->inner_rows = floatVal(lfourth(priv));
}

/* ---------------------------------------------------------------------
 * Reading ahead
 * ---------------------------------------------------------------------
 */

static bool
exprs_pure(Node *node)
{
	return vexec_expr_impurity(node, false) == NULL;
}

static bool
states_read_ahead_safe(PlanState **states, int n)
{
	for (int i = 0; i < n; i++)
		if (!vexec_state_read_ahead_safe(states[i]))
			return false;
	return true;
}

/*
 * Whether a child's rows may be read a batch ahead of its parent's asking:
 * reading them early can raise no error and have no side effect that
 * reading them as asked would not, so that nothing but time tells.  Scans,
 * sorts, joins and appends whose every expression is pure (expr/compile.c),
 * and gp_core's Motions, which compute nothing here; vexec's own nodes read
 * as rows by the same rule.  Anything else is read a row at a time.
 *
 * Over the child's plan states, which hold what its plan does not
 * (pg_vector_executor.md §3.22's T3 and T4): a CTE's scan, whose CTE's plan
 * is a subplan of the statement's, read ahead where that plan may be; and a
 * VecAgg, whose output runs its final functions, where it has read its
 * input whole before its first group and its transitions and final
 * functions raise nothing (vexec_agg_read_ahead_safe()).
 */
bool
vexec_state_read_ahead_safe(PlanState *ps)
{
	Plan	   *plan;

	if (ps == NULL)
		return true;
	check_stack_depth();
	plan = ps->plan;
	if (!exprs_pure((Node *) plan->targetlist) ||
		(!exprs_pure((Node *) plan->qual) && !vexec_scan_literal_like_quals(ps)))
		return false;

	switch (nodeTag(plan))
	{
		case T_SeqScan:
		case T_Material:
		case T_Sort:
		case T_IncrementalSort:
		case T_Unique:
		case T_Hash:
		case T_Gather:
		case T_GatherMerge:
			break;
		case T_IndexScan:
			if (!exprs_pure((Node *) ((IndexScan *) plan)->indexqual) ||
				!exprs_pure((Node *) ((IndexScan *) plan)->indexorderby))
				return false;
			break;
		case T_IndexOnlyScan:
			if (!exprs_pure((Node *) ((IndexOnlyScan *) plan)->indexqual) ||
				!exprs_pure((Node *) ((IndexOnlyScan *) plan)->recheckqual) ||
				!exprs_pure((Node *) ((IndexOnlyScan *) plan)->indexorderby))
				return false;
			break;
		case T_BitmapHeapScan:
			if (!exprs_pure((Node *) ((BitmapHeapScan *) plan)->bitmapqualorig))
				return false;
			break;
		case T_BitmapIndexScan:
			if (!exprs_pure((Node *) ((BitmapIndexScan *) plan)->indexqual))
				return false;
			break;
		case T_BitmapAnd:
			if (!states_read_ahead_safe(((BitmapAndState *) ps)->bitmapplans,
										((BitmapAndState *) ps)->nplans))
				return false;
			break;
		case T_BitmapOr:
			if (!states_read_ahead_safe(((BitmapOrState *) ps)->bitmapplans,
										((BitmapOrState *) ps)->nplans))
				return false;
			break;
		case T_Result:
			if (!exprs_pure(((Result *) plan)->resconstantqual))
				return false;
			break;
		case T_Append:
			if (!states_read_ahead_safe(((AppendState *) ps)->appendplans,
										((AppendState *) ps)->as_nplans))
				return false;
			break;
		case T_MergeAppend:
			if (!states_read_ahead_safe(((MergeAppendState *) ps)->mergeplans,
										((MergeAppendState *) ps)->ms_nplans))
				return false;
			break;
		case T_SubqueryScan:
			if (!vexec_state_read_ahead_safe(((SubqueryScanState *) ps)->subplan))
				return false;
			break;
		case T_CteScan:
			/* the CTE's own rows then read early too */
			if (!vexec_state_read_ahead_safe(((CteScanState *) ps)->cteplanstate))
				return false;
			break;
		case T_NestLoop:
			if (!exprs_pure((Node *) ((Join *) plan)->joinqual))
				return false;
			break;
		case T_MergeJoin:
			if (!exprs_pure((Node *) ((Join *) plan)->joinqual) ||
				!exprs_pure((Node *) ((MergeJoin *) plan)->mergeclauses))
				return false;
			break;
		case T_HashJoin:
			if (!exprs_pure((Node *) ((Join *) plan)->joinqual) ||
				!exprs_pure((Node *) ((HashJoin *) plan)->hashclauses) ||
				!exprs_pure((Node *) ((HashJoin *) plan)->hashkeys))
				return false;
			break;
		case T_Limit:
			if (!exprs_pure(((Limit *) plan)->limitOffset) ||
				!exprs_pure(((Limit *) plan)->limitCount))
				return false;
			break;
		case T_CustomScan:
			{
				CustomScan *cscan = (CustomScan *) plan;
				ListCell   *lc;

				if (strcmp(cscan->methods->CustomName, HJ_MOTION_NAME) == 0)
					return true;	/* a receiving Motion computes nothing here */
				if (!vexec_is_vector_node(plan))
					return false;
				if (cscan->methods == vexec_agg_methods() && !vexec_agg_read_ahead_safe(ps))
					return false;
				if (!exprs_pure((Node *) cscan->custom_exprs))
					return false;
				/* a Vec Append's children past its first (§3.22's T6) */
				foreach(lc, ((CustomScanState *) ps)->custom_ps)
					if (!vexec_state_read_ahead_safe(lfirst(lc)))
						return false;
				break;
			}
		default:
			return false;
	}
	return vexec_state_read_ahead_safe(outerPlanState(ps)) &&
		vexec_state_read_ahead_safe(innerPlanState(ps));
}

/* ---------------------------------------------------------------------
 * Keys
 * ---------------------------------------------------------------------
 */

/* How an equality operator lets its keys be hashed and compared. */
static HjKeyKind
key_kind(HjKey *k)
{
	switch (get_opcode(k->hashop))
	{
		case F_INT2EQ:
		case F_INT4EQ:
		case F_INT8EQ:
		case F_INT24EQ:
		case F_INT42EQ:
		case F_INT28EQ:
		case F_INT82EQ:
		case F_INT48EQ:
		case F_INT84EQ:
			if (k->typbyval[0] && k->typbyval[1] &&
				(k->typlen[0] == 2 || k->typlen[0] == 4 || k->typlen[0] == 8) &&
				(k->typlen[1] == 2 || k->typlen[1] == 4 || k->typlen[1] == 8))
				return HJ_KEY_INT;
			break;
		case F_OIDEQ:
		case F_BOOLEQ:
		case F_CHAREQ:
		case F_DATE_EQ:
		case F_TIME_EQ:
		case F_TIMESTAMP_EQ:
		case F_TIMESTAMPTZ_EQ:
		case F_CASH_EQ:
			if (getBaseType(k->type[0]) == getBaseType(k->type[1]) && k->typbyval[0] &&
				k->typlen[0] == k->typlen[1])
				return HJ_KEY_BITS;
			break;
		case F_BYTEAEQ:
			return HJ_KEY_BYTES;
		case F_TEXTEQ:
			if (!OidIsValid(k->collation) || get_collation_isdeterministic(k->collation))
				return HJ_KEY_BYTES;
			break;
		default:
			break;
	}
	return HJ_KEY_FMGR;
}

/* A by-value key's bits: its type's bytes only (vecagg.c's key_bits()). */
static inline int64
key_bits(Datum d, int16 typlen)
{
	switch (typlen)
	{
		case 1:
			return (int64) (d & 0xFF);
		case 2:
			return (int64) (d & 0xFFFF);
		case 4:
			return (int64) (d & UINT64CONST(0xFFFFFFFF));
		default:
			return (int64) d;
	}
}

static inline int64
key_int(Datum d, int16 typlen)
{
	switch (typlen)
	{
		case 2:
			return DatumGetInt16(d);
		case 4:
			return DatumGetInt32(d);
		default:
			return DatumGetInt64(d);
	}
}

/* One key's hash: both sides hash alike what they compare alike. */
static inline uint32
key_hash(HjKey *k, int sidx, const HjKeyVal *v)
{
	switch (k->kind)
	{
		case HJ_KEY_INT:
		case HJ_KEY_BITS:
			return (uint32) murmurhash64((uint64) v->u.i);
		case HJ_KEY_BYTES:
			return vexec_hash_bytes(v->u.p, v->len);	/* C4 */
		default:
			return DatumGetUInt32(FunctionCall1Coll(&k->hash[sidx], k->collation, v->u.d));
	}
}

/* Whether an outer key and an inner key are equal by the operator. */
static inline bool
key_equal(HjKey *k, const HjKeyVal *o, const HjKeyVal *i)
{
	switch (k->kind)
	{
		case HJ_KEY_INT:
		case HJ_KEY_BITS:
			return o->u.i == i->u.i;
		case HJ_KEY_BYTES:
			return o->len == i->len && memcmp(o->u.p, i->u.p, o->len) == 0;
		default:
			return DatumGetBool(FunctionCall2Coll(&k->eq, k->collation, o->u.d, i->u.d));
	}
}

static inline bool
keys_equal(HjState *s, const HjKeyVal *o, const HjKeyVal *i)
{
	for (int k = 0; k < s->nkeys; k++)
		if (!key_equal(&s->keys[k], &o[k], &i[k]))
			return false;
	return true;
}

/*
 * A key's Datum into its normalized value.  With copy, what it points at is
 * copied into cxt; else it points where the Datum does, a detoasted value
 * into cxt.
 */
static void
key_from_datum(HjKey *k, int sidx, Datum d, HjKeyVal *v, MemoryContext cxt, bool copy)
{
	switch (k->kind)
	{
		case HJ_KEY_INT:
			v->u.i = key_int(d, k->typlen[sidx]);
			break;
		case HJ_KEY_BITS:
			v->u.i = key_bits(d, k->typlen[sidx]);
			break;
		case HJ_KEY_BYTES:
			{
				MemoryContext old = MemoryContextSwitchTo(cxt);
				varlena    *vl = (varlena *) DatumGetPointer(d);
				bool		toasted = VARATT_IS_EXTENDED(vl);

				if (toasted)
					vl = pg_detoast_datum_packed(vl);
				v->len = VARSIZE_ANY_EXHDR(vl);
				if (copy && !toasted)
				{
					char	   *p = palloc(Max(v->len, 1));

					memcpy(p, VARDATA_ANY(vl), v->len);
					v->u.p = p;
				}
				else
					v->u.p = VARDATA_ANY(vl);
				MemoryContextSwitchTo(old);
				break;
			}
		default:
			if (copy && !k->typbyval[sidx])
			{
				MemoryContext old = MemoryContextSwitchTo(cxt);

				v->u.d = datumCopy(d, false, k->typlen[sidx]);
				MemoryContextSwitchTo(old);
			}
			else
				v->u.d = d;
			break;
	}
}

/* ---------------------------------------------------------------------
 * Side batches
 * ---------------------------------------------------------------------
 */

static void
hjbatch_init(HjState *s, HjBatch *hb)
{
	MemoryContext mcxt = s->node.mcxt;

	hb->hashes = MemoryContextAllocZero(mcxt, sizeof(uint32) * VEXEC_BATCH_ROWS);
	hb->keys = MemoryContextAllocZero(mcxt, sizeof(HjKeyVal) * Max(s->nkeys, 1) * VEXEC_BATCH_ROWS);
	hb->matched = MemoryContextAllocZero(mcxt, VEXEC_BATCH_ROWS);
	hb->keycxt = AllocSetContextCreate(mcxt, "VecHashJoin keys", ALLOCSET_DEFAULT_SIZES);
}

/*
 * A side batch begun over a batch of nrows rows, every row there and none
 * keyed yet.  Its bitmaps are in the side's work batch, reset here: a side
 * has one batch of its own at a time, and a resolved row's beside it.
 */
static void
hjbatch_begin(HjSide *side, HjBatch *hb, VexecBatch *batch, int nrows, bool reset_work)
{
	VexecBatch *w = side->eval->work;

	if (reset_work)
		vexec_batch_reset(w);
	MemoryContextReset(hb->keycxt);
	hb->batch = batch;
	hb->probe_dict = NULL;
	hb->probe_heads = NULL;
	hb->nrows = nrows;
	hb->rows = vexec_bitmap_alloc(w, Max(nrows, 1), true);
	if (nrows % 64 != 0)
		hb->rows[nrows / 64] &= (UINT64CONST(1) << (nrows % 64)) - 1;
	hb->child_dirty = NULL;
	hb->key_dirty = vexec_bitmap_alloc(w, Max(nrows, 1), false);
	hb->nullkey = vexec_bitmap_alloc(w, Max(nrows, 1), false);
	memset(hb->matched, 0, Max(nrows, 1));
}

static inline uint32
fingerprint_slot(const HjState *s, uint32 hash)
{
	uint32 slot = hash & s->mask;

	while (s->fingerprints[slot].head && s->fingerprints[slot].hash != hash)
		slot = (slot + 1) & s->mask;
	return slot;
}

static inline uint32
hash_head(const HjState *s, uint32 hash)
{
	if (s->fingerprints)
		return s->fingerprints[fingerprint_slot(s, hash)].head;
	return s->heads[hash & s->mask];
}

/* Load the first slot for independent probes together. Only collisions
 * participate in subsequent rounds. No build key or payload is touched. */
static void
probe_fingerprints(HjState *s, HjBatch *hb, const uint64 *clean)
{
	hb->probe_heads = MemoryContextAlloc(hb->keycxt, hb->nrows * sizeof(uint32));
	for (int w = 0; w < VEXEC_WORDS(hb->nrows); w++)
	{
		uint64 pending = clean[w] & ~hb->nullkey[w];
		uint32 slots[64];
		int base = w * 64;

		for (uint64 bits = pending; bits; bits &= bits - 1)
		{
			int i = pg_rightmost_one_pos64(bits);

			slots[i] = hb->hashes[base + i] & s->mask;
			__builtin_prefetch(&s->fingerprints[slots[i]]);
		}
		while (pending)
		{
			uint64 retry = 0;

			for (uint64 bits = pending; bits; bits &= bits - 1)
			{
				int i = pg_rightmost_one_pos64(bits);
				HjFingerprint entry = s->fingerprints[slots[i]];

				if (!entry.head || entry.hash == hb->hashes[base + i])
					hb->probe_heads[base + i] = entry.head;
				else
				{
					slots[i] = (slots[i] + 1) & s->mask;
					retry |= UINT64CONST(1) << i;
				}
			}
			pending = retry;
		}
	}
	s->fingerprint_batches++;
}

/*
 * The keys of a side batch's rows that need nothing resolved first: their
 * programs a batch at a time, then each row's values normalized and hashed.
 * A row a kernel could not compute, or whose keys have a row-by-row
 * program, is key_dirty: PostgreSQL's evaluator computes its keys when the
 * row is reached.  The programs run ahead of PostgreSQL's order -- not
 * exactly: an InitPlan behind a key runs where a row reaches it (eval.c).
 */
static void
batch_keys(HjState *s, HjSide *side, HjBatch *hb)
{
	VexecNode  *ev = side->eval;
	int			n = hb->nrows;
	int			sidx = side->sidx;
	bool		need_hash = !s->dense_width && (side->inner || !s->member_bits);
	VexecVec  **cols = palloc0(sizeof(VexecVec *) * Max(s->nkeys, 1));
	VexecEval	e;
	uint64	   *active;
	uint64	   *clean;
	int			k;

	ev->in = hb->batch;
	ev->loaded_row = -1;
	active = hb->child_dirty != NULL ?
		vexec_bits_andnot(ev->work, hb->rows, hb->child_dirty, n) :
		vexec_bits_copy(ev->work, hb->rows, n);
	memset(&e, 0, sizeof(e));
	e.node = ev;
	e.in = hb->batch;
	e.work = ev->work;
	e.nrows = n;
	e.redo = vexec_bitmap_alloc(ev->work, n, false);
	e.exact = false;
	e.econtext = ev->eager_econtext;
	if (vexec_bits_any(active, n))
		for (k = 0; k < s->nkeys; k++)
			if (side->keys[k].eager != NULL)
				cols[k] = vexec_eval(&e, side->keys[k].eager, active);
	ResetExprContext(ev->eager_econtext);

	vexec_bits_or_into(hb->key_dirty, e.redo, n);
	if (side->any_lazy_key)
		vexec_bits_or_into(hb->key_dirty, active, n);
	clean = vexec_bits_andnot(ev->work, active, hb->key_dirty, n);

	for (int r = vexec_bits_next(clean, n, 0); r >= 0; r = vexec_bits_next(clean, n, r + 1))
		hb->hashes[r] = 0;
	for (k = 0; k < s->nkeys && vexec_bits_any(clean, n); k++)
	{
		HjKey	   *key = &s->keys[k];
		VexecVec   *v = cols[k];
		bool		ints;
		const VexecVec *dict = key->kind == HJ_KEY_BYTES && v->encoding == VEXEC_DICT ?
			v->dictionary : NULL;
		const uint32 *hashes = NULL;

		if (dict && (dict->shape.layout == VEXEC_VIEW || dict->shape.layout == VEXEC_OFFSETS) &&
			(Size) dict->nvalues <= s->memlimit / (2 * sizeof(uint32) * s->nkeys))
			hashes = vexec_dict_key_hashes(&key->dictionaries[sidx], s->node.mcxt, v, n);
		if (hashes && !side->inner && s->cache_dict_probes && !s->spilled &&
			!vexec_bits_any(hb->key_dirty, n) &&
			(!s->built || prepare_dict_matches(s, v)))
		{
			hb->probe_dict = v;
			if (s->built)
			{
				/* The dictionary supplies both the bytes and the hash on a cache miss. */
				for (int r = vexec_bits_next(clean, n, 0); r >= 0; r = vexec_bits_next(clean, n, r + 1))
					if (vexec_vec_isnull(v, r))
						vexec_bit_set(hb->nullkey, r);
				pfree(cols);
				return;
			}
			/* A prefetched outer batch still needs ordinary keys if the build spills. */
		}
		ints = (key->kind == HJ_KEY_INT || key->kind == HJ_KEY_BITS) &&
			v->encoding == VEXEC_FLAT && v->shape.layout == VEXEC_FIXED &&
			!v->shape.arrow_values && v->shape.width == v->shape.stride &&
			v->shape.width == key->typlen[sidx];
		for (int r = vexec_bits_next(clean, n, 0); r >= 0; r = vexec_bits_next(clean, n, r + 1))
		{
			HjKeyVal   *kv = &hb->keys[r * s->nkeys + k];

			if (vexec_bit(hb->nullkey, r))
				continue;
			if (vexec_vec_isnull(v, r))
			{
				vexec_bit_set(hb->nullkey, r);
				continue;
			}
			if (hashes)
			{
				int			code = v->codes[r];
				Size		len;

				vexec_vec_value_bytes(dict, code, &kv->u.p, &len);
				kv->len = (int32) len;
				hb->hashes[r] = pg_rotate_left32(hb->hashes[r], 1) ^ hashes[code];
				continue;
			}
			if (ints)
			{
				switch (v->shape.width)
				{
					case 1:
						kv->u.i = ((const uint8 *) v->values)[r];
						break;
					case 2:
						kv->u.i = key->kind == HJ_KEY_INT ? (int64) ((const int16 *) v->values)[r] :
							(int64) (uint16) ((const int16 *) v->values)[r];
						break;
					case 4:
						kv->u.i = key->kind == HJ_KEY_INT ? (int64) ((const int32 *) v->values)[r] :
							(int64) (uint32) ((const int32 *) v->values)[r];
						break;
					default:
						kv->u.i = ((const int64 *) v->values)[r];
						break;
				}
			}
			else if (key->kind == HJ_KEY_BYTES && v->encoding == VEXEC_FLAT &&
					 (v->shape.layout == VEXEC_VIEW || v->shape.layout == VEXEC_OFFSETS))
			{
				const char *p;
				Size		len;

				vexec_vec_value_bytes(v, r, &p, &len);
				kv->u.p = p;
				kv->len = (int32) len;
			}
			else
			{
				bool		isnull;
				Datum		d = vexec_vec_datum(ev->work, v, r, &isnull);

				key_from_datum(key, sidx, d, kv, hb->keycxt, false);
			}
			if (need_hash)
				hb->hashes[r] = pg_rotate_left32(hb->hashes[r], 1) ^ key_hash(key, sidx, kv);
		}
	}
	if (need_hash)
		for (int r = vexec_bits_next(clean, n, 0); r >= 0; r = vexec_bits_next(clean, n, r + 1))
			if (!vexec_bit(hb->nullkey, r))
				hb->hashes[r] = murmurhash32(hb->hashes[r]);
	if (s->fingerprints && !side->inner && n >= 32 &&
		!vexec_bits_any(hb->key_dirty, n) && !hb->child_dirty)
		probe_fingerprints(s, hb, clean);
	pfree(cols);
}

/* A row of a side batch into the side's slot, as scan tuple columns. */
static void
side_load_row(HjSide *side, HjBatch *hb, int row)
{
	side->eval->in = hb->batch;
	side->eval->loaded_row = -1;
	vexec_node_load_input(side->eval, row);
}

/*
 * A row's keys by PostgreSQL's evaluator, in their order, over the side's
 * slot: false at the first NULL key, after which a strict hash evaluates
 * none (execExpr.c, ExecBuildHash32Expr).
 */
static bool
row_keys(HjState *s, HjSide *side, HjKeyVal *kv, uint32 *hash, MemoryContext cxt)
{
	ExprContext *econtext = side->eval->eager_econtext;
	uint32		h = 0;

	for (int k = 0; k < s->nkeys; k++)
	{
		bool		isnull;
		Datum		d = ExecEvalExprSwitchContext(side->keys[k].state, econtext, &isnull);

		if (isnull)
		{
			ResetExprContext(econtext);
			return false;
		}
		key_from_datum(&s->keys[k], side->sidx, d, &kv[k], cxt, true);
		if (!s->dense_width && (side->inner || !s->member_bits))
			h = pg_rotate_left32(h, 1) ^ key_hash(&s->keys[k], side->sidx, &kv[k]);
	}
	ResetExprContext(econtext);
	*hash = murmurhash32(h);
	return true;
}

/* A row the vector child resolved, into the side's one-row batch. */
static void
side_one_from_slot(HjState *s, HjSide *side, TupleTableSlot *slot)
{
	VexecBatch *b = side->onebatch;

	slot_getsomeattrs(slot, side->ncols);
	vexec_batch_reset(b);
	vexec_batch_begin_rows_limit(b, 1);
	vexec_batch_add_values(b, slot->tts_values, slot->tts_isnull);
	if (!side->inner)
		vexec_batch_apply_config(b, &s->node.layout);
	hjbatch_begin(side, &side->one, b, 1, false);
}

/*
 * An inner join with plain integer slot columns can discard a row when
 * its direct-address chain has no witness for the strict inequality.
 * Surviving rows still pass through the regular join in chain order.
 */
static bool
direct_probe_has_match(HjState *s, TupleTableSlot *slot)
{
	AttrNumber	outer_col = s->direct_probe_qual[0];
	int			inner_col = s->direct_probe_qual[1] - 1;
	bool		isnull;
	Datum		key = slot_getattr(slot, s->direct_probe_key, &isnull);
	uint64		index;
	uint32		link;
	Datum		value;
	int64		outer;
	int			rejected = 0;

	if (isnull)
		return false;
	s->outer_not_empty = true;
	index = (uint64) key_int(key, s->keys[0].typlen[0]) - (uint64) s->dense_min;
	if (index >= s->dense_width || (link = s->heads[index]) == 0)
		return false;
	value = slot_getattr(slot, outer_col, &isnull);
	outer = isnull ? 0 : key_int(value, TupleDescAttr(slot->tts_tupleDescriptor, outer_col - 1)->attlen);
	while (link != 0)
	{
		uint32		rid = link - 1;
		HjChunk    *chunk = s->chunks[rid >> HJ_CHUNK_SHIFT];
		int			row = rid & (HJ_CHUNK_ROWS - 1);
		VexecVec   *col = &chunk->batch->cols[inner_col];
		bool		build_null;

		if (!isnull)
		{
			Datum inner = vexec_vec_datum(chunk->batch, col, row, &build_null);

			if (!build_null && outer != key_int(inner, col->type->typlen))
				return true;
		}
		rejected++;
		link = chunk->next[row];
		CHECK_FOR_INTERRUPTS();
	}
	s->join_filtered += rejected;
	return false;
}

/*
 * The side's next batch from its child: a vector child's batch as it is,
 * the rows it still resolves marked; a row child's rows, a batch of them
 * where they may be read ahead, else one.  False at the child's end.
 */
static bool
side_next(HjState *s, HjSide *side)
{
	HjBatch    *hb = &side->cur;

	if (side->done)
		return false;
	side->touched = true;
	if (side->batches)
	{
		VexecNode  *child = (VexecNode *) side->ps;
		VexecBatch *b;
		int			n;

		for (;;)
		{
			b = vexec_next_batch(side->ps);
			if (b == NULL)
			{
				side->done = true;
				return false;
			}
			if (b->nrows > 0)
				break;
		}
		n = b->nrows;
		hjbatch_begin(side, hb, b, n, true);
		if (b->selection != NULL)
			memcpy(hb->rows, b->selection, sizeof(uint64) * VEXEC_WORDS(n));
		if (vexec_bits_any(child->redo, n) ||
			(child->child_redo != NULL && vexec_bits_any(child->child_redo, n)))
		{
			hb->child_dirty = vexec_bits_copy(side->eval->work, child->redo, n);
			if (child->child_redo != NULL)
				vexec_bits_or_into(hb->child_dirty, child->child_redo, n);
			vexec_bits_or_into(hb->rows, hb->child_dirty, n);
		}
	}
	else
	{
		VexecBatch *b = side->rowbatch;
		int			max = side->read_ahead ? vexec_batch_rows : 1;
		bool		direct = !side->inner && s->direct_probe_key &&
			s->dense_width && !s->dense_rids;

		vexec_batch_reset(b);
		vexec_batch_begin_rows_limit(b, max);
		while (b->nrows < max)
		{
			TupleTableSlot *slot = ExecProcNode(side->ps);

			if (TupIsNull(slot))
			{
				side->done = true;
				break;
			}
			if (direct && !direct_probe_has_match(s, slot))
			{
				s->outer_rows_one++;
				s->direct_probe_rejected++;
				CHECK_FOR_INTERRUPTS();
				continue;
			}
			slot_getsomeattrs(slot, side->ncols);
			vexec_batch_add_values(b, slot->tts_values, slot->tts_isnull);
		}
		if (b->nrows == 0)
			return false;
		if (!side->inner)
		{
			vexec_batch_apply_config(b, &s->node.layout);
			if (!side->read_ahead)
				s->outer_rows_one++;
		}
		hjbatch_begin(side, hb, b, b->nrows, true);
	}
	batch_keys(s, side, hb);
	return true;
}

/* A side batch's row as the side's child gave it, in the side's row slot. */
static TupleTableSlot *
batch_row_slot(HjSide *side, HjBatch *hb, int row)
{
	TupleTableSlot *rs = side->rowslot;

	ExecClearTuple(rs);
	for (int i = 0; i < side->ncols; i++)
		rs->tts_values[i] = vexec_vec_datum(side->eval->work, &hb->batch->cols[i], row,
											&rs->tts_isnull[i]);
	return ExecStoreVirtualTuple(rs);
}

/* A row of a NULL key a join keeps for its end, in its side's store. */
static void
keep_null_row(HjState *s, HjSide *side, TupleTableSlot *row)
{
	if (side->nullrows == NULL)
	{
		MemoryContext old = MemoryContextSwitchTo(s->node.mcxt);

		side->nullrows = tuplestore_begin_heap(true, false, vexec_spill_kb(work_mem));
		MemoryContextSwitchTo(old);
	}
	tuplestore_puttupleslot(side->nullrows, row);
}

/* ---------------------------------------------------------------------
 * Columns of join rows
 * ---------------------------------------------------------------------
 */

/* An all-NULL column, in its type's build shape. */
static void
vec_nulls(VexecBatch *db, VexecVec *dst, int n)
{
	VexecShape	shape;

	vexec_type_build_shape(dst->type, &shape);
	vexec_vec_init(db, dst, &shape, n);
	dst->validity = vexec_bitmap_alloc(db, n, false);
}

/* A Datum at row j of a column in its type's build shape. */
static void
vec_put_datum(VexecBatch *db, VexecVec *dst, int j, Datum d)
{
	const VexecType *type = dst->type;

	switch (dst->shape.layout)
	{
		case VEXEC_FIXED:
			{
				char	   *p = (char *) dst->values + (Size) j * dst->shape.stride;

				if (type->typbyval)
					store_att_byval(p, d, type->typlen);
				else
					memcpy(p, DatumGetPointer(d), type->typlen);
				break;
			}
		case VEXEC_BYTE_BOOL:
			((uint8 *) dst->values)[j] = DatumGetBool(d) ? 1 : 0;
			break;
		case VEXEC_DATUM:
			((Datum *) dst->values)[j] = d;
			break;
		default:
			elog(ERROR, "vexec: a join row column of layout %d", dst->shape.layout);
	}
}

/* Rows of a column into another by index, through their Datums. */
static void
vec_take_datums(VexecBatch *db, VexecVec *dst, const VexecVec *src, const int *idx, int n)
{
	VexecShape	shape;

	vexec_type_build_shape(dst->type, &shape);
	vexec_vec_init(db, dst, &shape, n);
	dst->validity = vexec_bitmap_alloc(db, n, true);
	for (int j = 0; j < n; j++)
	{
		bool		isnull;
		Datum		d;

		if (idx[j] < 0)
		{
			vexec_bit_clear(dst->validity, j);
			continue;
		}
		d = vexec_vec_datum(db, src, idx[j], &isnull);
		if (isnull)
			vexec_bit_clear(dst->validity, j);
		else
			vec_put_datum(db, dst, j, d);
	}
}

/*
 * Rows of a column into another, by index: dst's row j is src's row
 * idx[j], or NULL where idx[j] < 0.  Fixed-width values are copied;
 * varlena values are pointed at where they lie, which outlives the join
 * rows: the side's batch, or the table.
 */
static void
vec_take(VexecBatch *db, VexecVec *dst, const VexecVec *src, const int *idx, int n)
{
	const VexecType *type = dst->type;
	bool		anynull = false;
	bool		need_validity;
	int			j;

	for (j = 0; j < n && !anynull; j++)
		anynull = idx[j] < 0;

	if (src->encoding == VEXEC_CONST)
	{
		if (!anynull)
		{
			*dst = *src;
			dst->type = type;
			return;
		}
		vec_take_datums(db, dst, src, idx, n);
		return;
	}
	need_validity = src->validity != NULL || anynull;
	if (src->encoding == VEXEC_DICT)
	{
		*dst = *src;
		dst->type = type;
		dst->nvalues = n;
		dst->codes = vexec_batch_alloc0(db, sizeof(int32) * Max(n, 1));
		dst->validity = need_validity ? vexec_bitmap_alloc(db, n, false) : NULL;
		for (j = 0; j < n; j++)
		{
			if (idx[j] < 0)
				continue;
			dst->codes[j] = src->codes[idx[j]];
			if (dst->validity != NULL && !vexec_vec_isnull(src, idx[j]))
				vexec_bit_set(dst->validity, j);
		}
		return;
	}

	switch (src->shape.layout)
	{
		case VEXEC_FIXED:
		case VEXEC_SCALED:
			{
				Size		stride = src->shape.stride;
				Size		width = src->shape.width;
				const char *sv = src->values;
				char	   *dv;

				vexec_vec_init(db, dst, &src->shape, n);
				dv = dst->values;
				for (j = 0; j < n; j++)
					if (idx[j] >= 0)
						memcpy(dv + (Size) j * stride, sv + (Size) idx[j] * stride, width);
				break;
			}
		case VEXEC_BYTE_BOOL:
			vexec_vec_init(db, dst, &src->shape, n);
			for (j = 0; j < n; j++)
				if (idx[j] >= 0)
					((uint8 *) dst->values)[j] = ((const uint8 *) src->values)[idx[j]];
			break;
		case VEXEC_BIT_BOOL:
			vexec_vec_init(db, dst, &src->shape, n);
			for (j = 0; j < n; j++)
				if (idx[j] >= 0 && vexec_bit((const uint64 *) src->values, idx[j]))
					vexec_bit_set((uint64 *) dst->values, j);
			break;
		case VEXEC_DATUM:
			vexec_vec_init(db, dst, &src->shape, n);
			for (j = 0; j < n; j++)
				if (idx[j] >= 0)
					((Datum *) dst->values)[j] = ((const Datum *) src->values)[idx[j]];
			break;
		case VEXEC_VIEW:
			vexec_vec_init(db, dst, &src->shape, n);
			dst->buffers = src->buffers;
			dst->buffer_sizes = src->buffer_sizes;
			dst->nbuffers = src->nbuffers;
			for (j = 0; j < n; j++)
				if (idx[j] >= 0)
					((VexecView *) dst->values)[j] = ((const VexecView *) src->values)[idx[j]];
			if (src->datums != NULL)
			{
				dst->datums = vexec_batch_alloc0(db, sizeof(Datum) * Max(n, 1));
				for (j = 0; j < n; j++)
					if (idx[j] >= 0)
						dst->datums[j] = src->datums[idx[j]];
			}
			break;
		case VEXEC_OFFSETS:
			{
				/* views over the offsets' one buffer, shared */
				VexecShape	view = {VEXEC_VIEW, false, 0, 0, 0};
				const int32 *off = (const int32 *) src->values;

				vexec_vec_init(db, dst, &view, n);
				dst->buffers = src->buffers;
				dst->buffer_sizes = src->buffer_sizes;
				dst->nbuffers = 1;
				for (j = 0; j < n; j++)
				{
					VexecView  *vw = &((VexecView *) dst->values)[j];
					int32		len;
					const char *p;

					if (idx[j] < 0 || vexec_vec_isnull(src, idx[j]))
						continue;
					len = off[idx[j] + 1] - off[idx[j]];
					p = src->buffers[0] + off[idx[j]];
					vw->inlined.size = len;
					if (len <= VEXEC_VIEW_INLINE)
						memcpy(vw->inlined.data, p, len);
					else
					{
						memcpy(vw->ref.prefix, p, 4);
						vw->ref.buffer_index = 0;
						vw->ref.offset = off[idx[j]];
					}
				}
				if (src->datums != NULL)
				{
					dst->datums = vexec_batch_alloc0(db, sizeof(Datum) * Max(n, 1));
					for (j = 0; j < n; j++)
						if (idx[j] >= 0)
							dst->datums[j] = src->datums[idx[j]];
				}
				break;
			}
	}
	dst->type = type;
	if (need_validity)
	{
		dst->validity = vexec_bitmap_alloc(db, n, false);
		for (j = 0; j < n; j++)
			if (idx[j] >= 0 && !vexec_vec_isnull(src, idx[j]))
				vexec_bit_set(dst->validity, j);
	}
}

/*
 * An inner column of join rows, from the table: rid1[j] is row j's table
 * row plus one, or 0 for NULL.  Fixed-width values are copied, varlena ones
 * pointed at in the table; a column some chunk holds as Datums comes out as
 * Datums.
 */
static void
gather_table(HjState *s, VexecBatch *db, VexecVec *dst, int col, const int *rid1, int n)
{
	VexecShape	shape = s->store_shape[col];
	const VexecType *type = dst->type;
	bool		any_null = false;

	if (!s->store_uniform[col])
	{
		VexecShape	datum = {VEXEC_DATUM, false, 0, 0, 0};

		shape = datum;
	}
	vexec_vec_init(db, dst, &shape, n);
	dst->type = type;
	for (int j = 0; j < n; j++)
	{
		uint32		rid;
		HjChunk    *ch;
		int			r;
		const VexecVec *v;

		if (rid1[j] <= 0)
		{
			any_null = true;
			continue;
		}
		rid = (uint32) (rid1[j] - 1);
		ch = s->chunks[rid >> HJ_CHUNK_SHIFT];
		r = rid & (HJ_CHUNK_ROWS - 1);
		v = &ch->batch->cols[col];
		if (vexec_vec_isnull(v, r))
		{
			any_null = true;
			continue;
		}
		if (v->shape.layout != shape.layout)
		{
			bool		isnull;

			((Datum *) dst->values)[j] = vexec_vec_datum(db, v, r, &isnull);
			continue;
		}
		switch (shape.layout)
		{
			case VEXEC_FIXED:
			case VEXEC_SCALED:
				memcpy((char *) dst->values + (Size) j * shape.stride,
					   (const char *) v->values + (Size) r * shape.stride, shape.width);
				break;
			case VEXEC_BYTE_BOOL:
				((uint8 *) dst->values)[j] = ((const uint8 *) v->values)[r];
				break;
			default:
				((Datum *) dst->values)[j] = ((const Datum *) v->values)[r];
				break;
		}
	}
	if (any_null)
	{
		dst->validity = vexec_bitmap_alloc(db, n, false);
		for (int j = 0; j < n; j++)
		{
			uint32		rid;

			if (rid1[j] <= 0)
				continue;
			rid = (uint32) (rid1[j] - 1);
			if (!vexec_vec_isnull(&s->chunks[rid >> HJ_CHUNK_SHIFT]->batch->cols[col],
								  rid & (HJ_CHUNK_ROWS - 1)))
				vexec_bit_set(dst->validity, j);
		}
	}
}

/* ---------------------------------------------------------------------
 * The table
 * ---------------------------------------------------------------------
 */

static Size
table_memory(HjState *s)
{
	Size		m = MemoryContextMemAllocated(s->tablecxt, true);

	s->peak_memory = Max(s->peak_memory, m);
	return m;
}

static bool
prepare_dict_matches(HjState *s, const VexecVec *v)
{
	int			n = v->dictionary->nvalues;
	Size		bytes = sizeof(uint32) * n;

	if (n == 0 || bytes > s->memlimit / 8 || s->nrows >= PG_UINT32_MAX)
		return false;
	if (v->dict_id && v->dict_id == s->probe_dict_id)
		return true;
	if (s->dict_capacity < n)
	{
		if (s->dict_matches)
			pfree(s->dict_matches);
		s->dict_matches = NULL;
		s->dict_capacity = 0;
		s->probe_dict_id = 0;
		if (table_memory(s) + bytes > s->memlimit)
			return false;
		s->dict_matches = MemoryContextAlloc(s->tablecxt, bytes);
		s->dict_capacity = n;
		(void) table_memory(s);
	}
	memset(s->dict_matches, 0, bytes);
	s->probe_dict_id = v->dict_id;
	return true;
}

/* The buckets of a table of n rows: a power of two, a row a bucket. */
static uint64
table_buckets(int64 n)
{
	uint64		b = 1024;

	while (b < (uint64) n && b < (UINT64CONST(1) << 31))
		b <<= 1;
	return b;
}

/* Estimate the private table in the executor's units: fixed-size chunks,
 * normalized keys, column buffers, match bits, links and power-of-two
 * buckets. A width estimate can miss toasted values or skew. The executor
 * still measures allocated bytes before deciding to spill. */
double
vexec_hash_build_bytes(double rows, int width, int ncols, int nkeys)
{
	double chunks = ceil(rows / HJ_CHUNK_ROWS);
	double per_chunk = HJ_CHUNK_ROWS * ((double) width + 2 * sizeof(uint32) +
										Max(nkeys, 1) * sizeof(HjKeyVal)) +
		VEXEC_WORDS(HJ_CHUNK_ROWS) * sizeof(uint64) + sizeof(HjChunk) +
		sizeof(VexecBatch) + ALLOCSET_SMALL_INITSIZE +
		ncols * (sizeof(VexecVec) + VEXEC_ALIGN);

	return chunks * per_chunk +
		table_buckets((int64) Min(rows, (double) PG_INT32_MAX)) * sizeof(uint32);
}

/* Past the memory the table may hold, the buckets it will need counted. */
static bool
table_full(HjState *s)
{
	/* The key-only build has already allocated its buckets. */
	return table_memory(s) + (s->key_only ? 0 : table_buckets(s->nrows) * sizeof(uint32)) >
		s->memlimit;
}

/* A new chunk, its columns empty in their store shapes. */
static HjChunk *
chunk_new(HjState *s)
{
	HjSide	   *in = &s->side[1];
	MemoryContext old = MemoryContextSwitchTo(s->tablecxt);
	HjChunk    *ch = palloc0(sizeof(HjChunk));

	if (s->unequal_col[1])
	{
		ch->minimum = palloc(sizeof(int64) * HJ_CHUNK_ROWS * 2);
		ch->maximum = ch->minimum + HJ_CHUNK_ROWS;
	}
	if (!s->key_only)
	{
		ch->batch = vexec_batch_create_compact(s->tablecxt, in->ncols, in->types);
		for (int i = 0; i < in->ncols; i++)
		{
			VexecVec   *v = &ch->batch->cols[i];

			vexec_vec_init(ch->batch, v, &s->store_shape[i], HJ_CHUNK_ROWS);
			v->nvalues = 0;
		}
	}
	/* the rows' hashes, links and matches in one piece, as the table holds them */
	ch->hashes = palloc0(sizeof(uint32) * 2 * HJ_CHUNK_ROWS +
						 sizeof(uint64) * VEXEC_WORDS(HJ_CHUNK_ROWS));
	ch->next = ch->hashes + HJ_CHUNK_ROWS;
	ch->matched = (uint64 *) (ch->next + HJ_CHUNK_ROWS);
	ch->keys = palloc0(sizeof(HjKeyVal) * Max(s->nkeys, 1) * HJ_CHUNK_ROWS);
	if (s->nchunks >= s->maxchunks)
	{
		s->maxchunks = Max(s->maxchunks * 2, 64);
		s->chunks = s->chunks ? repalloc(s->chunks, sizeof(HjChunk *) * s->maxchunks) :
			palloc(sizeof(HjChunk *) * s->maxchunks);
	}
	s->chunks[s->nchunks++] = ch;
	MemoryContextSwitchTo(old);
	return ch;
}

/* Row j of a chunk's column NULL; its validity made on the first. */
static void
chunk_set_null(HjChunk *ch, VexecVec *v, int j)
{
	if (v->validity == NULL)
	{
		v->validity = vexec_bitmap_alloc(ch->batch, HJ_CHUNK_ROWS, true);
		for (int r = j; r < HJ_CHUNK_ROWS; r++)
			vexec_bit_clear(v->validity, r);
	}
	vexec_bit_clear(v->validity, j);
	if (v->shape.layout == VEXEC_DATUM)
		((Datum *) v->values)[j] = (Datum) 0;
}

/*
 * A chunk's scaled numeric column as Datums, for a value its scale cannot
 * hold -- NaN, an infinity, more digits: such a column comes out as Datums.
 */
static void
chunk_col_to_datum(HjState *s, HjChunk *ch, int col, int nrows)
{
	VexecVec   *v = &ch->batch->cols[col];
	Datum	   *vals = vexec_batch_alloc0(ch->batch, sizeof(Datum) * HJ_CHUNK_ROWS);
	VexecShape	shape = {VEXEC_DATUM, false, 0, 0, 0};

	for (int r = 0; r < nrows; r++)
	{
		bool		isnull;

		if (!vexec_vec_isnull(v, r))
			vals[r] = vexec_vec_datum(ch->batch, v, r, &isnull);
	}
	v->shape = shape;
	v->values = vals;
	s->store_uniform[col] = false;
}

/* A Datum into row j of a chunk's column, in the column's shape. */
static void
chunk_put_datum(HjState *s, HjChunk *ch, int col, int j, Datum d)
{
	VexecVec   *v = &ch->batch->cols[col];
	const VexecType *type = v->type;

	switch (v->shape.layout)
	{
		case VEXEC_FIXED:
			{
				char	   *p = (char *) v->values + (Size) j * v->shape.stride;

				if (type->typbyval)
					store_att_byval(p, d, type->typlen);
				else
					memcpy(p, DatumGetPointer(d), type->typlen);
				break;
			}
		case VEXEC_BYTE_BOOL:
			((uint8 *) v->values)[j] = DatumGetBool(d) ? 1 : 0;
			break;
		case VEXEC_SCALED:
			{
				int128		value;

				if (vexec_numeric_to_scaled(d, v->shape.scale, type->digits, v->shape.width, &value))
				{
					if (v->shape.width == 8)
					{
						int64		v64 = (int64) value;

						memcpy((char *) v->values + (Size) j * 8, &v64, sizeof(int64));
					}
					else
						memcpy((char *) v->values + (Size) j * 16, &value, sizeof(int128));
					break;
				}
				chunk_col_to_datum(s, ch, col, j);
				((Datum *) v->values)[j] = vexec_varlena_copy(ch->batch, type, d);
				break;
			}
		case VEXEC_DATUM:
			((Datum *) v->values)[j] = vexec_varlena_copy(ch->batch, type, d);
			break;
		default:
			elog(ERROR, "vexec: a VecHashJoin table column of layout %d", v->shape.layout);
	}
}

/*
 * Row i of a side batch's column into row j of a chunk's: its bytes where
 * the shapes are one, else through its Datum.
 */
static void
chunk_put(HjState *s, HjChunk *ch, int col, int j, const VexecVec *src, int i, VexecBatch *work)
{
	VexecVec   *v = &ch->batch->cols[col];

	if (vexec_vec_isnull(src, i))
	{
		chunk_set_null(ch, v, j);
		return;
	}
	if (v->validity != NULL)
		vexec_bit_set(v->validity, j);
	if (src->encoding == VEXEC_FLAT && v->shape.layout != VEXEC_DATUM &&
		vexec_shape_equal(&src->shape, &v->shape))
		vexec_vec_copy_value(ch->batch, v, j, src, i);
	else
	{
		bool		isnull;
		Datum		d = vexec_vec_datum(work, src, i, &isnull);

		chunk_put_datum(s, ch, col, j, d);
	}
}

/* A row's keys into a chunk: what they point at copied in. */
static void
chunk_put_keys(HjState *s, HjChunk *ch, int j, const HjKeyVal *from)
{
	for (int k = 0; k < s->nkeys; k++)
	{
		HjKey	   *key = &s->keys[k];
		HjKeyVal   *to = &ch->keys[j * s->nkeys + k];

		*to = from[k];
		if (key->kind == HJ_KEY_BYTES)
		{
			char	   *p = vexec_arena_alloc(&ch->batch->arena, Max(from[k].len, 1), 1, NULL, NULL);

			memcpy(p, from[k].u.p, from[k].len);
			to->u.p = p;
		}
		else if (key->kind == HJ_KEY_FMGR && !key->typbyval[1])
		{
			MemoryContext old = MemoryContextSwitchTo(ch->batch->mcxt);

			to->u.d = datumCopy(from[k].u.d, false, key->typlen[1]);
			MemoryContextSwitchTo(old);
		}
	}
}

/* Rebuild the bucket chains from the resident keys. */
static void
table_rebucket(HjState *s, uint64 nb)
{
	if (s->heads != NULL)
		pfree(s->heads);
	s->heads = MemoryContextAllocExtended(s->tablecxt, sizeof(uint32) * nb,
										  MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
	s->mask = (uint32) (nb - 1);
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
		{
			uint32		rid = ((uint32) c << HJ_CHUNK_SHIFT) | (uint32) r;
			uint32		b = ch->hashes[r] & s->mask;

			ch->next[r] = s->heads[b];
			s->heads[b] = rid + 1;
		}
	}
}

static bool
unequal_value(HjBatch *hb, int row, AttrNumber attno, int64 *value)
{
	VexecVec *v = &hb->batch->cols[attno - 1];
	bool isnull;
	Datum d = vexec_vec_datum(hb->batch, v, row, &isnull);

	if (isnull)
		return false;
	*value = key_int(d, v->type->typlen);
	return true;
}

/* Signed word numbers keep the entire int8 domain ordered. Their difference
 * fits in int64 even when the input reaches both integer limits. */
static bool
bitmap_add_keys(HjState *s, HjBatch *hb, const int *rows, int n)
{
	int64		first = hb->keys[rows[0]].u.i >> 6;
	int64		last = first;
	int64		width;

	for (int i = 1; i < n; i++)
	{
		int64		word = hb->keys[rows[i]].u.i >> 6;

		first = Min(first, word);
		last = Max(last, word);
	}
	if (s->member_bits)
	{
		first = Min(first, s->member_first);
		last = Max(last, s->member_first + s->member_words - 1);
	}
	width = last - first + 1;
	if (width > s->member_words)
	{
		/* Allow an 8 KiB starting range. Larger sets grow geometrically,
		 * within the hash budget and proportional to observed keys. */
		int64		maxwords = Min(s->memlimit / (4 * sizeof(uint64)),
								   (Size) Max(INT64CONST(1024), 2 * (s->nrows + n)));
		int64		cap;
		uint64	   *bits;

		if (width > maxwords || width > MaxAllocSize / sizeof(uint64))
			return false;
		cap = Max(width, Min(2 * (int64) s->member_words, maxwords));
		cap = Min(cap, (int64) (MaxAllocSize / sizeof(uint64)));
		if (table_memory(s) + cap * sizeof(uint64) > s->memlimit)
			return false;
		if (s->member_bits && first < s->member_first)
			first = Max((PG_INT64_MIN >> 6), last - cap + 1);
		else
			first = Min(first, (PG_INT64_MAX >> 6) - cap + 1);
		bits = MemoryContextAllocZero(s->tablecxt, cap * sizeof(uint64));
		if (s->member_bits)
		{
			memcpy(bits + (s->member_first - first), s->member_bits, s->member_words * sizeof(uint64));
			pfree(s->member_bits);
		}
		s->member_bits = bits;
		s->member_first = first;
		s->member_words = (int) cap;
	}
	for (int i = 0; i < n; i++)
	{
		int64		v = hb->keys[rows[i]].u.i;
		uint64	   *word = &s->member_bits[(v >> 6) - s->member_first];
		uint64		mask = UINT64CONST(1) << (v & 63);

		s->nrows += (*word & mask) == 0;
		*word |= mask;
	}
	return true;
}

/* Insert each distinct integer once, retaining its bucket link for probing. */
static void
table_add_keys(HjState *s, HjBatch *hb, const int *rows, int n)
{
	if (s->heads == NULL)
		table_rebucket(s, table_buckets(0));
	for (int j = 0; j < n; j++)
	{
		int			r = rows[j];
		uint32		hash = hb->hashes[r];
		uint32		bucket = hash & s->mask;
		uint32		head = s->heads[bucket];
		HjChunk    *ch;
		int			cr;
		int64		value = 0;

		if (s->unequal_col[1] && !unequal_value(hb, r, s->unequal_col[1], &value))
			continue;

		while (head != 0)
		{
			ch = s->chunks[(head - 1) >> HJ_CHUNK_SHIFT];
			cr = (head - 1) & (HJ_CHUNK_ROWS - 1);
			if (ch->keys[cr].u.i == hb->keys[r].u.i)
				break;
			head = ch->next[cr];
		}
		if (head != 0)
		{
			if (s->unequal_col[1])
			{
				ch->minimum[cr] = Min(ch->minimum[cr], value);
				ch->maximum[cr] = Max(ch->maximum[cr], value);
			}
			continue;
		}
		if ((uint64) s->nrows > s->mask && s->mask < PG_INT32_MAX)
		{
			table_rebucket(s, table_buckets(s->nrows + 1));
			bucket = hash & s->mask;
		}
		cr = s->nrows & (HJ_CHUNK_ROWS - 1);
		ch = cr == 0 ? chunk_new(s) : s->chunks[s->nchunks - 1];
		if (s->unequal_col[1])
			ch->minimum[cr] = ch->maximum[cr] = value;
		ch->keys[cr] = hb->keys[r];
		ch->hashes[cr] = hash;
		ch->next[cr] = s->heads[bucket];
		ch->nrows++;
		s->heads[bucket] = (uint32) ++s->nrows;
	}
}

/* Rows of a side batch into the table, in their order. */
static void
table_add(HjState *s, HjBatch *hb, const int *rows, int n)
{
	HjSide	   *in = &s->side[1];
	int			done = 0;

	if (s->key_only)
	{
		table_add_keys(s, hb, rows, n);
		return;
	}
	while (done < n)
	{
		HjChunk    *ch = s->nchunks > 0 ? s->chunks[s->nchunks - 1] : NULL;
		int			seg;
		int			base;

		if (ch == NULL || ch->nrows >= HJ_CHUNK_ROWS)
			ch = chunk_new(s);
		base = ch->nrows;
		seg = Min(n - done, HJ_CHUNK_ROWS - base);
		for (int c = 0; c < in->ncols; c++)
		{
			const VexecVec *src = &hb->batch->cols[c];

			for (int j = 0; j < seg; j++)
				chunk_put(s, ch, c, base + j, src, rows[done + j], in->eval->work);
			ch->batch->cols[c].nvalues = base + seg;
		}
		for (int j = 0; j < seg; j++)
		{
			int			r = rows[done + j];

			ch->hashes[base + j] = hb->hashes[r];
			chunk_put_keys(s, ch, base + j, &hb->keys[r * s->nkeys]);
		}
		ch->nrows = base + seg;
		s->nrows += seg;
		done += seg;
	}
}

/* Count into each slot, prefix-sum to its end, then fill backwards.
 * The resulting slots are start offsets, with a sentinel after the last.
 * Filling backwards preserves the order of the original bucket chains. */
static void
dense_row_ranges(HjState *s, int64 lo, uint64 width)
{
	uint32	   *offsets = MemoryContextAllocZero(s->tablecxt, (width + 1) * sizeof(uint32));
	uint32	   *rids = MemoryContextAlloc(s->tablecxt, s->nrows * sizeof(uint32));

	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
			offsets[(uint64) ch->keys[r].u.i - (uint64) lo]++;
		CHECK_FOR_INTERRUPTS();
	}
	for (uint64 i = 1; i <= width; i++)
		offsets[i] += offsets[i - 1];
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
		{
			uint64		slot = (uint64) ch->keys[r].u.i - (uint64) lo;

			rids[--offsets[slot]] = ((uint32) c << HJ_CHUNK_SHIFT) | (uint32) r;
		}
		CHECK_FOR_INTERRUPTS();
	}
	s->heads = offsets;
	s->dense_rids = rids;
}

/* Inspect the complete private build before exposing the directory.
 * Each slot heads the rows of exactly one integer key. */
static bool
table_link_dense(HjState *s, uint64 fingerprint_slots)
{
	int64 lo = PG_INT64_MAX, hi = PG_INT64_MIN;
	uint64 span, width;
	uint32 *slots;

	if ((s->jointype != JOIN_INNER && !s->slot_key) || !s->simple || s->nkeys != 1 ||
		s->keys[0].kind != HJ_KEY_INT || s->dev || s->shared || s->spilled || !s->nrows)
		return false;
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
		{
			int64 v = ch->keys[r].u.i;

			lo = Min(lo, v);
			hi = Max(hi, v);
		}
	}
	span = (uint64) hi - (uint64) lo;
	/* Keep the existing two heads per row allowance. A wider directory
	 * can replace a fitting fingerprint table for the same bytes or less.
	 * Compare the span before adding one, even for the full int64 range. */
	if (span >= (uint64) s->nrows * 2 &&
		span >= fingerprint_slots * sizeof(HjFingerprint) / sizeof(uint32))
		return false;
	width = span + 1;
	if (width > MaxAllocSize / sizeof(uint32) ||
		table_memory(s) + width * sizeof(uint32) > s->memlimit)
		return false;
	s->dense_min = lo;
	s->dense_width = width;
	/* The span bounds the distinct count. At least four rows per slot
	 * amortize the second build pass; both arrays must fit together. */
	if (s->jointype == JOIN_INNER && s->nrows >= HJ_CHUNK_ROWS &&
		width <= (uint64) s->nrows / 4 &&
		(uint64) s->nrows <= MaxAllocSize / sizeof(uint32) &&
		table_memory(s) + (width + 1 + s->nrows) * sizeof(uint32) <= s->memlimit)
	{
		dense_row_ranges(s, lo, width);
		return true;
	}
	slots = MemoryContextAllocZero(s->tablecxt, width * sizeof(uint32));
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
		{
			uint64 index = (uint64) ch->keys[r].u.i - (uint64) lo;

			ch->next[r] = slots[index];
			if (slots[index])
				s->dense_duplicates = true;
			slots[index] = (((uint32) c << HJ_CHUNK_SHIFT) | (uint32) r) + 1;
		}
	}
	s->heads = slots;
	return true;
}

/* The randomly probed working set includes the bucket heads, links,
 * hashes and normalized keys. Payload columns are gathered separately. */
static bool
prefetch_join_probes(HjState *s)
{
	uint64		bytes = ((uint64) s->mask + 1) * sizeof(uint32) +
		(uint64) s->nrows * (2 * sizeof(uint32) + s->nkeys * sizeof(HjKeyVal));

	return bytes > vexec_l2_cache_bytes;
}

/* Leave an empty slot even when every hash is distinct. Return zero if
 * this build cannot use the fingerprint directory. */
static uint64
fingerprint_capacity(HjState *s)
{
	uint64 slots;

	if (s->nrows < HJ_CHUNK_ROWS || !s->simple || s->key_only || s->shared ||
		s->dev || s->spilled)
		return 0;
	slots = table_buckets(s->nrows + (s->nrows + 1) / 2);
	if (slots <= (uint64) s->nrows || slots > MaxAllocSize / sizeof(HjFingerprint) ||
		table_memory(s) + slots * sizeof(HjFingerprint) > s->memlimit)
		return 0;
	return slots;
}

/* Build order preserves the newest-first order of all equal keys. */
static void
link_fingerprints(HjState *s, uint64 slots)
{
	s->fingerprints = MemoryContextAllocZero(s->tablecxt, slots * sizeof(HjFingerprint));
	s->mask = slots - 1;
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk *ch = s->chunks[c];

		CHECK_FOR_INTERRUPTS();
		for (int r = 0; r < ch->nrows; r++)
		{
			uint32 hash = ch->hashes[r];
			HjFingerprint *entry = &s->fingerprints[fingerprint_slot(s, hash)];

			ch->next[r] = entry->head;
			entry->hash = hash;
			entry->head = (((uint32) c << HJ_CHUNK_SHIFT) | (uint32) r) + 1;
		}
	}
}

/* The general build links once. The key set links as keys arrive. */
static void
table_link(HjState *s)
{
	if (s->member_bits == NULL && s->heads == NULL)
	{
		uint64		slots = fingerprint_capacity(s);

		if (!table_link_dense(s, slots))
		{
			if (slots)
				link_fingerprints(s, slots);
			else
				table_rebucket(s, table_buckets(s->nrows));
		}
	}
	s->prefetch_probes = !s->member_bits && !s->dense_width && !s->fingerprints && prefetch_join_probes(s);
	(void) table_memory(s);
}

/* The table empty. */
static void
table_reset(HjState *s)
{
	MemoryContextReset(s->tablecxt);
	s->chunks = NULL;
	s->nchunks = 0;
	s->maxchunks = 0;
	s->nrows = 0;
	s->heads = NULL;
	s->fingerprints = NULL;
	s->member_bits = NULL;
	s->member_words = 0;
	s->dict_matches = NULL;
	s->probe_dict_id = 0;
	s->dict_capacity = 0;
	s->dense_width = 0;
	s->dense_rids = NULL;
	s->dense_duplicates = false;
	s->prefetch_probes = false;
	s->mask = 0;
	for (int i = 0; i < s->side[1].ncols; i++)
		s->store_uniform[i] = true;
}

/* ---------------------------------------------------------------------
 * A shared table (the file's header)
 * ---------------------------------------------------------------------
 */

/* A row's bytes of a chunk's column in a shape. */
static Size
store_row_bytes(const VexecShape *shape)
{
	switch (shape->layout)
	{
		case VEXEC_FIXED:
		case VEXEC_SCALED:
			return shape->stride;
		case VEXEC_BYTE_BOOL:
			return 1;
		default:
			return sizeof(Datum);
	}
}

/*
 * Where a shared chunk keeps what: each column's values room for its store
 * shape's, or for dsa_pointers, should a chunk hold the column as Datums
 * (chunk_col_to_datum()).
 */
static void
shared_layout(HjState *s)
{
	HjSide	   *in = &s->side[1];
	Size		off = MAXALIGN(sizeof(HjSharedChunk));

	s->sc_layout = off;
	off = MAXALIGN(off + 2 * Max(in->ncols, 1));
	s->sc_validity = palloc(sizeof(Size) * Max(in->ncols, 1));
	s->sc_values = palloc(sizeof(Size) * Max(in->ncols, 1));
	for (int c = 0; c < in->ncols; c++)
	{
		s->sc_validity[c] = off;
		off += sizeof(uint64) * VEXEC_WORDS(HJ_CHUNK_ROWS);
		s->sc_values[c] = off;
		off = MAXALIGN(off + Max(store_row_bytes(&s->store_shape[c]), sizeof(dsa_pointer)) *
					   HJ_CHUNK_ROWS);
	}
	s->sc_keys = off;
	s->sc_size = off + sizeof(HjKeyVal) * s->nkeys * HJ_CHUNK_ROWS;
	s->keys_in_place = true;
	for (int k = 0; k < s->nkeys; k++)
		if (s->keys[k].kind == HJ_KEY_BYTES ||
			(s->keys[k].kind == HJ_KEY_FMGR && !s->keys[k].typbyval[1]))
			s->keys_in_place = false;
}

/* A value's bytes into this participant's block of the area: their dsa_pointer. */
static dsa_pointer
shared_copy(HjState *s, const void *p, Size len)
{
	Size		need = MAXALIGN(Max(len, 1));
	dsa_pointer dp;

	if (s->block_base == NULL || s->block_used + need > s->block_size)
	{
		Size		size = Max(HJS_BLOCK_SIZE, HJS_BLOCK_HEADER + need);
		HjSharedBlock *b;

		s->block = dsa_allocate_extended(s->area, size, DSA_ALLOC_HUGE);
		b = dsa_get_address(s->area, s->block);
		b->size = size;
		b->next = dsa_pointer_atomic_read(&s->shared->blocks);
		while (!dsa_pointer_atomic_compare_exchange(&s->shared->blocks, &b->next, s->block))
			;
		pg_atomic_fetch_add_u64(&s->shared->memory, size);
		s->block_base = (char *) b;
		s->block_size = size;
		s->block_used = HJS_BLOCK_HEADER;
	}
	dp = s->block + s->block_used;
	memcpy(s->block_base + s->block_used, p, len);
	s->block_used += need;
	return dp;
}

/*
 * A chunk of this participant's copied into the area, numbered, and put at
 * the head of the shared table's list of chunks: its rows' columns, hashes
 * and keys, values past their Datums and keys that point copied into its
 * blocks.
 */
static void
chunk_publish(HjState *s, HjChunk *ch)
{
	HjShared   *sh = s->shared;
	HjSide	   *in = &s->side[1];
	dsa_pointer dp = dsa_allocate(s->area, s->sc_size);
	char	   *base = dsa_get_address(s->area, dp);
	HjSharedChunk *sc = (HjSharedChunk *) base;
	uint8	   *layout = (uint8 *) (base + s->sc_layout);
	bool	   *nulls = (bool *) (layout + in->ncols);
	HjKeyVal   *keys = (HjKeyVal *) (base + s->sc_keys);
	int			n = ch->nrows;

	sc->chunkno = pg_atomic_fetch_add_u32(&sh->nchunks, 1);
	sc->nrows = n;
	memcpy(sc->hashes, ch->hashes, sizeof(uint32) * n);
	for (int c = 0; c < in->ncols; c++)
	{
		VexecVec   *v = &ch->batch->cols[c];
		char	   *values = base + s->sc_values[c];

		layout[c] = v->shape.layout;
		nulls[c] = v->validity != NULL;
		if (v->validity != NULL)
			memcpy(base + s->sc_validity[c], v->validity,
				   sizeof(uint64) * VEXEC_WORDS(HJ_CHUNK_ROWS));
		if (v->shape.layout != VEXEC_DATUM)
		{
			memcpy(values, v->values, store_row_bytes(&v->shape) * n);
			continue;
		}
		for (int r = 0; r < n; r++)
		{
			Datum		d = ((Datum *) v->values)[r];

			if (vexec_vec_isnull(v, r))
				((dsa_pointer *) values)[r] = InvalidDsaPointer;
			else if (v->type->typbyval)
				((dsa_pointer *) values)[r] = (dsa_pointer) d;
			else
				((dsa_pointer *) values)[r] =
					shared_copy(s, DatumGetPointer(d),
								datumGetSize(d, false, v->type->typlen));
		}
	}
	memcpy(keys, ch->keys, sizeof(HjKeyVal) * s->nkeys * n);
	if (!s->keys_in_place)
		for (int i = 0; i < n * s->nkeys; i++)
		{
			HjKey	   *key = &s->keys[i % s->nkeys];

			if (key->kind == HJ_KEY_BYTES)
				keys[i].u.i = (int64) shared_copy(s, ch->keys[i].u.p, ch->keys[i].len);
			else if (key->kind == HJ_KEY_FMGR && !key->typbyval[1])
				keys[i].u.i = (int64)
					shared_copy(s, DatumGetPointer(ch->keys[i].u.d),
								datumGetSize(ch->keys[i].u.d, false, key->typlen[1]));
		}
	pg_atomic_fetch_add_u64(&sh->nrows, n);
	pg_atomic_fetch_add_u64(&sh->memory, s->sc_size);

	if (s->nown >= s->maxown)
	{
		s->maxown = Max(s->maxown * 2, 64);
		s->own = s->own ? repalloc(s->own, sizeof(dsa_pointer) * s->maxown) :
			MemoryContextAlloc(s->node.mcxt, sizeof(dsa_pointer) * s->maxown);
	}
	s->own[s->nown++] = dp;
	sc->next = dsa_pointer_atomic_read(&sh->chunks);
	while (!dsa_pointer_atomic_compare_exchange(&sh->chunks, &sc->next, dp))
		;
}

/*
 * This participant's chunks copied into the shared table and freed: those
 * that are full, or all of them.
 */
static void
publish_chunks(HjState *s, bool all)
{
	int			keep = 0;

	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *ch = s->chunks[c];

		if (!all && ch->nrows < HJ_CHUNK_ROWS)
		{
			s->chunks[keep++] = ch;
			continue;
		}
		if (ch->nrows > 0)
			chunk_publish(s, ch);
		vexec_batch_free(ch->batch);
		pfree(ch->hashes);
		pfree(ch->keys);
		pfree(ch);
	}
	s->nchunks = keep;
}

/* The shared table's buckets, by its rows: the participant the barrier chose. */
static void
shared_buckets(HjState *s)
{
	HjShared   *sh = s->shared;
	uint64		nb = table_buckets((int64) pg_atomic_read_u64(&sh->nrows));
	pg_atomic_uint32 *heads;

	sh->heads = dsa_allocate_extended(s->area, sizeof(pg_atomic_uint32) * nb, DSA_ALLOC_HUGE);
	heads = dsa_get_address(s->area, sh->heads);
	for (uint64 b = 0; b < nb; b++)
		pg_atomic_init_u32(&heads[b], 0);
	sh->mask = (uint32) (nb - 1);
	pg_atomic_fetch_add_u64(&sh->memory, sizeof(pg_atomic_uint32) * nb);
}

/* This participant's chunks' rows into the shared buckets, each first in its own. */
static void
shared_link(HjState *s)
{
	HjShared   *sh = s->shared;
	pg_atomic_uint32 *heads = dsa_get_address(s->area, sh->heads);

	for (int i = 0; i < s->nown; i++)
	{
		HjSharedChunk *sc = dsa_get_address(s->area, s->own[i]);

		for (int r = 0; r < sc->nrows; r++)
		{
			uint32		rid = (sc->chunkno << HJ_CHUNK_SHIFT) | (uint32) r;
			pg_atomic_uint32 *head = &heads[sc->hashes[r] & sh->mask];
			uint32		first = pg_atomic_read_u32(head);

			do
				sc->next_row[r] = first;
			while (!pg_atomic_compare_exchange_u32(head, &first, rid + 1));
		}
		CHECK_FOR_INTERRUPTS();
	}
}

/*
 * A view of a shared chunk, in this process: its columns, hashes and links
 * read in place, but a column of Datums, whose values it points at here;
 * its keys in place, or where one points, copied, pointing here.
 */
static HjChunk *
chunk_view(HjState *s, HjSharedChunk *sc)
{
	HjSide	   *in = &s->side[1];
	char	   *base = (char *) sc;
	uint8	   *layout = (uint8 *) (base + s->sc_layout);
	bool	   *nulls = (bool *) (layout + in->ncols);
	HjKeyVal   *keys = (HjKeyVal *) (base + s->sc_keys);
	HjChunk    *ch = palloc0(sizeof(HjChunk));
	VexecBatch *b = palloc0(sizeof(VexecBatch));
	int			n = sc->nrows;

	b->nrows = n;
	b->ncols = in->ncols;
	b->types = in->types;
	b->cols = palloc0(sizeof(VexecVec) * Max(in->ncols, 1));
	b->mcxt = s->tablecxt;
	b->arena.mcxt = s->tablecxt;
	for (int c = 0; c < in->ncols; c++)
	{
		VexecVec   *v = &b->cols[c];

		v->type = in->types[c];
		v->encoding = VEXEC_FLAT;
		v->nvalues = n;
		v->validity = nulls[c] ? (uint64 *) (base + s->sc_validity[c]) : NULL;
		if (layout[c] != s->store_shape[c].layout)
			s->store_uniform[c] = false;
		if (layout[c] != VEXEC_DATUM)
		{
			v->shape = s->store_shape[c];
			v->values = base + s->sc_values[c];
		}
		else
		{
			const dsa_pointer *dps = (const dsa_pointer *) (base + s->sc_values[c]);
			Datum	   *vals = palloc(sizeof(Datum) * Max(n, 1));
			VexecShape	datum = {VEXEC_DATUM, false, 0, 0, 0};

			v->shape = datum;
			for (int r = 0; r < n; r++)
				vals[r] = !DsaPointerIsValid(dps[r]) ? (Datum) 0 :
					v->type->typbyval ? (Datum) dps[r] :
					PointerGetDatum(dsa_get_address(s->area, dps[r]));
			v->values = vals;
		}
	}
	ch->batch = b;
	ch->nrows = n;
	ch->hashes = sc->hashes;
	ch->next = sc->next_row;
	if (s->keys_in_place)
		ch->keys = keys;
	else
	{
		ch->keys = palloc(sizeof(HjKeyVal) * Max(n * s->nkeys, 1));
		memcpy(ch->keys, keys, sizeof(HjKeyVal) * n * s->nkeys);
		for (int i = 0; i < n * s->nkeys; i++)
		{
			HjKey	   *key = &s->keys[i % s->nkeys];

			if (key->kind == HJ_KEY_BYTES)
				ch->keys[i].u.p = dsa_get_address(s->area, (dsa_pointer) keys[i].u.i);
			else if (key->kind == HJ_KEY_FMGR && !key->typbyval[1])
				ch->keys[i].u.d =
					PointerGetDatum(dsa_get_address(s->area, (dsa_pointer) keys[i].u.i));
		}
	}
	return ch;
}

/* The shared table, as this process probes it: a view of each chunk, its buckets. */
static void
shared_views(HjState *s)
{
	HjShared   *sh = s->shared;
	MemoryContext old = MemoryContextSwitchTo(s->tablecxt);
	uint32		n = pg_atomic_read_u32(&sh->nchunks);
	HjSharedChunk *sc;

	StaticAssertDecl(sizeof(pg_atomic_uint32) == sizeof(uint32),
					 "a shared bucket is read as a uint32");
	table_reset(s);
	s->chunks = palloc0(sizeof(HjChunk *) * Max(n, 1));
	s->nchunks = (int) n;
	s->maxchunks = (int) n;
	for (dsa_pointer dp = dsa_pointer_atomic_read(&sh->chunks); DsaPointerIsValid(dp);
		 dp = sc->next)
	{
		sc = dsa_get_address(s->area, dp);
		s->chunks[sc->chunkno] = chunk_view(s, sc);
	}
	MemoryContextSwitchTo(old);
	s->nrows = (int64) pg_atomic_read_u64(&sh->nrows);
	s->shared_rows = s->nrows;
	s->heads = DsaPointerIsValid(sh->heads) ?
		(uint32 *) dsa_get_address(s->area, sh->heads) : NULL;
	s->mask = sh->mask;
	s->prefetch_probes = prefetch_join_probes(s);
	s->peak_memory = Max(s->peak_memory, (Size) pg_atomic_read_u64(&sh->memory));
}

/* A shared table empty, its phases from the first. */
static void
shared_init(HjShared *sh)
{
	BarrierInit(&sh->barrier, 0);
	pg_atomic_init_u32(&sh->nchunks, 0);
	pg_atomic_init_u64(&sh->nrows, 0);
	pg_atomic_init_u64(&sh->memory, 0);
	dsa_pointer_atomic_init(&sh->chunks, InvalidDsaPointer);
	dsa_pointer_atomic_init(&sh->blocks, InvalidDsaPointer);
	sh->heads = InvalidDsaPointer;
	sh->mask = 0;
}

/* A shared table's chunks, blocks and buckets freed, by the one process left. */
static void
shared_free(dsa_area *area, HjShared *sh)
{
	dsa_pointer next;

	for (dsa_pointer dp = dsa_pointer_atomic_read(&sh->chunks); DsaPointerIsValid(dp); dp = next)
	{
		next = ((HjSharedChunk *) dsa_get_address(area, dp))->next;
		dsa_free(area, dp);
	}
	for (dsa_pointer dp = dsa_pointer_atomic_read(&sh->blocks); DsaPointerIsValid(dp); dp = next)
	{
		next = ((HjSharedBlock *) dsa_get_address(area, dp))->next;
		dsa_free(area, dp);
	}
	if (DsaPointerIsValid(sh->heads))
		dsa_free(area, sh->heads);
	shared_init(sh);
}

/* ---------------------------------------------------------------------
 * The grace join's files
 * ---------------------------------------------------------------------
 */

/* The partition a hash's bits at a level choose. */
static inline int
part_of(uint32 hash, int level)
{
	return (hash >> (32 - HJ_PARTITION_BITS * level)) & (HJ_PARTITIONS - 1);
}

static BufFile *
part_file(HjState *s, int sidx, int p)
{
	if (s->parts[sidx][p] == NULL)
	{
		MemoryContext old = MemoryContextSwitchTo(s->node.mcxt);

		s->parts[sidx][p] = BufFileCreateTemp(false);
		vexec_report_spill(VEXEC_SPILL_JOIN_FILE);
		MemoryContextSwitchTo(old);
	}
	return s->parts[sidx][p];
}

static inline void
bloom_insert(VexecJoinFilter *f, int64 v)
{
	uint64		h = (uint64) v * UINT64CONST(0x9E3779B97F4A7C15);
	uint32		a = (uint32) (h >> 32) & f->bloom_mask;
	uint32		b = (uint32) h & f->bloom_mask;

	f->bloom[a / 64] |= UINT64CONST(1) << (a % 64);
	f->bloom[b / 64] |= UINT64CONST(1) << (b % 64);
}

/* Size a private filter from the build, with a bounded share of join
 * memory. A rescan must start from the new build's keys. */
static void
begin_pair_filter(HjState *s, double rows)
{
	VexecJoinFilter *f = s->jfilter;
	Size		limit = Min(s->memlimit / 16, (Size) 4 * 1024 * 1024);
	uint32		words = 1;

	if (s->jf_pair_key < 0)
		return;
	while ((Size) words * 2 * sizeof(uint64) <= limit && words * 8.0 < rows)
		words *= 2;
	if (f->pair_words)
		pfree(f->pair_words);
	f->pair_words = MemoryContextAllocZero(s->node.mcxt, words * sizeof(uint64));
	f->pair_mask = words - 1;
}

static inline void
add_pair(HjState *s, const HjKeyVal *keys)
{
	VexecJoinFilter *f = s->jfilter;
	uint64 h = vexec_pair_hash(keys[s->jf_key].u.i, keys[s->jf_pair_key].u.i);

	f->pair_words[h & f->pair_mask] |= vexec_pair_bits(h);
}

/*
 * Fixed record for a side consisting solely of a plain int4 key. Both
 * fields are present for every spilled row. Keep the normal on-disk
 * layout so repartitioning can copy the records unchanged.
 */
typedef struct HjInt4Spill
{
	bool		isnull[2];
	char		key[sizeof(int32)];
	char		hash[sizeof(uint32)];
} HjInt4Spill;

static inline bool
int4_spill(const HjSide *side)
{
	return side->spill_key_col && side->ncols == 1 &&
		side->fixed_spill_size == sizeof(HjInt4Spill);
}

/* A side's row, its keys and its hash, to the level's file its hash picks. */
static void
spill_write(HjState *s, HjSide *side, TupleTableSlot *row, const HjKeyVal *kv, uint32 hash)
{
	TupleTableSlot *out = side->spillslot;
	MinimalTuple tup;
	bool		shouldFree;

	if (s->jf_spill && side->sidx == 1)
	{
		VexecJoinFilter *f = s->jfilter;
		int64		v = kv[s->jf_key].u.i;

		f->min = Min(f->min, v);
		f->max = Max(f->max, v);
		bloom_insert(f, v);
		if (f->pair_words)
			add_pair(s, kv);
	}
	/* The normalized key supplies the entire non-NULL int4 row. */
	if (row == NULL)
	{
		HjInt4Spill record;
		int32		key = (int32) kv->u.i;

		Assert(int4_spill(side));
		record.isnull[0] = record.isnull[1] = false;
		memcpy(record.key, &key, sizeof(key));
		memcpy(record.hash, &hash, sizeof(hash));
		BufFileWrite(part_file(s, side->sidx, part_of(hash, s->level)), &record, sizeof(record));
		s->spilled_rows++;
		return;
	}
	slot_getallattrs(row);
	ExecClearTuple(out);
	memcpy(out->tts_values, row->tts_values, sizeof(Datum) * side->ncols);
	memcpy(out->tts_isnull, row->tts_isnull, sizeof(bool) * side->ncols);
	for (int k = 0; k < side->spill_hash_col - side->ncols; k++)
	{
		HjKey	   *key = &s->keys[k];
		Datum		d;

		switch (key->kind)
		{
			case HJ_KEY_INT:
			case HJ_KEY_BITS:
				d = Int64GetDatum(kv[k].u.i);
				break;
			case HJ_KEY_BYTES:
				{
					bytea	   *b = palloc(VARHDRSZ + kv[k].len);

					SET_VARSIZE(b, VARHDRSZ + kv[k].len);
					memcpy(VARDATA(b), kv[k].u.p, kv[k].len);
					d = PointerGetDatum(b);
					break;
				}
			default:
				d = kv[k].u.d;
				break;
		}
		out->tts_values[side->ncols + k] = d;
		out->tts_isnull[side->ncols + k] = false;
	}
	out->tts_values[side->spill_hash_col] = UInt32GetDatum(hash);
	out->tts_isnull[side->spill_hash_col] = false;
	if (side->fixed_spill_size)
	{
		int natts = side->spilldesc->natts;
		char *record = side->spill_record;
		char *data = record + sizeof(bool) * natts;

		memcpy(record, out->tts_isnull, sizeof(bool) * natts);
		for (int i = 0; i < natts; i++)
		{
			int width = TupleDescAttr(side->spilldesc, i)->attlen;
			Datum stored;

			if (out->tts_isnull[i])
				memset(data, 0, width);
			else
			{
				store_att_byval(&stored, out->tts_values[i], width);
				memcpy(data, &stored, width);
			}
			data += width;
		}
		BufFileWrite(part_file(s, side->sidx, part_of(hash, s->level)), record, side->fixed_spill_size);
		s->spilled_rows++;
		return;
	}
	ExecStoreVirtualTuple(out);
	tup = ExecFetchSlotMinimalTuple(out, &shouldFree);
	BufFileWrite(part_file(s, side->sidx, part_of(hash, s->level)), tup, tup->t_len);
	s->spilled_rows++;
	if (shouldFree)
		pfree(tup);
}

static inline void
spill_batch_row(HjState *s, HjSide *side, HjBatch *hb, int row)
{
	TupleTableSlot *slot = int4_spill(side) ? NULL : batch_row_slot(side, hb, row);

	spill_write(s, side, slot, &hb->keys[row * s->nkeys], hb->hashes[row]);
}

/*
 * The next record into the side's read slot. The caller copies its values
 * before another read. Keep one page of reusable space for ordinary variable
 * records and let oversized tuples live in the caller's read context.
 * Return the record's byte length, or zero at EOF.
 */
static uint32
spill_read(HjState *s, HjSide *side, BufFile *file)
{
	uint32		len;
	MinimalTuple tup;

	if (side->fixed_spill_size)
	{
		TupleTableSlot *slot = side->readslot;
		int natts = side->spilldesc->natts;
		char *record = side->spill_record;
		const char *data = record + sizeof(bool) * natts;

		len = side->fixed_spill_size;
		if (BufFileReadMaybeEOF(file, record, len, true) == 0)
			return 0;
		ExecClearTuple(slot);
		memcpy(slot->tts_isnull, record, sizeof(bool) * natts);
		for (int i = 0; i < natts; i++)
		{
			int width = TupleDescAttr(side->spilldesc, i)->attlen;
			Datum stored;

			memcpy(&stored, data, width);
			slot->tts_values[i] = slot->tts_isnull[i] ? 0 : fetch_att(&stored, true, width);
			data += width;
		}
		ExecStoreVirtualTuple(slot);
		return len;
	}
	if (BufFileReadMaybeEOF(file, &len, sizeof(uint32), true) == 0)
		return 0;
	if (len <= BLCKSZ)
	{
		if (side->spill_buffer == NULL)
			side->spill_buffer = MemoryContextAlloc(s->node.mcxt, BLCKSZ);
		tup = (MinimalTuple) side->spill_buffer;
	}
	else
		tup = (MinimalTuple) MemoryContextAlloc(s->readcxt, len);
	tup->t_len = len;
	BufFileReadExact(file, (char *) tup + sizeof(uint32), len - sizeof(uint32));
	ExecStoreMinimalTuple(tup, side->readslot, false);
	slot_getallattrs(side->readslot);
	side->spill_record = (char *) tup;
	return len;
}

/* A row read back: its keys and its hash, out of the read slot. */
static void
spill_keys(HjState *s, HjSide *side, HjKeyVal *kv, uint32 *hash, MemoryContext cxt)
{
	TupleTableSlot *rs = side->readslot;

	*hash = DatumGetUInt32(rs->tts_values[side->spill_hash_col]);
	if (side->spill_key_col)
	{
		Assert(!rs->tts_isnull[side->spill_key_col - 1]);
		kv->u.i = DatumGetInt32(rs->tts_values[side->spill_key_col - 1]);
		return;
	}

	for (int k = 0; k < s->nkeys; k++)
	{
		HjKey	   *key = &s->keys[k];
		Datum		d = rs->tts_values[side->ncols + k];

		if (key->kind == HJ_KEY_INT || key->kind == HJ_KEY_BITS)
			kv[k].u.i = DatumGetInt64(d);
		else if (key->kind == HJ_KEY_BYTES)
		{
			bytea	   *b = DatumGetByteaPP(d);
			char	   *p = MemoryContextAlloc(cxt, Max(VARSIZE_ANY_EXHDR(b), 1));

			memcpy(p, VARDATA_ANY(b), VARSIZE_ANY_EXHDR(b));
			kv[k].u.p = p;
			kv[k].len = VARSIZE_ANY_EXHDR(b);
		}
		else
			key_from_datum(key, side->sidx, d, &kv[k], cxt, true);
	}
}

static void
spill_rewind(BufFile *file)
{
	if (file != NULL && BufFileSeek(file, 0, 0, SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not rewind a VecHashJoin spill file")));
}

/* Read straight into the batch's build shape, skipping the virtual slot. */
static void
read_int4_spill(BufFile *file, HjBatch *hb, VexecBatch *b, Size budget)
{
	HjInt4Spill records[128];
	Size		cost = sizeof(HjInt4Spill) + sizeof(HjKeyVal);
	int			limit = b->room;
	int32	   *values = b->cols[0].values;
	int			n = 0;

	/* As in the general loop, include the row that reaches the budget. */
	if (budget < cost * limit)
		limit = (budget + cost - 1) / cost;
	while (n < limit)
	{
		int			want = Min(limit - n, (int) lengthof(records));
		Size		bytes = BufFileRead(file, records, want * sizeof(HjInt4Spill));
		int			got = bytes / sizeof(HjInt4Spill);

		if (bytes % sizeof(HjInt4Spill))
			elog(ERROR, "incomplete VecHashJoin spill record");
		for (int i = 0; i < got; i++, n++)
		{
			memcpy(&values[n], records[i].key, sizeof(int32));
			memcpy(&hb->hashes[n], records[i].hash, sizeof(uint32));
			hb->keys[n].u.i = values[n];
		}
		if (got < want)
			break;
	}
	b->cols[0].nvalues = b->nrows = n;
}

/*
 * Rows of a file into a side batch, up to a batch of them, their keys and
 * hashes beside: how many.
 */
static int
file_batch(HjState *s, HjSide *side, BufFile *file, HjBatch *hb, VexecBatch *b)
{
	int			n;
	Size		bytes = 0;
	Size		budget = side->inner && s->jointype == JOIN_INNER ? s->memlimit / 4 : SIZE_MAX;

	vexec_batch_reset(b);
	vexec_batch_begin_rows(b);
	hjbatch_begin(side, hb, b, b->room, true);
	MemoryContextReset(s->readcxt);
	if (int4_spill(side) &&
		b->cols[0].shape.layout == VEXEC_FIXED && b->cols[0].shape.stride == sizeof(int32))
		read_int4_spill(file, hb, b, budget);
	else
	{
		while (b->nrows < b->room && bytes < budget)
		{
			uint32		len = spill_read(s, side, file);
			int			r = b->nrows;

			if (!len)
				break;
			bytes += len + sizeof(HjKeyVal) * s->nkeys;

			vexec_batch_add_values(b, side->readslot->tts_values, side->readslot->tts_isnull);
			spill_keys(s, side, &hb->keys[r * s->nkeys], &hb->hashes[r], hb->keycxt);
		}
	}
	n = b->nrows;
	if (n == 0)
		return 0;
	if (!side->inner)
		vexec_batch_apply_config(b, &s->node.layout);
	hb->nrows = n;
	if (n % 64 != 0)
		hb->rows[n / 64] &= (UINT64CONST(1) << (n % 64)) - 1;
	for (int w = VEXEC_WORDS(n); w < VEXEC_WORDS(b->room); w++)
		hb->rows[w] = 0;
	return n;
}

/* A late sparse key can change the representation. Replay each resident
 * member exactly once, straight to the spill files if hashing would not fit. */
static void
replay_members(HjState *s, bool spill)
{
	HjSide	   *in = &s->side[1];
	HjKeyVal	key = {0};
	uint32		hash;
	HjBatch		one = {.keys = &key, .hashes = &hash};
	int			row = 0;

	if (spill)
		ExecStoreAllNullTuple(in->rowslot);
	else
		table_rebucket(s, table_buckets(s->nrows));
	s->nrows = 0;
	for (int i = 0; i < s->member_words; i++)
	{
		uint64		word = s->member_bits[i];

		CHECK_FOR_INTERRUPTS();
		while (word)
		{
			key.u.i = (s->member_first + i) * INT64CONST(64) + pg_rightmost_one_pos64(word);
			hash = murmurhash32(key_hash(&s->keys[0], 1, &key));
			if (spill)
				spill_write(s, in, in->rowslot, &key, hash);
			else
				table_add_keys(s, &one, &row, 1);
			word &= word - 1;
		}
	}
	pfree(s->member_bits);
	s->member_bits = NULL;
	s->member_words = 0;
}

/* The table's rows to the level's inner files, and the table emptied. */
static void
spill_table(HjState *s)
{
	HjSide	   *in = &s->side[1];
	TupleTableSlot *rs = in->rowslot;

	if (s->member_bits)
		replay_members(s, true);

	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
		{
			if (int4_spill(in))
			{
				spill_write(s, in, NULL, &ch->keys[r], ch->hashes[r]);
				continue;
			}
			if (s->key_only)
			{
				/* spill_write stores the normalized key separately. */
				ExecStoreAllNullTuple(rs);
				if (s->unequal_col[1])
				{
					int col = s->unequal_col[1] - 1;

					/* The integer residual is by value on this server. */
					rs->tts_isnull[col] = false;
					rs->tts_values[col] = (Datum) ch->minimum[r];
					if (ch->minimum[r] != ch->maximum[r])
						spill_write(s, in, rs, &ch->keys[r], ch->hashes[r]);
					rs->tts_values[col] = (Datum) ch->maximum[r];
				}
				spill_write(s, in, rs, &ch->keys[r], ch->hashes[r]);
				continue;
			}
			ExecClearTuple(rs);
			for (int i = 0; i < in->ncols; i++)
				rs->tts_values[i] = vexec_vec_datum(ch->batch, &ch->batch->cols[i], r,
													&rs->tts_isnull[i]);
			ExecStoreVirtualTuple(rs);
			spill_write(s, in, rs, &ch->keys[r * s->nkeys], ch->hashes[r]);
		}
		CHECK_FOR_INTERRUPTS();
	}
	table_reset(s);
}

/* The level's files, queued in order, ahead of what is queued. */
static void
spill_queue(HjState *s)
{
	List	   *parts = NIL;
	MemoryContext old = MemoryContextSwitchTo(s->node.mcxt);

	for (int p = 0; p < HJ_PARTITIONS; p++)
	{
		HjPart	   *part;

		if (s->parts[0][p] == NULL && s->parts[1][p] == NULL)
			continue;
		part = palloc0(sizeof(HjPart));
		part->outer = s->parts[0][p];
		part->inner = s->parts[1][p];
		part->depth = s->level;
		spill_rewind(part->inner);
		spill_rewind(part->outer);
		parts = lappend(parts, part);
		s->parts[0][p] = s->parts[1][p] = NULL;
		s->spilled_parts++;
	}
	s->pending = list_concat(parts, s->pending);
	s->max_depth = Max(s->max_depth, s->level);
	MemoryContextSwitchTo(old);
}

static void
part_close(HjPart *p)
{
	if (p->inner)
		BufFileClose(p->inner);
	if (p->outer)
		BufFileClose(p->outer);
	p->inner = p->outer = NULL;
}

static void
spill_close_all(HjState *s)
{
	ListCell   *lc;

	foreach(lc, s->pending)
		part_close(lfirst(lc));
	s->pending = NIL;
	if (s->curpart != NULL)
		part_close(s->curpart);
	s->curpart = NULL;
	for (int i = 0; i < 2; i++)
		for (int p = 0; p < HJ_PARTITIONS; p++)
		{
			if (s->parts[i][p])
				BufFileClose(s->parts[i][p]);
			s->parts[i][p] = NULL;
		}
}

/*
 * A partition that does not fit, split by the next level's bits: both its
 * files read through and written again, its parts queued in its place.
 */
static void
split_partition(HjState *s, HjPart *part)
{
	BufFile    *files[2] = {part->outer, part->inner};

	s->level = part->depth + 1;
	for (int i = 0; i < 2; i++)
	{
		HjSide	   *side = &s->side[i];
		uint32		len;

		if (files[i] == NULL)
			continue;
		spill_rewind(files[i]);
		MemoryContextReset(s->readcxt);
		while ((len = spill_read(s, side, files[i])) != 0)
		{
			uint32		hash = DatumGetUInt32(side->readslot->tts_values[side->spill_hash_col]);

			BufFileWrite(part_file(s, i, part_of(hash, s->level)), side->spill_record, len);
			MemoryContextReset(s->readcxt);
			CHECK_FOR_INTERRUPTS();
		}
	}
	part_close(part);
	spill_queue(s);
}

/*
 * A partition's inner rows into the table, its buckets made: true.  False
 * where they do not fit and the bits go further; the partition is then
 * split and its parts queued.
 */
static bool
load_partition(HjState *s, HjPart *part)
{
	HjSide	   *in = &s->side[1];
	int			rows[VEXEC_BATCH_ROWS];

	bool		uniform = true;
	uint32		first_hash = 0;

	part->more = false;
	for (int r = 0; r < VEXEC_BATCH_ROWS; r++)
		rows[r] = r;
	table_reset(s);
	if (part->inner != NULL)
	{
		int			n;

		while ((n = file_batch(s, in, part->inner, &in->cur, in->rowbatch)) > 0)
		{
			if (s->nrows == 0)
				first_hash = in->cur.hashes[0];
			if (s->jointype == JOIN_INNER && !part->blocked && uniform)
				for (int r = 0; r < n && uniform; r++)
					uniform = in->cur.hashes[r] == first_hash;
			table_add(s, &in->cur, rows, n);
			if (table_full(s) && s->jointype == JOIN_INNER &&
				(part->blocked || uniform || part->depth == HJ_MAX_DEPTH))
			{
				part->blocked = true;
				part->more = true;
				break;
			}
			if (part->depth < HJ_MAX_DEPTH && table_full(s))
			{
				table_reset(s);
				split_partition(s, part);
				return false;
			}
			CHECK_FOR_INTERRUPTS();
		}
	}
	if (part->blocked && s->nrows)
		s->blocked_builds++;
	if (!s->key_only)
		s->inner_rows += s->nrows;
	table_link(s);
	return true;
}

/* ---------------------------------------------------------------------
 * Draining a side PostgreSQL leaves unread
 * ---------------------------------------------------------------------
 */

static bool
is_receiving_motion(PlanState *ps)
{
	return IsA(ps, CustomScanState) &&
		strcmp(((CustomScanState *) ps)->methods->CustomName, HJ_MOTION_NAME) == 0 &&
		outerPlanState(ps) == NULL && innerPlanState(ps) == NULL;
}

/*
 * Every Motion a side receives, read to its end, so that its senders stop
 * waiting for it, as gp_core's squelch would stop them; but for a
 * subplan's, which gp_core leaves to the run's end too (gp_motion.c).
 */
static void
drain(HjState *s, PlanState *ps)
{
	if (ps == NULL)
		return;
	check_stack_depth();
	if (is_receiving_motion(ps))
	{
		for (;;)
		{
			TupleTableSlot *slot = ExecProcNode(ps);

			if (TupIsNull(slot))
				break;
			s->node.stats.drained_rows++;
			CHECK_FOR_INTERRUPTS();
		}
		s->node.stats.drained_motions++;
		return;
	}
	drain(s, outerPlanState(ps));
	drain(s, innerPlanState(ps));
	switch (nodeTag(ps))
	{
		case T_AppendState:
			for (int i = 0; i < ((AppendState *) ps)->as_nplans; i++)
				drain(s, ((AppendState *) ps)->appendplans[i]);
			break;
		case T_MergeAppendState:
			for (int i = 0; i < ((MergeAppendState *) ps)->ms_nplans; i++)
				drain(s, ((MergeAppendState *) ps)->mergeplans[i]);
			break;
		case T_SubqueryScanState:
			drain(s, ((SubqueryScanState *) ps)->subplan);
			break;
		case T_CustomScanState:
			foreach_ptr(PlanState, child, ((CustomScanState *) ps)->custom_ps)
				drain(s, child);
			break;
		default:
			break;
	}
}

/*
 * A side the join reads no more: its Motions' senders stopped, where
 * gp_core squelches the join's subtree -- a fragment whose slices stream,
 * the join never run again (GpCoreApi.squelch_subtree, V7) -- else the
 * side's Motions read to their end.  The join reads neither side again
 * once it stops reading one: it gives no row.
 */
static void
drain_side(HjState *s, HjSide *side)
{
	side->touched = true;
	if (!s->squelched && vexec_gp_core_squelch(&s->node.css.ss.ps))
	{
		s->squelched = true;
		s->node.stats.squelched++;
		return;
	}
	if (!s->squelched)
		drain(s, side->ps);
}

/* ---------------------------------------------------------------------
 * Building
 * ---------------------------------------------------------------------
 */

/* Past the memory the table may hold: the grace join, from the first level. */
static void
maybe_spill(HjState *s)
{
	if (s->spilled || !table_full(s))
		return;
	s->spilled = true;
	if (s->jfilter && s->jointype == JOIN_INNER && !s->jf_chain)
	{
		VexecJoinFilter *f = s->jfilter;
		/* Eight KiB including at minimum work_mem. All first-level inner
		 * writes, including the resident table, pass through spill_write. */
		if (f->bits)
			pfree(f->bits);
		if (f->bloom)
			pfree(f->bloom);
		f->bits = NULL;
		f->bloom = MemoryContextAllocZero(s->node.mcxt, 8192);
		f->bloom_mask = 8192 * 8 - 1;
		f->min = PG_INT64_MAX;
		f->max = PG_INT64_MIN;
		f->nvalues = 0;
		begin_pair_filter(s, Max(s->nrows, s->side[1].ps->plan->plan_rows));
		s->jf_spill = true;
	}
	s->level = 1;
	spill_table(s);
}

/* Rows of an inner batch into the table, or past its memory, to the files. */
static void
inner_keep(HjState *s, HjBatch *hb, const int *rows, int n)
{
	HjSide	   *in = &s->side[1];

	if (n == 0)
		return;
	if (s->key_only)
		s->inner_rows += n;
	if (s->key_only && s->nl1 == 0 && !s->spilled && !s->heads)
	{
		if (bitmap_add_keys(s, hb, rows, n))
			return;
		if (s->member_bits)
		{
			if (table_memory(s) + vexec_hash_build_bytes(s->nrows, 0, 0, 1) > s->memlimit)
			{
				s->spilled = true;
				s->level = 1;
				spill_table(s);
			}
			else
				replay_members(s, false);
		}
	}
	if (!s->spilled)
	{
		table_add(s, hb, rows, n);
		return;
	}
	for (int j = 0; j < n; j++)
		spill_batch_row(s, in, hb, rows[j]);
}

/*
 * The inner side, read whole (MultiExecPrivateHash): each row in order --
 * resolved first where the vector child still resolves it, its keys by
 * PostgreSQL's evaluator where they are dirty -- into the table; one of a
 * NULL key kept for a right join's end, else dropped.  For a shared table,
 * the participant's share of it, into its chunks, each copied into the
 * area as it fills (MultiExecParallelHash).
 */
static bool
build(HjState *s, bool bounded)
{
	HjSide	   *in = &s->side[1];
	int		   *run = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	int64		rows_left = bounded ? Max((int64) (4 * s->plan.inner_rows), vexec_batch_rows) : 0;

	table_reset(s);
	while (side_next(s, in))
	{
		HjBatch    *hb = &in->cur;
		int			n = hb->nrows;
		int			nrun = 0;

		if (!bounded && !s->shared && !s->spilled)
		{
			Size		target = vexec_spill_limit(s->memlimit);

			if (target < s->memlimit)
			{
				s->memlimit = target;
				if (s->nrows)
					maybe_spill(s);
			}
		}

		/* The slot probe budgets even rows that have NULL keys. */
		if (bounded && (rows_left -= n) < 0)
			goto too_large;
		for (int r = vexec_bits_next(hb->rows, n, 0); r >= 0; r = vexec_bits_next(hb->rows, n, r + 1))
		{
			bool		dirty_child = hb->child_dirty != NULL && vexec_bit(hb->child_dirty, r);
			bool		dirty_key = vexec_bit(hb->key_dirty, r);

			if (!dirty_child && !dirty_key && !vexec_bit(hb->nullkey, r))
			{
				run[nrun++] = r;
				continue;
			}

			/* the rows before it go first, in order */
			inner_keep(s, hb, run, nrun);
			nrun = 0;
			if (dirty_child)
			{
				TupleTableSlot *slot = vexec_resolve_row((VexecNode *) in->ps, r);
				int			zero = 0;

				if (slot == NULL)
					continue;
				side_one_from_slot(s, in, slot);
				side_load_row(in, &in->one, 0);
				if (!row_keys(s, in, in->one.keys, &in->one.hashes[0], in->one.keycxt))
				{
					if (s->fill_inner)
						keep_null_row(s, in, batch_row_slot(in, &in->one, 0));
					continue;
				}
				inner_keep(s, &in->one, &zero, 1);
				continue;
			}
			if (dirty_key)
			{
				side_load_row(in, hb, r);
				if (!row_keys(s, in, &hb->keys[r * s->nkeys], &hb->hashes[r], hb->keycxt))
				{
					if (s->fill_inner)
						keep_null_row(s, in, batch_row_slot(in, hb, r));
					continue;
				}
				inner_keep(s, hb, &r, 1);
				continue;
			}
			/* a NULL key */
			if (s->fill_inner)
				keep_null_row(s, in, batch_row_slot(in, hb, r));
		}
		inner_keep(s, hb, run, nrun);
		if (s->shared != NULL)
			publish_chunks(s, false);
		else if (bounded)
		{
			if (table_full(s))
				goto too_large;
		}
		else
			maybe_spill(s);
		CHECK_FOR_INTERRUPTS();
	}
	pfree(run);
	if (s->shared != NULL)
	{
		/* this participant's share, copied in; shared_build() links it */
		publish_chunks(s, true);
		s->inner_rows += s->nrows;
		table_reset(s);
		return true;
	}
	s->built = true;
	if (!s->spilled)
	{
		if (!s->key_only)
			s->inner_rows += s->nrows;
		table_link(s);
	}
	return true;

too_large:
	pfree(run);
	return false;
}

/*
 * The outer side's first row, before the table is built, as PostgreSQL
 * fetches it (nodeHashjoin.c:316-332): false where it has none.  A row the
 * vector child still resolves is resolved now, as PostgreSQL's fetch would
 * compute it; its keys wait, as PostgreSQL computes them after the build.
 */
static bool
prefetch_outer(HjState *s)
{
	HjSide	   *out = &s->side[0];

	for (;;)
	{
		HjBatch    *ob = s->ob;
		int			row;

		if (ob == NULL)
		{
			if (!side_next(s, out))
				return false;
			s->ob = &out->cur;
			s->opos = 0;
			continue;
		}
		row = vexec_bits_next(ob->rows, ob->nrows, s->opos);
		if (row < 0)
		{
			s->ob = NULL;
			continue;
		}
		if (ob->child_dirty != NULL && vexec_bit(ob->child_dirty, row))
		{
			TupleTableSlot *slot = vexec_resolve_row((VexecNode *) out->ps, row);

			vexec_bit_clear(ob->child_dirty, row);
			if (slot == NULL)
			{
				vexec_bit_clear(ob->rows, row);
				s->opos = row + 1;
				continue;
			}
			side_one_from_slot(s, out, slot);
			vexec_bit_set(out->one.key_dirty, 0);
			s->cur_resume = row + 1;
			s->resume_ob = ob;
			s->in_one = true;
			s->ob = &out->one;
			s->opos = 0;
		}
		return true;
	}
}

/*
 * The outer side, past the table's memory, to the files: every row, in
 * order, resolved and keyed now, since nothing comes out before the
 * partitions are joined; one of a NULL key kept for a left or anti join's
 * end.
 */
static void
spill_outer(HjState *s)
{
	HjSide	   *out = &s->side[0];

	for (;;)
	{
		HjBatch    *ob = s->ob;
		int			row;

		CHECK_FOR_INTERRUPTS();
		if (ob == NULL)
		{
			if (!side_next(s, out))
				break;
			s->ob = &out->cur;
			s->opos = 0;
			continue;
		}
		row = vexec_bits_next(ob->rows, ob->nrows, s->opos);
		if (row < 0)
		{
			if (s->in_one)
			{
				s->in_one = false;
				s->ob = &out->cur;
				s->opos = s->cur_resume;
			}
			else
				s->ob = NULL;
			continue;
		}
		s->opos = row + 1;
		if (ob->child_dirty != NULL && vexec_bit(ob->child_dirty, row))
		{
			TupleTableSlot *slot = vexec_resolve_row((VexecNode *) out->ps, row);

			vexec_bit_clear(ob->child_dirty, row);
			if (slot == NULL)
				continue;
			side_one_from_slot(s, out, slot);
			vexec_bit_set(out->one.key_dirty, 0);
			s->cur_resume = row + 1;
			s->resume_ob = ob;
			s->in_one = true;
			s->ob = &out->one;
			s->opos = 0;
			continue;
		}
		if (vexec_bit(ob->key_dirty, row))
		{
			vexec_bit_clear(ob->key_dirty, row);
			side_load_row(out, ob, row);
			if (!row_keys(s, out, &ob->keys[row * s->nkeys], &ob->hashes[row], ob->keycxt))
				vexec_bit_set(ob->nullkey, row);
		}
		if (vexec_bit(ob->nullkey, row))
		{
			if (s->fill_outer)
				keep_null_row(s, out, batch_row_slot(out, ob, row));
			continue;
		}
		s->outer_not_empty = true;
		if (s->jf_spill && s->jfilter &&
			!vexec_join_filter_has(s->jfilter, ob->keys[row * s->nkeys + s->jf_key].u.i))
			continue;
		spill_batch_row(s, out, ob, row);
	}
	spill_queue(s);

	/*
	 * A private hash table below Gather gets no CustomScan DSM callbacks.
	 * Publish the worker's cumulative first-level writes in the node's
	 * secondary tuple counter.  Both sides are complete before any output,
	 * even under LIMIT.  A rescan replaces this value, and PostgreSQL adds
	 * each worker's final count once, including across Gather relaunches.
	 */
	if (IsParallelWorker() && s->node.css.ss.ps.instrument)
		s->node.css.ss.ps.instrument->ntuples2 = s->spilled_rows;
}

/*
 * Moving a filter across an inner join can suppress expression evaluation
 * on either input. Accept only simple base scans and expressions whose
 * evaluation order is immaterial. An InitPlan parameter can raise.
 */
static bool
chain_exprs_safe(Plan *plan)
{
	return plan->initPlan == NIL &&
		!vexec_expr_may_raise((Node *) plan->targetlist) &&
		!vexec_expr_may_raise((Node *) plan->qual) &&
		(!IsA(plan, CustomScan) ||
		 !vexec_expr_may_raise((Node *) ((CustomScan *) plan)->custom_exprs));
}

static bool
chain_input_safe(PlanState *ps)
{
	Plan	   *plan = ps->plan;

	return IsA(plan, CustomScan) && ((Scan *) plan)->scanrelid > 0 &&
		vexec_is_vector_node(plan) && chain_exprs_safe(plan);
}

/* Compact the aggregate's selection against the parent's complete build.
 * Keep every row during prefetch, partitioned execution, or a rebuild. */
static int
filter_group_rows(void *owner, VexecBatch *in, const int cols[2], int *rows, int n)
{
	HjState *s = owner;
	int kept = 0;

	if (!s->built || s->spilled || (!s->heads && !s->fingerprints) || s->shared)
		return n;
	for (int j = 0; j < n; j++)
	{
		int row = rows[j];
		HjKeyVal keys[2];
		uint32 hash = 0;
		int k;

		for (k = 0; k < 2; k++)
		{
			VexecVec *v = &in->cols[cols[k]];
			bool isnull;
			Datum d = vexec_vec_datum(in, v, row, &isnull);

			if (isnull)
				break;
			keys[k].u.i = key_int(d, v->type->typlen);
			hash = pg_rotate_left32(hash, 1) ^ key_hash(&s->keys[k], 0, &keys[k]);
		}
		if (k == 2)
		{
			uint32 head;

			hash = murmurhash32(hash);
			head = hash_head(s, hash);
			while (head)
			{
				uint32 rid = head - 1;
				HjChunk *ch = s->chunks[rid >> HJ_CHUNK_SHIFT];
				int r = rid & (HJ_CHUNK_ROWS - 1);

				if (ch->hashes[r] == hash && keys_equal(s, keys, &ch->keys[r * 2]))
				{
					rows[kept++] = row;
					break;
				}
				head = ch->next[r];
			}
		}
	}
	return kept;
}

/*
 * Follow a probe key through the outer inputs of a chain of private inner
 * joins. Every bypassed expression and every build brought forward must
 * be safe to evaluate even when the chain's probe turns out to be empty.
 */
static PlanState *
probe_filter_scan(HjState *s, List *okeys, AttrNumber *attno)
{
	Plan	   *plan = s->node.css.ss.ps.plan;
	PlanState  *probe = s->side[0].ps;
	Var		   *key = (Var *) linitial(okeys);
	AttrNumber	pos;
	TargetEntry *tle;
	const GpCoreApi *core;

	if (vexec_gpu != VEXEC_GPU_OFF || s->jointype != JOIN_INNER ||
		s->nkeys != 1 || s->keys[0].kind != HJ_KEY_INT ||
		plan->parallel_aware || plan->allParam || !chain_exprs_safe(plan) ||
		plan->plan_rows > probe->plan->plan_rows / 4 ||
		!IsA(key, Var) || key->varno != INDEX_VAR ||
		key->varattno < 1 || key->varattno > s->plan.nouter)
		return NULL;
	core = vexec_gp_core();
	if (core != NULL && !core->is_single_node())
		return NULL;

	pos = key->varattno;
	for (HjState *join = s;;)
	{
		PlanState  *inner = join->side[1].ps;
		Plan	   *p = inner->plan;
		Relation	rel;

		if (p->parallel_aware || p->allParam ||
			!(IsA(inner, SeqScanState) ||
			  (IsA(inner, CustomScanState) &&
			   ((CustomScan *) p)->methods == vexec_scan_methods())) ||
			!chain_exprs_safe(p))
			return NULL;
		rel = ((ScanState *) inner)->ss_currentRelation;
		if (rel == NULL || !vexec_heap_reader_possible(rel))
			return NULL;
		if (!IsA(probe, CustomScanState))
			return NULL;
		if (((CustomScanState *) probe)->methods != &hj_exec_methods)
			break;
		join = (HjState *) probe;
		if (join->jointype != JOIN_INNER || !join->simple ||
			probe->plan->parallel_aware || probe->plan->allParam ||
			!chain_exprs_safe(probe->plan))
			return NULL;
		tle = get_tle_by_resno(probe->plan->targetlist, pos);
		if (tle == NULL || !IsA(tle->expr, Var))
			return NULL;
		key = (Var *) tle->expr;
		if (key->varno != INDEX_VAR || key->varattno < 1 || key->varattno > join->plan.nouter)
			return NULL;
		pos = key->varattno;
		probe = join->side[0].ps;
	}
	if (!chain_input_safe(probe) || probe->plan->allParam || probe->plan->plan_rows < 1000000)
		return NULL;
	tle = get_tle_by_resno(probe->plan->targetlist, pos);
	if (tle == NULL || !IsA(tle->expr, Var))
		return NULL;
	key = (Var *) tle->expr;
	if (key->varno != ((Scan *) probe->plan)->scanrelid || key->varlevelsup != 0 ||
		!vexec_scan_can_filter_heap_key(probe, key->varattno))
		return NULL;
	*attno = key->varattno;
	return probe;
}

/*
 * X6: whether the join can lend the vector scan on its outer side its inner
 * keys (exec.h): an inner, semi or right join, which meets an outer row of
 * no inner row's key with none and keeps none such; an integer key, each
 * side's compared by value, the outer side's a column of the scan's
 * relation as it is.
 */
static void
join_filter_setup(HjState *s, List *okeys, List *ikeys)
{
	PlanState  *probe = s->side[0].ps;
	PlanState  *scan = probe;
	HjState    *lower = NULL;

	s->jf_key = -1;
	s->jf_pair_key = -1;
	if (!vexec_enable_join_filter || !s->simple ||
		!(s->jointype == JOIN_INNER || s->jointype == JOIN_SEMI || s->jointype == JOIN_RIGHT) ||
		!IsA(probe, CustomScanState))
		return;
	if (s->jointype == JOIN_INNER && s->nkeys == 2 &&
		!s->node.css.ss.ps.plan->parallel_aware &&
		s->keys[0].kind == HJ_KEY_INT && s->keys[1].kind == HJ_KEY_INT &&
		((CustomScan *) probe->plan)->methods == vexec_agg_methods())
	{
		/* Reading this build first must not force an InitPlan or a
		 * parameterized input that an empty probe would otherwise skip. */
		if (!probe->plan->allParam && !s->side[1].ps->plan->allParam &&
			!s->side[1].ps->initPlan && vexec_state_read_ahead_safe(s->side[1].ps) &&
			!vexec_expr_may_raise((Node *) ikeys))
			s->group_filter = vexec_agg_join_filter(probe, okeys, filter_group_rows, s);
		return;
	}
	if (((CustomScanState *) probe)->methods == &hj_exec_methods)
	{
		PlanState  *fact = probe_filter_scan(s, okeys, &s->jf_attno);

		if (fact != NULL)
		{
			s->jfilter = palloc0(sizeof(VexecJoinFilter));
			s->jfilter->attno = s->jf_attno;
			s->jf_key = 0;
			s->jf_scan = fact;
			s->jf_chain = true;
			s->jf_through_probe = true;
			return;
		}
		/* For (A JOIN B) JOIN C, C's keys restrict B's scan. The lower
		 * join then builds its ordinary filter for A from the surviving B
		 * rows. Only cross pure inner joins, with private build tables.
		 */
		lower = (HjState *) probe;
		if (s->jointype != JOIN_INNER || lower->jointype != JOIN_INNER ||
			!lower->simple || lower->jfilter == NULL || lower->jf_chain ||
			probe->plan->parallel_aware || s->node.css.ss.ps.plan->parallel_aware ||
			!chain_exprs_safe(probe->plan) || !chain_exprs_safe(s->node.css.ss.ps.plan) ||
			!chain_input_safe(lower->side[0].ps) || !chain_input_safe(lower->side[1].ps) ||
			!chain_input_safe(s->side[1].ps))
			return;
		scan = lower->side[1].ps;
	}
	if (!IsA(scan->plan, CustomScan) || ((Scan *) scan->plan)->scanrelid == 0 ||
		!vexec_is_vector_node(scan->plan))
		return;
	for (int k = 0; k < s->nkeys; k++)
	{
		Var		   *v = (Var *) list_nth(okeys, k);
		TargetEntry *tle;
		AttrNumber pos;
		Var		   *sv;

		if (s->keys[k].kind != HJ_KEY_INT || !IsA(v, Var) || v->varno != INDEX_VAR ||
			v->varattno < 1 || v->varattno > s->plan.nouter)
			continue;
		pos = v->varattno;
		if (lower)
		{
			tle = get_tle_by_resno(probe->plan->targetlist, pos);
			if (!tle || !IsA(tle->expr, Var))
				continue;
			sv = (Var *) tle->expr;
			if (sv->varno != INDEX_VAR || sv->varattno <= lower->plan.nouter)
				continue;
			pos = sv->varattno - lower->plan.nouter;
		}
		tle = get_tle_by_resno(scan->plan->targetlist, pos);
		if (!tle || !IsA(tle->expr, Var))
			continue;
		sv = (Var *) tle->expr;
		if (sv->varno != ((Scan *) scan->plan)->scanrelid || sv->varattno < 1 || sv->varlevelsup != 0)
			continue;
		if (s->jf_key >= 0)
		{
			if (!lower && s->jointype == JOIN_INNER && !probe->plan->parallel_aware &&
				!s->node.css.ss.ps.plan->parallel_aware &&
				sv->varattno != s->jf_attno && vexec_scan_can_filter_heap_pairs(scan))
			{
				s->jf_pair_key = k;
				s->jfilter->pair_attno = sv->varattno;
				break;
			}
			continue;
		}
		s->jfilter = palloc0(sizeof(VexecJoinFilter));
		s->jf_key = k;
		s->jf_attno = sv->varattno;
		s->jf_scan = scan;
		if (lower)
		{
			s->jf_chain = true;
			lower->filtered_build = true;
		}
	}
	if (s->jf_key >= 0)
	{
		s->jfilter->attno = s->jf_attno;
		/* VC3: and its source, which the table is then built for first */
		s->jf_source = vexec_scan_takes_join_keys(s->jf_scan, s->jf_attno);
	}
}

static int
int64_cmp(const void *a, const void *b)
{
	int64		x = *(const int64 *) a;
	int64		y = *(const int64 *) b;

	return x < y ? -1 : x > y ? 1 : 0;
}

/*
 * VC3: the inner keys' distinct values, ascending, where there are at most
 * VEXEC_JOIN_KEYS_VALUES of them -- the range's bits set, else the table's
 * keys, where it holds few rows -- for the outer scan's source to pass its
 * units over by; none else, the range alone given.
 */
static void
join_filter_values(HjState *s, VexecJoinFilter *f)
{
	int			n = 0;

	f->nvalues = 0;
	if (f->values == NULL)
		f->values = MemoryContextAlloc(s->node.mcxt, sizeof(int64) * VEXEC_JOIN_KEYS_VALUES);
	if (f->bits != NULL)
	{
		uint64		nwords = VEXEC_WORDS((uint64) f->max - (uint64) f->min + 1);

		for (uint64 w = 0; w < nwords; w++)
		{
			uint64		word = f->bits[w];

			while (word != 0)
			{
				if (n >= VEXEC_JOIN_KEYS_VALUES)
					return;
				f->values[n++] = (int64) ((uint64) f->min + w * 64 + pg_rightmost_one_pos64(word));
				word &= word - 1;
			}
		}
	}
	else
	{
		int64	   *keys;
		int64		nrows = 0;
		int			m = 0;

		for (int c = 0; c < s->nchunks; c++)
			nrows += s->chunks[c]->nrows;
		if (nrows > 4 * VEXEC_JOIN_KEYS_VALUES)
			return;
		keys = palloc(sizeof(int64) * Max(nrows, 1));
		for (int c = 0; c < s->nchunks; c++)
			for (int r = 0; r < s->chunks[c]->nrows; r++)
				keys[m++] = s->chunks[c]->keys[r * s->nkeys + s->jf_key].u.i;
		qsort(keys, m, sizeof(int64), int64_cmp);
		for (int i = 0; i < m; i++)
			if (i == 0 || keys[i] != keys[i - 1])
			{
				if (n >= VEXEC_JOIN_KEYS_VALUES)
				{
					pfree(keys);
					return;
				}
				f->values[n++] = keys[i];
			}
		pfree(keys);
	}
	f->nvalues = n;
}

/*
 * X6: the table built, its rows' key jf_key as the filter -- their range,
 * and a bit a value where the range has at most VEXEC_JOIN_FILTER_BITS
 * values, else a Bloom filter of VEXEC_JOIN_BLOOM_BITS -- lent to the outer
 * scan the first time; none where the table spilled, which holds a part of
 * the keys.
 */
#define VEXEC_JOIN_FILTER_BITS	(UINT64CONST(1) << 23)
#define VEXEC_JOIN_BLOOM_BITS	(UINT64CONST(1) << 22)

static void
join_filter_publish(HjState *s, VexecJoinFilter *f)
{
	f->version++;
	f->off = 0;
	f->active = true;
	if (!s->jf_lent)
	{
		if (s->jf_through_probe)
		{
			vexec_scan_add_heap_join_filter(s->jf_scan, f);
			s->jf_lent = true;
		}
		else
			s->jf_lent = vexec_scan_set_join_filter(s->jf_scan, f);
		if (!s->jf_lent)
		{
			/* the scan cannot take it: none from now on */
			s->jfilter = NULL;
			f->active = false;
		}
	}
}

static void
join_filter_lend(HjState *s)
{
	VexecJoinFilter *f = s->jfilter;
	int64		lo = PG_INT64_MAX;
	int64		hi = PG_INT64_MIN;

	if (f == NULL)
		return;
	f->active = false;
	if (s->jf_spill)
	{
		join_filter_publish(s, f);
		return;
	}
	if (s->spilled || s->nrows == 0)
		return;
	if (s->member_bits)
	{
		/* The scan keeps its filter across table resets. Give it its own copy. */
		int			first = 0;
		int			last = s->member_words - 1;
		int			shift;
		int			words;

		while (!s->member_bits[first])
			first++;
		while (!s->member_bits[last])
			last--;
		shift = pg_rightmost_one_pos64(s->member_bits[first]);
		f->min = (s->member_first + first) * INT64CONST(64) + shift;
		f->max = (s->member_first + last) * INT64CONST(64) + pg_leftmost_one_pos64(s->member_bits[last]);
		words = VEXEC_WORDS(f->max - f->min + 1);
		if (f->bits)
			pfree(f->bits);
		if (f->bloom)
			pfree(f->bloom);
		f->bloom = NULL;
		f->bits = MemoryContextAlloc(s->node.mcxt, words * sizeof(uint64));
		for (int i = 0; i < words; i++)
		{
			f->bits[i] = s->member_bits[first + i] >> shift;
			if (shift && first + i < last)
				f->bits[i] |= s->member_bits[first + i + 1] << (64 - shift);
		}
		if (s->jf_source)
			join_filter_values(s, f);
		join_filter_publish(s, f);
		return;
	}
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
		{
			int64		v = ch->keys[r * s->nkeys + s->jf_key].u.i;

			lo = Min(lo, v);
			hi = Max(hi, v);
		}
	}
	f->min = lo;
	f->max = hi;
	if (f->bits != NULL)
		pfree(f->bits);
	if (f->bloom != NULL)
		pfree(f->bloom);
	f->bits = NULL;
	f->bloom = NULL;
	if ((uint64) hi - (uint64) lo < VEXEC_JOIN_FILTER_BITS)
		f->bits = MemoryContextAllocZero(s->node.mcxt,
										 sizeof(uint64) * VEXEC_WORDS((int) ((uint64) hi - (uint64) lo + 1)));
	else if (s->jf_through_probe)
		return;
	else
	{
		f->bloom = MemoryContextAllocZero(s->node.mcxt, VEXEC_JOIN_BLOOM_BITS / 8);
		f->bloom_mask = (uint32) (VEXEC_JOIN_BLOOM_BITS - 1);
	}
	begin_pair_filter(s, s->nrows);
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *ch = s->chunks[c];

		for (int r = 0; r < ch->nrows; r++)
		{
			int64		v = ch->keys[r * s->nkeys + s->jf_key].u.i;

			if (f->pair_words)
				add_pair(s, &ch->keys[r * s->nkeys]);

			if (f->bits != NULL)
			{
				uint64		i = (uint64) v - (uint64) lo;

				f->bits[i / 64] |= UINT64CONST(1) << (i % 64);
			}
			else
				bloom_insert(f, v);
		}
	}
	if (s->jf_source)
		join_filter_values(s, f);
	join_filter_publish(s, f);
}

/*
 * A shared table, built with the participants that come (HJS_*): this
 * participant's share of the inner side copied in, where it comes while
 * the rows are put in; the buckets allocated by the one the barrier
 * chooses, each participant's chunks' rows linked by it; then a view of
 * every chunk (ExecParallelHashJoin's PHJ_BUILD_* phases).
 */
static void
shared_build(HjState *s)
{
	HjShared   *sh = s->shared;
	EState	   *estate = s->node.css.ss.ps.state;
	int			phase;

	if (hj_wait_event == 0)
		hj_wait_event = WaitEventExtensionNew("VexecHashJoinBuild");
	if (estate->es_query_dsa != NULL)
		s->area = estate->es_query_dsa;
	s->nown = 0;
	s->block_base = NULL;
	phase = BarrierAttach(&sh->barrier);
	if (phase == HJS_BUILD)
	{
		build(s, false);
		if (BarrierArriveAndWait(&sh->barrier, hj_wait_event))
			shared_buckets(s);
		phase = HJS_ALLOCATE;
	}
	if (phase == HJS_ALLOCATE)
	{
		BarrierArriveAndWait(&sh->barrier, hj_wait_event);
		phase = HJS_LINK;
	}
	if (phase == HJS_LINK)
	{
		shared_link(s);
		BarrierArriveAndWait(&sh->barrier, hj_wait_event);
	}
	BarrierDetach(&sh->barrier);
	shared_views(s);
	s->built = true;
}

/*
 * A CTE scan can start a Gather when we look for the first probe row.
 * Its workers keep their slots while the build reads a different CTE.
 * Split the configured budget in proportion to their requests so the
 * build can launch workers without changing either CTE's read order.
 */
static void
reserve_cte_build_workers(HjState *s)
{
	PlanState *probe = s->side[0].ps;
	PlanState *build = s->side[1].ps;
	GatherState *probe_gather;
	GatherState *build_gather;
	Gather *outer;
	Gather *inner;
	Gather *limited;
	int budget = Min(max_parallel_workers, max_worker_processes);
	int workers;
	const GpCoreApi *core;

	/* The leader joins both sets of workers. Without it, splitting a
	 * small budget can leave each scan with only one participant. */
	if (s->jointype != JOIN_INNER || budget < 2 || !parallel_leader_participation ||
		!probe->state->es_use_parallel_mode || IsParallelWorker() ||
		!IsA(probe, CteScanState) || !IsA(build, CteScanState) ||
		Min(probe->plan->plan_rows, build->plan->plan_rows) < vexec_min_rows)
		return;
	probe = ((CteScanState *) probe)->cteplanstate;
	build = ((CteScanState *) build)->cteplanstate;
	if (probe == build || !IsA(probe, GatherState) || !IsA(build, GatherState))
		return;
	probe_gather = (GatherState *) probe;
	build_gather = (GatherState *) build;
	outer = (Gather *) probe->plan;
	inner = (Gather *) build->plan;
	if (probe_gather->initialized || build_gather->initialized ||
		probe_gather->pei || build_gather->pei ||
		outer->single_copy || inner->single_copy ||
		outer->num_workers < 2 || inner->num_workers < 1 ||
		outer->num_workers + inner->num_workers <= budget)
		return;
	core = vexec_gp_core();
	if (core && !core->is_single_node())
		return;

	workers = Max(1, (int64) budget * outer->num_workers /
				  (outer->num_workers + inner->num_workers));
	/* The executor state can be shared by CTE readers. Leave the cached
	 * plan alone so another execution can use its own worker budget. */
	limited = MemoryContextAlloc(probe->state->es_query_cxt, sizeof(Gather));
	*limited = *outer;
	limited->num_workers = workers;
	probe->plan = &limited->plan;
}

/*
 * The table built, and whether the outer side is to be read.  A shared
 * table's participant reads no outer row first: none knows alone that the
 * outer side has none (nodeHashjoin.c's HJ_BUILD_HASHTABLE).
 */
static bool
build_phase(HjState *s)
{
	Plan	   *outer = s->side[0].ps->plan;
	Plan	   *inner = s->side[1].ps->plan;

	if (s->shared != NULL)
		shared_build(s);
	else
	{
		/*
		 * VC3: not where the outer scan's source takes the table's keys,
		 * which its first unit would be read without
		 */
		if (!s->fill_inner && !s->jf_source && !s->jf_chain && !s->group_filter &&
			(s->fill_outer ||
			 (outer->startup_cost < inner->total_cost && !s->outer_not_empty)))
		{
			reserve_cte_build_workers(s);
			if (!prefetch_outer(s))
			{
				s->outer_not_empty = false;
				drain_side(s, &s->side[1]);
				return false;
			}
			s->outer_not_empty = true;
		}
		build(s, false);
		if (s->ob && s->side[0].cur.probe_dict &&
			(s->spilled || !prepare_dict_matches(s, s->side[0].cur.probe_dict)))
			s->side[0].cur.probe_dict = NULL;
	}
	join_filter_lend(s);

	/* an inner side with nothing to match: the outer side is not read */
	if (s->nrows == 0 && !s->spilled && s->side[1].nullrows == NULL && !s->fill_outer)
	{
		drain_side(s, &s->side[0]);
		return false;
	}
	s->outer_not_empty = false;
	return true;
}

/* ---------------------------------------------------------------------
 * The device strategy (§3.11, "The operators on the device", V8c)
 * ---------------------------------------------------------------------
 *
 * Where the node may take it as it begins -- an inner, left, semi or anti
 * join whose hash clauses are its keys' equalities, its keys integers,
 * bits or bytes, its table its own -- and its table, once built, fits its
 * memory: the table's keys go to the device, a row for each rid, and the
 * outer side is probed there a window of batches at a time -- each batch
 * copied, so that it outlives the child's next one, and its rows' keys
 * gathered into one probe chunk.  The device answers each outer row's
 * matching rids, in the order the row's bucket would give them: the rid
 * inserted last first.  The rounds then take a row's candidates from those
 * pairs in place of its bucket's walk, and everything after -- the first
 * level, a semi join's first match, an outer row null-extended -- is as it
 * is.  The table is built as it is either way: a row the device has no
 * pairs for -- one whose keys PostgreSQL's evaluator computes, a row the
 * child resolves, the rows of a window the device did not answer -- walks
 * its bucket, and so does every row after the executor is lost; a row
 * whose pairs it lost part way walks it past the pairs it had taken.  A
 * window ends at a batch with rows its vector child still resolves, which
 * the child can resolve only before its next batch is read.
 */

typedef struct HjDevice
{
	VexecDevTask *t;
	bool		started;
	bool		lost;
	const char *why;
	const char *device;
	VexecDevColType *types;		/* per key: INT64, or STRING */
	int			wmax;			/* the batches a window takes */
	int			wn;				/* the window's, */
	int			wnext;			/* and the next probed */
	HjBatch    *win;
	int32	  **chunkrow;		/* per window batch, per row: its probe
								 * chunk's row, or -1 */
	MemoryContext wcxt;			/* the window's copies */
	bool		pairs;			/* the window's rows have the device's pairs */
	uint32		pages[2];
	int			npages;
	const int32 *pp;			/* the answer page's pairs: probe rows, */
	const int32 *pb;			/* and rids */
	uint32		np;
	uint32		pi;
	bool		more;			/* pages after it */
	bool		continues;		/* its last row's pairs go on */
	int64		taken;			/* the in-progress row's pairs taken so far */
	int			skip;			/* a row whose pairs were lost part way: the
								 * matches its bucket's walk passes over */

	/* EXPLAIN ANALYZE's */
	int64		windows;
	int64		probe_rows;
	int64		pairs_total;
	int64		bucket_rows;	/* rows of a window that walked their bucket */
	VexecDevFigures fig;
} HjDevice;

/* The node's device side, where it may take it as it begins; else why not. */
static void
dev_setup(HjState *s)
{
	const char *why = NULL;
	HjDevice   *d;

	if (!vexec_device_wanted(s->plan.device, vexec_enable_gpu_hashjoin, &why))
	{
		s->dev_why = why;
		return;
	}
	if (s->jointype != JOIN_INNER && s->jointype != JOIN_LEFT && s->jointype != JOIN_SEMI &&
		s->jointype != JOIN_ANTI)
		why = "a join of another type than inner, left, semi or anti";
	else if (!s->simple)
		why = "hash clauses that are not its keys' equalities";
	if (why == NULL)
		for (int k = 0; k < s->nkeys && why == NULL; k++)
			if (s->keys[k].kind == HJ_KEY_FMGR)
				why = "a key compared by its operator's functions";
	if (why != NULL)
	{
		s->dev_why = why;
		return;
	}
	d = palloc0(sizeof(HjDevice));
	d->types = palloc0_array(VexecDevColType, Max(s->nkeys, 1));
	for (int k = 0; k < s->nkeys; k++)
		d->types[k].type = s->keys[k].kind == HJ_KEY_BYTES ? VEXEC_DEV_STRING : VEXEC_DEV_INT64;
	d->wmax = Max(Min(vexec_gpu_chunk_rows / vexec_batch_rows, 64), 1);
	d->win = palloc0_array(HjBatch, d->wmax);
	d->chunkrow = palloc0_array(int32 *, d->wmax);
	d->wcxt = AllocSetContextCreate(s->node.mcxt, "VecHashJoin device window", ALLOCSET_DEFAULT_SIZES);
	s->dev = d;
}

static void
dev_end_task(HjDevice *d)
{
	if (d->t == NULL)
		return;
	d->fig.chunks += d->t->fig.chunks;
	d->fig.rows += d->t->fig.rows;
	d->fig.bytes += d->t->fig.bytes;
	d->fig.answers += d->t->fig.answers;
	d->fig.answer_rows += d->t->fig.answer_rows;
	d->fig.answer_bytes += d->t->fig.answer_bytes;
	d->fig.wait_ms += d->t->fig.wait_ms;
	d->fig.device_ms += d->t->fig.device_ms;
	d->fig.gpu_ms += d->t->fig.gpu_ms;
	vexec_devtask_end(d->t);
	d->t = NULL;
}

/* The device given up for the rest of the join: every row walks its bucket. */
static void
dev_lose(HjState *s, const char *why)
{
	HjDevice   *d = s->dev;
	MemoryContext old = MemoryContextSwitchTo(s->node.mcxt);

	d->why = pstrdup(why);
	MemoryContextSwitchTo(old);
	d->lost = true;
	d->pairs = false;
	d->np = d->pi = 0;
	d->more = false;
	dev_end_task(d);
}

static const char *
dev_answer_why(HjDevice *d, int status)
{
	return psprintf("the device's answer was \"%s\"%s%s", vexec_dev_status_name(status),
					d->t && d->t->message[0] ? ": " : "", d->t ? d->t->message : "");
}

/* A row's keys into a chunk, as the device holds them. */
static void
dev_put_keys(HjState *s, VexecDevFill *f, const HjKeyVal *kv, bool isnull)
{
	for (int k = 0; k < s->nkeys; k++)
	{
		if (s->keys[k].kind == HJ_KEY_BYTES)
			vexec_devfill_put(f, k, isnull ? NULL : kv[k].u.p, isnull ? 0 : (uint32) kv[k].len, isnull);
		else
			vexec_devfill_put(f, k, &kv[k].u.i, sizeof(int64), isnull);
	}
}

/* The bytes the rows' string keys take, a key each, into strings[]. */
static void
dev_key_bytes(HjState *s, const HjKeyVal *kv, int nrows, uint64 *strings)
{
	for (int k = 0; k < s->nkeys; k++)
	{
		strings[k] = 0;
		if (s->keys[k].kind == HJ_KEY_BYTES)
			for (int r = 0; r < nrows; r++)
				strings[k] += kv[r * s->nkeys + k].len;
	}
}

/*
 * The task begun and the table's keys sent, a row for each rid -- a
 * chunk of the table short of its rows padded with NULL keys, which meet
 * no row -- once the table is built: false, the join then on the CPU,
 * where it is not.
 */
static bool
dev_start(HjState *s)
{
	HjDevice   *d = s->dev;
	MemoryContext old = MemoryContextSwitchTo(s->node.mcxt);
	VexecDevProgram *prog;
	Size		len;
	const char *why;
	int			c = 0;
	uint64		strings[INDEX_MAX_KEYS];
	int			status;

	d->started = true;
	if (s->spilled || s->shared != NULL)
	{
		d->lost = true;
		d->why = s->spilled ? "its table spilled to partitions" : "a table its participants share";
		MemoryContextSwitchTo(old);
		return false;
	}
	len = sizeof(VexecDevProgram) + VEXEC_DEV_ALIGN(sizeof(VexecDevColType) * s->nkeys);
	prog = palloc0(len);
	prog->ncols = s->nkeys;
	prog->memory = (uint64) (s->nrows * (s->nkeys * 8 + 16) * 3);
	prog->admission_wait_ms = VEXEC_DEV_WAIT_DEFAULT;
	memcpy(vexec_dev_program_cols(prog), d->types, sizeof(VexecDevColType) * s->nkeys);
	d->t = vexec_devtask_begin(VEXEC_DEV_OP_JOIN, prog, len, s->node.mcxt, &why);
	pfree(prog);
	if (d->t == NULL)
	{
		d->lost = true;
		d->why = why;
		MemoryContextSwitchTo(old);
		return false;
	}
	d->device = vexec_device_ready() ? vexec_device_ready()->device_name() : NULL;
	d->device = d->device ? pstrdup(d->device) : "the device";
	d->npages = vexec_devtask_claim_answers(d->t, lengthof(d->pages), d->pages);
	d->t->held += d->npages;
	MemoryContextSwitchTo(old);
	if (d->npages == 0)
	{
		dev_lose(s, "no block of the arena for its answers");
		return false;
	}

	/* the table's keys, in chunks of the device's rows */
	while (c < s->nchunks)
	{
		VexecDevFill *f = vexec_devfill_begin(d->t, s->nkeys, d->types,
											  (uint32) Max(vexec_gpu_chunk_rows, HJ_CHUNK_ROWS), 0);

		if (f == NULL)
		{
			dev_lose(s, "no room in the arena for the table's keys");
			return false;
		}
		f->first_row = (uint64) c << HJ_CHUNK_SHIFT;
		for (; c < s->nchunks; c++)
		{
			HjChunk    *ch = s->chunks[c];
			int			rows = c < s->nchunks - 1 ? HJ_CHUNK_ROWS : ch->nrows;

			dev_key_bytes(s, ch->keys, ch->nrows, strings);
			if (!vexec_devfill_room(f, rows, strings))
			{
				if (f->nrows == 0)
				{
					vexec_devfill_free(f);
					dev_lose(s, "a chunk of the table's keys larger than the arena takes");
					return false;
				}
				break;
			}
			for (int r = 0; r < rows; r++)
				dev_put_keys(s, f, r < ch->nrows ? &ch->keys[r * s->nkeys] : NULL, r >= ch->nrows);
			vexec_devfill_rows(f, rows);
			CHECK_FOR_INTERRUPTS();
		}
		vexec_devfill_submit_side(f, 0);
		status = vexec_devtask_wait(d->t);
		vexec_devfill_free(f);
		if (status != VEXEC_DEV_OK)
		{
			dev_lose(s, dev_answer_why(d, status));
			return false;
		}
	}
	return true;
}

/* The answer's next page of pairs: false where there is none to read. */
static bool
dev_page(HjState *s)
{
	HjDevice   *d = s->dev;
	const VexecDevAnswer *a;
	int			status;

	status = vexec_devtask_answer_page(d->t, d->npages, d->pages, 0);
	if (status != VEXEC_DEV_OK && status != VEXEC_DEV_MORE)
	{
		dev_lose(s, dev_answer_why(d, status));
		return false;
	}
	a = vexec_devtask_answer(d->t);
	d->np = a->nrows;
	d->pi = 0;
	d->more = status == VEXEC_DEV_MORE;
	d->continues = (a->flags & VEXEC_DEV_ANSF_ROW_CONTINUES) != 0;
	if (a->nrows > 0)
	{
		const VexecDevAnsCol *cols = vexec_dev_answer_cols((VexecDevAnswer *) a);

		d->pp = (const int32 *) vexec_devans_values(d->t, &cols[0]);
		d->pb = (const int32 *) vexec_devans_values(d->t, &cols[1]);
	}
	d->pairs_total += a->nrows;
	return true;
}

/* A side batch copied into the window's memory, with its keys and bitmaps. */
static void
dev_clone(HjState *s, HjBatch *dst, const HjBatch *src, MemoryContext cxt)
{
	MemoryContext old = MemoryContextSwitchTo(cxt);
	int			n = src->nrows;
	Size		words = sizeof(uint64) * VEXEC_WORDS(Max(n, 1));

	memset(dst, 0, sizeof(HjBatch));
	/* the values of the rows there are, but those the child still resolves */
	if (src->child_dirty != NULL)
	{
		uint64	   *defined = palloc(words);

		for (int w = 0; w < VEXEC_WORDS(Max(n, 1)); w++)
			defined[w] = src->rows[w] & ~src->child_dirty[w];
		dst->batch = vexec_batch_clone(cxt, src->batch, defined);
	}
	else
		dst->batch = vexec_batch_clone(cxt, src->batch, src->rows);
	dst->nrows = n;
	dst->rows = palloc(words);
	memcpy(dst->rows, src->rows, words);
	if (src->child_dirty != NULL)
	{
		dst->child_dirty = palloc(words);
		memcpy(dst->child_dirty, src->child_dirty, words);
	}
	dst->key_dirty = palloc(words);
	memcpy(dst->key_dirty, src->key_dirty, words);
	dst->nullkey = palloc(words);
	memcpy(dst->nullkey, src->nullkey, words);
	dst->hashes = palloc(sizeof(uint32) * VEXEC_BATCH_ROWS);
	memcpy(dst->hashes, src->hashes, sizeof(uint32) * Max(n, 1));
	dst->keys = palloc0(sizeof(HjKeyVal) * Max(s->nkeys, 1) * VEXEC_BATCH_ROWS);
	memcpy(dst->keys, src->keys, sizeof(HjKeyVal) * Max(s->nkeys, 1) * Max(n, 1));
	/* a key's bytes, wherever they were, the copy's own */
	for (int k = 0; k < s->nkeys; k++)
		if (s->keys[k].kind == HJ_KEY_BYTES)
			for (int r = 0; r < n; r++)
			{
				HjKeyVal   *kv = &dst->keys[r * s->nkeys + k];

				if (kv->u.p != NULL && kv->len > 0)
				{
					char	   *p = palloc(kv->len);

					memcpy(p, kv->u.p, kv->len);
					kv->u.p = p;
				}
			}
	dst->matched = palloc0(VEXEC_BATCH_ROWS);
	dst->keycxt = AllocSetContextCreate(cxt, "VecHashJoin window keys", ALLOCSET_SMALL_SIZES);
	MemoryContextSwitchTo(old);
}

/*
 * The next window: up to wmax batches of the outer side, copied, and the
 * keys of those of their rows a probe can take sent as one chunk, its
 * pairs' first page read.  False at the outer side's end.
 */
static bool
dev_window(HjState *s)
{
	HjDevice   *d = s->dev;
	HjSide	   *out = &s->side[0];
	VexecDevFill *f;
	int32		k = 0;
	uint64		strings[INDEX_MAX_KEYS];
	int			status;

	MemoryContextReset(d->wcxt);
	d->wn = d->wnext = 0;
	d->pairs = false;
	d->np = d->pi = 0;
	d->more = false;
	f = vexec_devfill_begin(d->t, s->nkeys, d->types, (uint32) d->wmax * vexec_batch_rows, 0);
	if (f == NULL)
	{
		dev_lose(s, "no room in the arena for a probe");
		return false;
	}
	while (d->wn < d->wmax && side_next(s, out))
	{
		HjBatch    *hb = &d->win[d->wn];
		int32	   *cr;
		int			n;
		bool		dirty;

		dev_clone(s, hb, &out->cur, d->wcxt);
		n = hb->nrows;
		cr = MemoryContextAlloc(d->wcxt, sizeof(int32) * Max(n, 1));
		dirty = hb->child_dirty != NULL && vexec_bits_any(hb->child_dirty, n);
		dev_key_bytes(s, hb->keys, n, strings);
		if (!vexec_devfill_room(f, n, strings))
		{
			/* no room: the batch's rows walk their buckets */
			for (int r = 0; r < n; r++)
				cr[r] = -1;
		}
		else
		{
			for (int r = 0; r < n; r++)
			{
				cr[r] = -1;
				if (!vexec_bit(hb->rows, r) || vexec_bit(hb->key_dirty, r) || vexec_bit(hb->nullkey, r) ||
					(hb->child_dirty != NULL && vexec_bit(hb->child_dirty, r)))
					continue;
				dev_put_keys(s, f, &hb->keys[r * s->nkeys], false);
				vexec_devfill_rows(f, 1);
				cr[r] = k++;
			}
		}
		d->chunkrow[d->wn] = cr;
		d->wn++;
		/* the child resolves its rows before its next batch is read */
		if (dirty)
			break;
	}
	if (d->wn == 0)
	{
		vexec_devfill_free(f);
		return false;
	}
	d->windows++;
	if (k == 0)
	{
		vexec_devfill_free(f);
		return true;
	}
	vexec_devfill_submit_side(f, 1);
	status = vexec_devtask_wait(d->t);
	vexec_devfill_free(f);
	if (status != VEXEC_DEV_OK)
	{
		dev_lose(s, dev_answer_why(d, status));
		return true;
	}
	d->probe_rows += k;
	/* the probe's answer says how many pairs; a page's answer is the page's */
	if (vexec_devtask_answer(d->t)->value == 0)
	{
		d->pairs = true;
		d->np = d->pi = 0;
		d->more = false;
	}
	else
		d->pairs = dev_page(s);
	return true;
}

/* The probe chunk's row of the batch's row, or -1: its bucket walked. */
static inline int32
dev_row(HjState *s, HjBatch *ob, int row)
{
	HjDevice   *d = s->dev;

	if (d == NULL || !d->pairs || ob < d->win || ob >= d->win + d->wn)
		return -1;
	return d->chunkrow[ob - d->win][row];
}

/*
 * The next rid of probe row k's pairs, not yet taken: false where its
 * pairs are done -- or lost, d->pairs then false, and the row's bucket is
 * walked past the pairs it took.  A page ends where a row's pairs end
 * unless it says the row goes on: so a page whose last row is k, and goes
 * not on, holds all of k's.
 */
static bool
dev_peek(HjState *s, int32 k, uint32 *rid)
{
	HjDevice   *d = s->dev;

	for (;;)
	{
		while (d->pi < d->np && d->pp[d->pi] < k)
			d->pi++;
		if (d->pi < d->np)
		{
			if (d->pp[d->pi] != k)
				return false;
			*rid = (uint32) d->pb[d->pi];
			return true;
		}
		if (!d->more)
			return false;
		if (d->np > 0 && d->pp[d->np - 1] == k && !d->continues)
			return false;
		if (!dev_page(s))
			return false;
	}
}

/*
 * The device side for a run again, or the node's end: the task over, the
 * window dropped.  A rescan that keeps the table begins a task again, the
 * table's keys sent again, at its first probe.
 */
static void
dev_reset(HjState *s)
{
	HjDevice   *d = s->dev;

	if (d == NULL)
		return;
	dev_end_task(d);
	MemoryContextReset(d->wcxt);
	d->wn = d->wnext = 0;
	d->pairs = false;
	d->np = d->pi = 0;
	d->more = false;
	d->started = false;
	d->lost = false;
	s->inprog_k = -1;
	s->resume_ob = NULL;
}

/* ---------------------------------------------------------------------
 * Probing: rounds of join rows
 * ---------------------------------------------------------------------
 */

/* The outer side's next batch: the child's, or the partition's. */
static bool
outer_next(HjState *s)
{
	HjSide	   *out = &s->side[0];
	HjDevice   *d = s->dev;

	/* V8c: the window's next batch, a window read where it is done */
	if (d != NULL && d->started && !s->spilled && (d->wnext < d->wn || !d->lost))
	{
		if (d->wnext >= d->wn && !dev_window(s))
		{
			if (!d->lost)
				return false;
			/* lost before a window: the rest as the node reads it without one */
		}
		else
		{
			s->ob = &d->win[d->wnext++];
			s->opos = 0;
			s->inprog = -1;
			return true;
		}
	}
	if (s->spilled)
	{
		if (s->curpart == NULL || s->curpart->outer == NULL ||
			file_batch(s, out, s->curpart->outer, &out->cur, out->rowbatch) == 0)
			return false;
	}
	else if (!side_next(s, out))
		return false;
	s->ob = &out->cur;
	s->opos = 0;
	s->inprog = -1;
	return true;
}

static void
mark_matched(HjState *s, uint32 rid)
{
	HjChunk    *ch = s->chunks[rid >> HJ_CHUNK_SHIFT];

	vexec_bit_set(ch->matched, rid & (HJ_CHUNK_ROWS - 1));
}

static void
add_join_row(HjState *s, int kind, int outer, int inner, uint8 flags)
{
	int			j = s->jr_n++;

	Assert(j < VEXEC_BATCH_ROWS);
	s->jr_kind[j] = kind;
	s->jr_outer[j] = outer;
	s->jr_inner[j] = inner;
	s->jr_flags[j] = flags;
}

/*
 * The first level of the round's candidates still to be evaluated: their
 * columns gathered, the hash clauses -- unless the keys' equality decided
 * them -- and the join quals in their order, each over the pairs the ones
 * before it passed.  A pair a kernel could not decide, or that a row-by-row
 * qual must decide, is undecided.  They run ahead of PostgreSQL's order,
 * so not exactly.
 */
static void
first_level(HjState *s)
{
	VexecNode  *m = s->match;
	VexecBatch *cb = s->candbatch;
	HjBatch    *ob = s->jr_ob;
	int			n = 0;
	int		   *oidx;
	int		   *rid1;
	VexecEval	e;
	uint64	   *active;
	bool		lazy = s->l1_first_lazy < s->nl1;

	for (int i = 0; i < s->c_n; i++)
		if (s->c_status[i] == HJ_C_EVAL)
			s->c_idx[n++] = i;
	if (n == 0)
		return;

	vexec_batch_reset(m->work);
	oidx = vexec_batch_alloc(m->work, sizeof(int) * n);
	rid1 = vexec_batch_alloc(m->work, sizeof(int) * n);
	for (int j = 0; j < n; j++)
	{
		oidx[j] = s->c_outer[s->c_idx[j]];
		rid1[j] = (int) s->c_rid[s->c_idx[j]] + 1;
	}
	vexec_batch_reset(cb);
	cb->nrows = n;
	for (int c = 0; c < m->ninput; c++)
	{
		int			attno = m->input_attnos[c];

		if (attno <= s->plan.nouter)
			vec_take(cb, &cb->cols[c], &ob->batch->cols[attno - 1], oidx, n);
		else
			gather_table(s, cb, &cb->cols[c], attno - s->plan.nouter - 1, rid1, n);
	}

	m->in = cb;
	m->loaded_row = -1;
	memset(&e, 0, sizeof(e));
	e.node = m;
	e.in = cb;
	e.work = m->work;
	e.nrows = n;
	e.redo = vexec_bitmap_alloc(m->work, n, false);
	e.exact = false;
	e.econtext = m->eager_econtext;
	active = vexec_bitmap_alloc(m->work, n, true);
	for (int q = 0; q < s->l1_first_lazy && vexec_bits_any(active, n); q++)
		active = vexec_eval_qual(&e, s->l1[q].eager, active);
	ResetExprContext(m->eager_econtext);

	for (int j = 0; j < n; j++)
	{
		int			i = s->c_idx[j];

		if (vexec_bit(e.redo, j))
			s->c_status[i] = HJ_C_UNDECIDED;
		else if (!vexec_bit(active, j))
		{
			s->c_status[i] = HJ_C_NO;
			s->join_filtered++;
		}
		else
			s->c_status[i] = lazy ? HJ_C_UNDECIDED : HJ_C_MATCH;
	}
}

/*
 * The round's join rows, from its outer rows and their candidates, as
 * PostgreSQL would come to them (nodeHashjoin.c:540-640): a pair that
 * matched comes out; a semi, anti or inner-unique join's outer row stops at
 * its first match; a left or anti join's outer row that met none comes
 * null-extended after its pairs.  A row whose fate hangs on an undecided
 * pair before it is undecided too.
 */
static void
assign(HjState *s)
{
	HjBatch    *ob = s->jr_ob;
	bool		stop_at_match = s->single_match || s->jointype == JOIN_ANTI;

	for (int ri = 0; ri < s->r_n; ri++)
	{
		int			oi = s->r_row[ri];
		bool		matched = ob->matched[oi] != 0;
		bool		pending = false;

		for (int ci = s->r_first[ri]; ci < s->r_first[ri] + s->r_count[ri]; ci++)
		{
			uint8		st = s->c_status[ci];
			int			rid1 = (int) s->c_rid[ci] + 1;

			if (stop_at_match && matched)
				break;
			if (st == HJ_C_NO)
				continue;
			if (st == HJ_C_UNDECIDED)
			{
				add_join_row(s, HJ_JR_PAIR, oi, rid1, HJ_JR_UND);
				pending = true;
				continue;
			}
			/* a match */
			if (s->jointype == JOIN_ANTI)
			{
				/* never a row of its own; with none undecided before, decided */
				if (!pending)
					ob->matched[oi] = 1;
				matched = true;
				break;
			}
			if (pending && stop_at_match)
			{
				/* it comes out where the undecided ones before it did not match */
				add_join_row(s, HJ_JR_PAIR, oi, rid1, HJ_JR_UND | HJ_JR_KNOWN);
				matched = true;
				break;
			}
			add_join_row(s, HJ_JR_PAIR, oi, rid1, 0);
			ob->matched[oi] = 1;
			matched = true;
			if (s->fill_inner)
				mark_matched(s, s->c_rid[ci]);
		}
		if (s->r_complete[ri] && s->fill_outer && !matched)
			add_join_row(s, HJ_JR_FILL, oi, 0, pending ? HJ_JR_UND : 0);
	}
}

/* Resolve an adjacent child's row map once for all its deferred columns.
 * Leave no borrowed row indexes in the result given to other operators. */
static void
take_probe_columns(HjState *s, VexecBatch *jb, int n)
{
	const int  *previous = NULL;

	for (int c = 0; c < s->plan.nouter; c++)
	{
		VexecVec   *dst = &jb->cols[c];
		const VexecVec *src;
		const int  *rows = s->jr_outer;

		if (!s->jr_ob)
		{
			vec_nulls(jb, dst, n);
			continue;
		}
		src = &s->jr_ob->batch->cols[c];
		if (src->encoding == VEXEC_JOIN_INDEXED)
		{
			if (previous != src->row_index)
			{
				for (int i = 0; i < n; i++)
					s->jr_tmp[i] = rows[i] < 0 ? -1 : src->row_index[rows[i]];
				previous = src->row_index;
			}
			vec_take(jb, dst, src->indexed_base, s->jr_tmp, n);
		}
		else if (s->defer_outer && bms_is_member(c + 1, s->defer_outer) &&
				 src->encoding == VEXEC_FLAT && !s->spilled && n >= 16 &&
				 (src->shape.layout == VEXEC_SCALED || src->shape.layout == VEXEC_VIEW ||
				  src->shape.layout == VEXEC_OFFSETS || src->shape.layout == VEXEC_DATUM ||
				  (src->shape.layout == VEXEC_FIXED && src->shape.width >= 8)))
		{
			/* Only inner joins lend their outer rows: every index denotes a
			 * real row. The producer cannot advance while its parent probes. */
			dst->shape = src->shape;
			dst->encoding = VEXEC_JOIN_INDEXED;
			dst->nvalues = n;
			dst->indexed_base = src;
			dst->row_index = rows;
			s->deferred_values += n;
		}
		else
			vec_take(jb, dst, src, rows, n);
	}
}

/* The round's join rows, gathered: node->in, its rows still to be decided. */
static void
make_join_rows(HjState *s)
{
	VexecBatch *jb = s->node.in;
	int			n = s->jr_n;
	uint64	   *und = NULL;
	int			c;

	vexec_batch_reset(jb);
	jb->nrows = n;
	jb->selection = NULL;
	take_probe_columns(s, jb, n);
	if (s->jr_src == HJ_SRC_BATCH)
		for (int j = 0; j < n; j++)
			s->jr_tmp[j] = s->jr_inner[j] - 1;
	for (c = 0; c < s->plan.ninner; c++)
	{
		VexecVec   *dst = &jb->cols[s->plan.nouter + c];

		switch (s->jr_src)
		{
			case HJ_SRC_TABLE:
				gather_table(s, jb, dst, c, s->jr_inner, n);
				break;
			case HJ_SRC_BATCH:
				vec_take(jb, dst, &s->jr_ib->batch->cols[c], s->jr_tmp, n);
				break;
			default:
				vec_nulls(jb, dst, n);
				break;
		}
	}
	for (int j = 0; j < n; j++)
		if (s->jr_flags[j] & HJ_JR_UND)
		{
			if (und == NULL)
				und = vexec_bitmap_alloc(s->node.work, n, false);
			vexec_bit_set(und, j);
		}
	s->node.child_redo = und;
	s->node.loaded_row = -1;
	s->rounds++;
}

/*
 * A round of join rows from the outer side: its rows in order, from one
 * outer batch, until the join rows would pass a batch, or an outer row must
 * wait for every row before it to be consumed -- one the vector child
 * still resolves, or whose keys PostgreSQL's evaluator computes.  False at
 * the outer side's end.
 */
/*
 * X5: the outer rows' probes in a window, as Velox's (velox/exec/
 * HashTable.cpp): the bucket of the row 16 on fetched, and the first row of
 * the bucket of the row 8 on -- its hash, its link and its keys, which the
 * walk reads in turn, each a miss of its own in a table past the caches.
 * A row ahead the round never reaches costs a fetch for nothing.
 */
static inline void
probe_ahead(HjState *s, HjBatch *ob, int row)
{
	if (row + 16 < ob->nrows)
		__builtin_prefetch(&s->heads[ob->hashes[row + 16] & s->mask]);
	if (row + 8 < ob->nrows)
	{
		uint32		head = s->heads[ob->hashes[row + 8] & s->mask];

		if (head != 0)
		{
			HjChunk    *ch = s->chunks[(head - 1) >> HJ_CHUNK_SHIFT];
			int			cr = (head - 1) & (HJ_CHUNK_ROWS - 1);

			__builtin_prefetch(&ch->hashes[cr]);
			__builtin_prefetch(&ch->next[cr]);
			__builtin_prefetch(&ch->keys[cr * s->nkeys]);
		}
	}
}

/* Resolve a code once against this build, including a code with no match. */
static uint32
probe_dict_code(HjState *s, const VexecVec *v, int row)
{
	int			code = v->codes[row];
	uint32	   *entry = &s->dict_matches[code];

	if (*entry == 0)
	{
		HjKey	   *key = &s->keys[0];
		uint32		hash = murmurhash32(key->dictionaries[0].hashes[code]);
		uint32		head = hash_head(s, hash);
		HjKeyVal	value;
		Size		len;

		vexec_vec_value_bytes(v->dictionary, code, &value.u.p, &len);
		value.len = (int32) len;
		while (head)
		{
			HjChunk    *ch = s->chunks[(head - 1) >> HJ_CHUNK_SHIFT];
			int			cr = (head - 1) & (HJ_CHUNK_ROWS - 1);

			if (ch->hashes[cr] == hash && key_equal(key, &value, &ch->keys[cr]))
				break;
			head = ch->next[cr];
		}
		*entry = head ? head : PG_UINT32_MAX;
		s->dict_probes++;
	}
	return *entry == PG_UINT32_MAX ? 0 : *entry;
}

static bool
probe_round(HjState *s)
{
	HjSide	   *out = &s->side[0];
	const int	limit = vexec_batch_rows;
	bool		stop_at_match = s->single_match || s->jointype == JOIN_ANTI;
	bool		full = false;

	s->c_n = 0;
	s->r_n = 0;
	s->jr_n = 0;

	while (!full)
	{
		HjBatch    *ob = s->ob;
		int			row;
		HjKeyVal   *okv;
		uint32		h;

		CHECK_FOR_INTERRUPTS();
		if (ob == NULL)
		{
			if (s->r_n > 0)
				break;			/* never two outer batches in a round */
			if (!outer_next(s))
				return false;
			continue;
		}

		if (s->inprog >= 0)
		{
			/* a row a round before left part way: a round begins with it */
			Assert(s->r_n == 0);
			row = s->inprog;
			s->jr_ob = ob;
			s->r_row[0] = row;
			s->r_first[0] = 0;
			s->r_count[0] = 0;
			s->r_complete[0] = false;
			s->r_n = 1;
			if (stop_at_match && ob->matched[row])
				s->inprog_next = 0;
		}
		else
		{
			row = vexec_bits_next(ob->rows, ob->nrows, s->opos);
			if (row < 0)
			{
				if (s->in_one)
				{
					s->in_one = false;
					s->ob = s->resume_ob != NULL ? s->resume_ob : &out->cur;
					s->opos = s->cur_resume;
					if (s->r_n > 0)
						break;
				}
				else
					s->ob = NULL;
				continue;
			}
			if ((ob->child_dirty != NULL && vexec_bit(ob->child_dirty, row)) ||
				vexec_bit(ob->key_dirty, row))
			{
				/* it waits for every row before it to be consumed */
				if (s->r_n > 0)
					break;
				if (ob->child_dirty != NULL && vexec_bit(ob->child_dirty, row))
				{
					TupleTableSlot *slot = vexec_resolve_row((VexecNode *) out->ps, row);

					vexec_bit_clear(ob->child_dirty, row);
					if (slot == NULL)
					{
						vexec_bit_clear(ob->rows, row);
						s->opos = row + 1;
						continue;
					}
					side_one_from_slot(s, out, slot);
					vexec_bit_set(out->one.key_dirty, 0);
					s->cur_resume = row + 1;
					s->resume_ob = ob;
					s->in_one = true;
					s->ob = &out->one;
					s->opos = 0;
					continue;
				}
				vexec_bit_clear(ob->key_dirty, row);
				side_load_row(out, ob, row);
				if (!row_keys(s, out, &ob->keys[row * s->nkeys], &ob->hashes[row], ob->keycxt))
					vexec_bit_set(ob->nullkey, row);
			}
			if (vexec_bit(ob->nullkey, row))
			{
				/* a NULL key meets no row: a left or anti join's, for its end */
				s->opos = row + 1;
				if (s->fill_outer)
					keep_null_row(s, out, batch_row_slot(out, ob, row));
				continue;
			}
			/* room for the row's own join rows: a null-extended one at least */
			if (s->r_n + 1 > limit || s->c_n + (s->fill_outer ? s->r_n + 1 : 0) > limit)
				break;
			s->opos = row + 1;
			s->outer_not_empty = true;
			s->inprog = row;
			/* V8c: the row's pairs from the device, else its bucket */
			s->inprog_k = dev_row(s, ob, row);
			if (s->inprog_k >= 0)
			{
				s->dev->taken = 0;
				s->dev->skip = 0;
				s->inprog_next = 1;
			}
			else if (s->member_bits)
			{
				int64		v = ob->keys[row].u.i;
				uint64		index = (uint64) ((v >> 6) - s->member_first);

				/* A key-only candidate needs no build-row payload. */
				s->inprog_next = index < (uint64) s->member_words &&
					(s->member_bits[index] & (UINT64CONST(1) << (v & 63)));
			}
			else if (ob->probe_dict)
				s->inprog_next = probe_dict_code(s, ob->probe_dict, row);
			else if (s->dense_width)
			{
				uint64 index = (uint64) ob->keys[row].u.i - (uint64) s->dense_min;

				s->inprog_next = 0;
				if (index < s->dense_width)
				{
					if (s->dense_rids)
					{
						s->range_at = s->heads[index];
						s->inprog_next = s->heads[index + 1] - s->range_at;
					}
					else
						s->inprog_next = s->heads[index];
				}
			}
			else
			{
				if (s->prefetch_probes)
					probe_ahead(s, ob, row);
				if (unlikely(s->node.profile != NULL))
					s->node.profile->hash_probes++;
				s->inprog_next = ob->probe_heads ? ob->probe_heads[row] : hash_head(s, ob->hashes[row]);
				if (s->dev != NULL && s->dev->pairs && ob >= s->dev->win &&
					ob < s->dev->win + s->dev->wn)
					s->dev->bucket_rows++;
			}
			if (s->r_n == 0)
				s->jr_ob = ob;	/* the round's rows are this batch's */
			s->r_row[s->r_n] = row;
			s->r_first[s->r_n] = s->c_n;
			s->r_count[s->r_n] = 0;
			s->r_complete[s->r_n] = false;
			s->r_n++;
		}

		if (s->dense_rids && s->inprog_next)
		{
			/* inprog_next counts remaining candidates across output batches. */
			int			take;
			uint8		status = s->nl1 == 0 ? HJ_C_MATCH : HJ_C_EVAL;

			if (stop_at_match && status == HJ_C_MATCH)
				s->inprog_next = 1;
			take = Min(s->inprog_next, (uint32) (limit - s->c_n));
			memcpy(&s->c_rid[s->c_n], &s->dense_rids[s->range_at], take * sizeof(uint32));
			memset(&s->c_status[s->c_n], status, take);
			for (int j = 0; j < take; j++)
				s->c_outer[s->c_n + j] = row;
			s->c_n += take;
			s->r_count[s->r_n - 1] += take;
			s->range_at += take;
			s->inprog_next -= take;
			if (s->inprog_next)
				break;
		}

		/* the row's bucket: the rows of its hash, compared as far as can be */
		okv = &ob->keys[row * s->nkeys];
		h = ob->hashes[row];
		while (s->inprog_next != 0)
		{
			uint32		rid;
			uint8		st;

			if (s->c_n + 1 + (s->fill_outer ? s->r_n : 0) > limit)
			{
				full = true;
				break;
			}
			if (s->inprog_k >= 0)
			{
				/* V8c: the device's pair, the row's keys' equal by it */
				if (!dev_peek(s, s->inprog_k, &rid))
				{
					if (!s->dev->pairs)
					{
						/* lost part way: the bucket, past the pairs taken */
						s->dev->skip = (int) s->dev->taken;
						s->inprog_k = -1;
						s->inprog_next = s->heads[h & s->mask];
						continue;
					}
					s->inprog_next = 0;
					break;
				}
				s->dev->pi++;
				s->dev->taken++;
				st = s->nl1 == 0 ? HJ_C_MATCH : HJ_C_EVAL;
			}
			else if (s->member_bits || s->dense_width || ob->probe_dict)
			{
				rid = s->inprog_next - 1;
				s->inprog_next = s->dense_duplicates ?
					s->chunks[rid >> HJ_CHUNK_SHIFT]->next[rid & (HJ_CHUNK_ROWS - 1)] : 0;
				st = s->nl1 == 0 ? HJ_C_MATCH : HJ_C_EVAL;
			}
			else
			{
				HjChunk    *ch;
				int			cr;

				rid = s->inprog_next - 1;
				ch = s->chunks[rid >> HJ_CHUNK_SHIFT];
				cr = rid & (HJ_CHUNK_ROWS - 1);
				s->inprog_next = ch->next[cr];
				if (ch->hashes[cr] != h)
				{
					if (unlikely(s->node.profile != NULL))
						s->node.profile->hash_collisions++;
					continue;
				}
				if (s->simple)
				{
					if (!keys_equal(s, okv, &ch->keys[cr * s->nkeys]))
					{
						if (unlikely(s->node.profile != NULL))
							s->node.profile->hash_collisions++;
						continue;
					}
					if (s->unequal_col[0])
					{
						int64 value;

						if (!unequal_value(ob, row, s->unequal_col[0], &value) ||
							(ch->minimum[cr] == value && ch->maximum[cr] == value))
							continue;
						st = HJ_C_MATCH;
					}
					else
						st = s->nl1 == 0 ? HJ_C_MATCH : HJ_C_EVAL;
				}
				else
					st = HJ_C_EVAL;
				if (s->dev != NULL && s->dev->skip > 0)
				{
					s->dev->skip--;
					continue;
				}
			}
			s->c_outer[s->c_n] = row;
			s->c_rid[s->c_n] = rid;
			s->c_status[s->c_n] = st;
			s->c_n++;
			s->r_count[s->r_n - 1]++;
			if (st == HJ_C_MATCH && stop_at_match)
				s->inprog_next = 0;
		}
		if (full)
			break;
		s->r_complete[s->r_n - 1] = true;
		s->inprog = -1;
	}

	Assert(s->r_n > 0);
	s->jr_src = s->key_only ? HJ_SRC_NONE : HJ_SRC_TABLE;
	first_level(s);
	assign(s);
	if (s->jr_n > 0)
		make_join_rows(s);
	return true;
}

/* A right join's table rows that met no row, null-extended. */
static bool
fill_inner_round(HjState *s)
{
	s->jr_n = 0;
	s->jr_ob = NULL;
	s->jr_src = HJ_SRC_TABLE;
	while (s->jr_n < vexec_batch_rows && s->fill_rid < s->nrows)
	{
		uint32		rid = (uint32) s->fill_rid++;
		HjChunk    *ch = s->chunks[rid >> HJ_CHUNK_SHIFT];

		if (!vexec_bit(ch->matched, rid & (HJ_CHUNK_ROWS - 1)))
			add_join_row(s, HJ_JR_INNER, -1, (int) rid + 1, 0);
	}
	if (s->jr_n == 0)
		return false;
	make_join_rows(s);
	return true;
}

/* A side's rows of a NULL key, kept for the end, null-extended. */
static bool
null_round(HjState *s, HjSide *side)
{
	VexecBatch *b = side->rowbatch;
	HjBatch    *hb = &side->cur;

	if (side->nullrows == NULL)
		return false;
	vexec_batch_reset(b);
	vexec_batch_begin_rows(b);
	while (b->nrows < b->room &&
		   tuplestore_gettupleslot(side->nullrows, true, false, side->nullslot))
	{
		slot_getallattrs(side->nullslot);
		vexec_batch_add_values(b, side->nullslot->tts_values, side->nullslot->tts_isnull);
	}
	if (b->nrows == 0)
		return false;
	if (!side->inner)
		vexec_batch_apply_config(b, &s->node.layout);
	hjbatch_begin(side, hb, b, b->nrows, true);
	s->jr_n = 0;
	for (int r = 0; r < b->nrows; r++)
	{
		if (side->inner)
			add_join_row(s, HJ_JR_INNER, -1, r + 1, 0);
		else
			add_join_row(s, HJ_JR_FILL, r, 0, 0);
	}
	if (side->inner)
	{
		s->jr_ob = NULL;
		s->jr_src = HJ_SRC_BATCH;
		s->jr_ib = hb;
	}
	else
	{
		s->jr_ob = hb;
		s->jr_src = HJ_SRC_NONE;
	}
	make_join_rows(s);
	return true;
}

/* The next partition of the grace join, its table made: false at the end. */
static bool
next_partition(HjState *s)
{
	for (;;)
	{
		HjPart	   *part;

		if (s->curpart && s->curpart->more)
		{
			part = s->curpart;
			spill_rewind(part->outer);
		}
		else
		{
			if (s->curpart)
			{
				part_close(s->curpart);
				pfree(s->curpart);
				s->curpart = NULL;
			}
			if (s->pending == NIL)
				return false;
			part = linitial(s->pending);
			s->pending = list_delete_first(s->pending);
			s->curpart = part;
		}

		/* a side with no rows: nothing to join, nothing to keep */
		if (part->inner == NULL && !s->fill_outer)
			continue;
		if (part->outer == NULL && !s->fill_inner)
			continue;
		if (!load_partition(s, part))
		{
			/* split: its parts are queued, it is gone */
			pfree(s->curpart);
			s->curpart = NULL;
			continue;
		}
		if (part->blocked && s->nrows == 0)
			continue;
		s->ob = NULL;
		s->opos = 0;
		s->in_one = false;
		s->inprog = -1;
		s->fill_rid = 0;
		return true;
	}
}

/*
 * A batch of the join ends -- its outer rows read, a right join's
 * unmatched inner rows given -- where PostgreSQL's ExecHashJoinNewBatch()
 * begins.  The port's tests interrupt a hash join there: Cloudberry's
 * exec_hashjoin_new_batch fault, at an injection point of the port's test
 * builds (pg19/docker/patches/test-workfile-points.patch).  Without one
 * attached it does nothing.
 */
static void
batch_ends(void)
{
	INJECTION_POINT("exec-hashjoin-new-batch", NULL);
}

/* What follows the outer side's rows, or a partition's. */
static HjPhase
after_probe(HjState *s)
{
	if (s->fill_inner)
		return HJ_FILL_INNER;
	batch_ends();
	if (s->spilled)
		return HJ_NEXT_PART;
	return s->fill_outer ? HJ_NULL_OUTER : HJ_DONE;
}

static HjPhase
after_fill(HjState *s)
{
	batch_ends();
	if (s->spilled)
		return HJ_NEXT_PART;
	return s->fill_inner ? HJ_NULL_INNER : HJ_DONE;
}

/*
 * The node's fetch: the next batch of join rows into node->in, the rows
 * still to be decided in node->child_redo.  False at the join's end.
 */
static bool
hj_fetch(VexecNode *node)
{
	HjState    *s = (HjState *) node;

	for (;;)
	{
		CHECK_FOR_INTERRUPTS();
		switch (s->phase)
		{
			case HJ_BUILD:
				if (!build_phase(s))
				{
					s->phase = HJ_DONE;
					return false;
				}
				if (s->spilled)
				{
					/* V8c: a grace join's partitions are the CPU's */
					if (s->dev != NULL && !s->dev->started)
					{
						s->dev->started = true;
						s->dev->lost = true;
						s->dev->why = "its table spilled to partitions";
					}
					spill_outer(s);
					s->phase = HJ_NEXT_PART;
				}
				else
				{
					/* V8c: the table's keys to the device, once it is built */
					if (s->dev != NULL && !s->dev->started)
						(void) dev_start(s);
					s->phase = HJ_PROBE;
				}
				continue;
			case HJ_PROBE:
				if (probe_round(s))
				{
					if (s->jr_n > 0)
						return true;
					continue;
				}
				s->phase = after_probe(s);
				s->fill_rid = 0;
				continue;
			case HJ_FILL_INNER:
				if (fill_inner_round(s))
					return true;
				s->phase = after_fill(s);
				continue;
			case HJ_NEXT_PART:
				if (next_partition(s))
				{
					s->phase = HJ_PROBE;
					continue;
				}
				s->phase = s->fill_outer ? HJ_NULL_OUTER :
					s->fill_inner ? HJ_NULL_INNER : HJ_DONE;
				continue;
			case HJ_NULL_OUTER:
				if (null_round(s, &s->side[0]))
					return true;
				if (s->side[0].nullrows != NULL)
				{
					/* PostgreSQL drops these once emitted (nodeHashjoin.c:719) */
					tuplestore_end(s->side[0].nullrows);
					s->side[0].nullrows = NULL;
				}
				s->phase = s->fill_inner ? HJ_NULL_INNER : HJ_DONE;
				continue;
			case HJ_NULL_INNER:
				if (null_round(s, &s->side[1]))
					return true;
				s->phase = HJ_DONE;
				continue;
			case HJ_DONE:
				return false;
		}
	}
}

/*
 * A join row still to be decided, reached by its consumer: the first level
 * by PostgreSQL's evaluator where it is a pair not yet known, in the order
 * the rows before it left -- a semi, anti or inner-unique join's outer row
 * that has matched takes no more pairs, and a null-extended row comes out
 * only where no pair of its row matched.  The join row, in the scan slot,
 * or NULL.
 */
static TupleTableSlot *
hj_resolve(VexecNode *node, int row)
{
	HjState    *s = (HjState *) node;
	HjBatch    *ob = s->jr_ob;
	int			oi = s->jr_outer[row];
	ExprContext *econtext = node->css.ss.ps.ps_ExprContext;

	vexec_node_load_input(node, row);
	switch (s->jr_kind[row])
	{
		case HJ_JR_PAIR:
			if ((s->single_match || s->jointype == JOIN_ANTI) && ob->matched[oi])
				return NULL;
			if (!(s->jr_flags[row] & HJ_JR_KNOWN))
			{
				econtext->ecxt_scantuple = node->input_slot;
				if ((!s->simple && !ExecQual(s->hashclauses_state, econtext)) ||
					!ExecQual(s->joinqual_state, econtext))
				{
					s->join_filtered++;
					return NULL;
				}
			}
			ob->matched[oi] = 1;
			if (s->fill_inner)
				mark_matched(s, (uint32) (s->jr_inner[row] - 1));
			if (s->jointype == JOIN_ANTI)
				return NULL;
			return node->input_slot;
		case HJ_JR_FILL:
			return ob->matched[oi] ? NULL : node->input_slot;
		default:
			return node->input_slot;
	}
}

static uint32
slot_text_lookup(HjState *s, Datum datum)
{
	struct varlena *value = (struct varlena *) DatumGetPointer(datum);
	HjKeyVal	key;
	uint32		hash;
	uint32		link;

	if (VARATT_IS_EXTERNAL(value) || VARATT_IS_COMPRESSED(value))
		value = pg_detoast_datum_packed(value);
	key.u.p = VARDATA_ANY(value);
	key.len = VARSIZE_ANY_EXHDR(value);
	hash = murmurhash32(vexec_hash_bytes(key.u.p, key.len));
	if (unlikely(s->node.profile != NULL))
		s->node.profile->hash_probes++;
	link = hash_head(s, hash);
	while (link)
	{
		HjChunk    *chunk = s->chunks[(link - 1) >> HJ_CHUNK_SHIFT];
		int			row = (link - 1) & (HJ_CHUNK_ROWS - 1);

		if (chunk->hashes[row] == hash && key_equal(&s->keys[0], &key, &chunk->keys[row]))
			break;
		if (unlikely(s->node.profile != NULL))
			s->node.profile->hash_collisions++;
		link = chunk->next[row];
	}
	if ((Pointer) value != DatumGetPointer(datum))
		pfree(value);
	return link;
}

/* Confirm uniqueness with a bounded walk back from each bucket head. */
static bool
slot_text_unique(HjState *s)
{
	int64		budget = 8 * s->nrows;

	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *chunk = s->chunks[c];

		for (int r = 0; r < chunk->nrows; r++)
		{
			uint32		rid1 = (((uint32) c << HJ_CHUNK_SHIFT) | (uint32) r) + 1;
			uint32		hash = chunk->hashes[r];
			uint32		link = hash_head(s, hash);

			while (link != rid1)
			{
				HjChunk    *other = s->chunks[(link - 1) >> HJ_CHUNK_SHIFT];
				int			row = (link - 1) & (HJ_CHUNK_ROWS - 1);

				if (--budget < 0 ||
					(other->hashes[row] == hash &&
					 key_equal(&s->keys[0], &chunk->keys[r], &other->keys[row])))
					return false;
				link = other->next[row];
			}
		}
		CHECK_FOR_INTERRUPTS();
	}
	return true;
}

/*
 * For a row consumer of a unique build, project straight from the
 * probe slot and the cached build payload. Build row zero supplies the
 * NULL-extended payload of an unmatched left join row.
 */
static TupleTableSlot *
slot_probe_next(HjState *s)
{
	PlanState  *outer = s->side[0].ps;
	TupleTableSlot *result = s->node.css.ss.ps.ps_ResultTupleSlot;
	int			nouter = s->plan.nouter;
	int			ninner = s->plan.ninner;
	int			ntargets = s->node.ntargets;
	bool		text_key = s->keys[0].kind == HJ_KEY_BYTES;

	for (;;)
	{
		TupleTableSlot *slot = ExecProcNode(outer);
		bool		isnull;
		Datum		key;
		uint64		index;
		uint32		link = 0;
		const Datum *values;
		const bool *nulls;

		CHECK_FOR_INTERRUPTS();
		if (TupIsNull(slot))
		{
			s->node.finished = true;
			return ExecClearTuple(result);
		}
		key = slot_getattr(slot, s->slot_key, &isnull);
		if (!isnull && text_key)
			link = slot_text_lookup(s, key);
		else if (!isnull)
		{
			index = (uint64) DatumGetInt32(key) - (uint64) s->dense_min;
			if (index < s->dense_width)
				link = s->heads[index];
		}
		if (!link && !s->fill_outer)
			continue;

		slot_getsomeattrs(slot, nouter);
		values = s->slot_values + (Size) link * ninner;
		nulls = s->slot_nulls + (Size) link * ninner;
		ExecClearTuple(result);
		for (int i = 0; i < ntargets; i++)
		{
			int col = s->slot_targets[i];

			if (col < nouter)
			{
				result->tts_values[i] = slot->tts_values[col];
				result->tts_isnull[i] = slot->tts_isnull[col];
			}
			else
			{
				result->tts_values[i] = values[col - nouter];
				result->tts_isnull[i] = nulls[col - nouter];
			}
		}
		return ExecStoreVirtualTuple(result);
	}
}

static bool
slot_probe_build(HjState *s)
{
	int			ninner = s->plan.ninner;
	Size		count;

	/* Validate the small build before consuming any probe rows. */
	if (!build(s, true))
		return false;
	if (s->nrows == 0 && !s->fill_outer)
	{
		s->phase = HJ_DONE;
		return true;
	}
	if (s->keys[0].kind == HJ_KEY_BYTES ? !slot_text_unique(s) :
		(!s->dense_width || s->dense_duplicates || s->dense_rids))
		return false;
	if (((uint64) s->nrows + 1) * ninner > MaxAllocSize / sizeof(Datum))
		return false;
	count = ((Size) s->nrows + 1) * ninner;
	if (table_memory(s) + count * (sizeof(Datum) + sizeof(bool)) > s->memlimit)
		return false;
	s->slot_values = MemoryContextAllocZero(s->tablecxt, Max(count, 1) * sizeof(Datum));
	s->slot_nulls = MemoryContextAlloc(s->tablecxt, Max(count, 1) * sizeof(bool));
	memset(s->slot_nulls, true, ninner * sizeof(bool));
	for (int c = 0; c < s->nchunks; c++)
	{
		HjChunk    *chunk = s->chunks[c];

		for (int r = 0; r < chunk->nrows; r++)
		{
			Size first = (((Size) c << HJ_CHUNK_SHIFT) + r + 1) * ninner;

			for (int i = 0; i < ninner; i++)
				s->slot_values[first + i] =
					vexec_vec_datum(chunk->batch, &chunk->batch->cols[i], r,
									&s->slot_nulls[first + i]);
		}
		CHECK_FOR_INTERRUPTS();
	}
	(void) table_memory(s);
	s->slot_probe_active = true;
	s->phase = HJ_PROBE;
	return true;
}

static TupleTableSlot *
slot_native_exec(PlanState *ps)
{
	HjState    *s = (HjState *) ps;

	return ExecProcNode(s->slot_fallback);
}

static void
slot_start_fallback(HjState *s)
{
	CustomScanState *css = &s->node.css;
	CustomScan *plan = castNode(CustomScan, css->ss.ps.plan);
	MemoryContext old = MemoryContextSwitchTo(s->node.mcxt);

	/* The native plan owns fresh scans under the same snapshot. */
	table_reset(s);
	s->built = false;
	s->slot_fallback = ExecInitNode(linitial(plan->custom_plans), css->ss.ps.state,
								   s->slot_eflags);
	css->custom_ps = list_make1(s->slot_fallback);
	ExecSetExecProcNode(&css->ss.ps, slot_native_exec);
	MemoryContextSwitchTo(old);
}

static TupleTableSlot *
hj_exec(CustomScanState *css)
{
	HjState    *s = (HjState *) css;

	if (s->plan.slot_probe && !s->node.finished)
	{
		s->node.ran = true;
		if (s->phase == HJ_BUILD && (!s->slot_key || !slot_probe_build(s)))
		{
			slot_start_fallback(s);
			return slot_native_exec(&css->ss.ps);
		}
		if (s->slot_probe_active)
			return slot_probe_next(s);
	}
	return vexec_node_exec(&s->node);
}

/* ---------------------------------------------------------------------
 * Begin, rescan, end
 * ---------------------------------------------------------------------
 */

/* Programs over some scan tuple columns, which a helper node's batch holds. */
static void
compile_over(HjState *s, VexecNode *helper, List *exprs, bool is_qual, VexecTop *tops)
{
	VexecCompileContext cc;
	int			base = -FirstLowInvalidHeapAttributeNumber;
	int			i;
	ListCell   *lc;

	memset(&cc, 0, sizeof(cc));
	cc.parent = &s->node.css.ss.ps;
	cc.input_varno = INDEX_VAR;
	cc.attno_base = base;
	cc.attno_max = s->nscan;
	cc.mcxt = s->node.mcxt;
	cc.attno_col = palloc(sizeof(int) * (base + s->nscan + 1));
	for (i = 0; i < base + s->nscan + 1; i++)
		cc.attno_col[i] = -1;
	for (i = 0; i < helper->ninput; i++)
		cc.attno_col[helper->input_attnos[i] + base] = i;
	i = 0;
	foreach(lc, exprs)
		vexec_compile_top(&cc, lfirst(lc), is_qual, &tops[i++]);
	helper->nkernels += cc.nkernels;
	helper->nfallbacks += cc.nfallbacks;
	helper->nhashed += cc.nhashed;
	helper->declared = list_concat(helper->declared, cc.declared);
}

/* A node of the helper kind: a batch's columns, and a slot of the scan tuple. */
static VexecNode *
helper_node(HjState *s, EState *estate, int ncols, const AttrNumber *attnos)
{
	VexecNode  *h = MemoryContextAllocZero(s->node.mcxt, sizeof(VexecNode));

	h->kind = VEXEC_NODE_HASHJOIN;
	h->mcxt = s->node.mcxt;
	h->layout = s->node.layout;
	h->work = vexec_batch_create(s->node.mcxt, 0, NULL);
	h->input_varno = INDEX_VAR;
	h->ninput = ncols;
	h->input_attnos = palloc(sizeof(AttrNumber) * Max(ncols, 1));
	memcpy(h->input_attnos, attnos, sizeof(AttrNumber) * ncols);
	h->input_slot = ExecInitExtraTupleSlot(estate, s->scandesc, &TTSOpsVirtual);
	h->loaded_row = -1;
	h->eager_econtext = CreateExprContext(estate);
	h->eager_econtext->ecxt_scantuple = h->input_slot;
	return h;
}

/* The PARAM_EXEC ids an expression reads. */
static bool
param_ids_walker(Node *node, Bitmapset **ids)
{
	if (node == NULL)
		return false;
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXEC)
		*ids = bms_add_member(*ids, ((Param *) node)->paramid);
	return expression_tree_walker(node, param_ids_walker, ids);
}

/* The attnos of the scan tuple an expression reads. */
static bool
index_attnos_walker(Node *node, Bitmapset **attnos)
{
	if (node == NULL)
		return false;
	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;

		if (var->varno == INDEX_VAR && var->varattno > 0)
			*attnos = bms_add_member(*attnos, var->varattno);
		return false;
	}
	return expression_tree_walker(node, index_attnos_walker, attnos);
}

/* Establish the handoff only on a direct, private, batch-consuming edge.
 * The parent needs its hash keys immediately. A column used by a computed
 * child target or qual must also be available to the child's evaluator. */
static void
defer_probe_payload(HjState *parent, List *keys)
{
	PlanState  *probe = parent->side[0].ps;
	HjState    *child;
	Bitmapset  *key_cols = NULL, *needed = NULL, *payload = NULL;
	ListCell   *lc;

	if (!parent->side[0].batches || parent->jointype != JOIN_INNER || parent->dev ||
		!parent->simple || parent->nl1 || parent->node.css.ss.ps.plan->parallel_aware ||
		!IsA(probe, CustomScanState) || ((CustomScanState *) probe)->methods != &hj_exec_methods ||
		probe->plan->parallel_aware)
		return;
	child = (HjState *) probe;
	if (child->jointype != JOIN_INNER || child->dev)
		return;
	(void) index_attnos_walker((Node *) keys, &key_cols);
	(void) index_attnos_walker((Node *) probe->plan->qual, &needed);
	foreach(lc, probe->plan->targetlist)
	{
		TargetEntry *t = lfirst(lc);
		Var *v = (Var *) t->expr;

		if (!IsA(v, Var) || bms_is_member(t->resno, key_cols))
			(void) index_attnos_walker((Node *) t->expr, &needed);
		else if (v->varno == INDEX_VAR && v->varattno > 0 && v->varattno <= child->plan.nouter)
			payload = bms_add_member(payload, v->varattno);
	}
	child->defer_outer = bms_difference(payload, needed);
}

static void
side_init(HjState *s, HjSide *side, PlanState *ps, int sidx, int first_attno, int ncols,
		  List *keyexprs, EState *estate)
{
	MemoryContext mcxt = s->node.mcxt;
	AttrNumber *attnos = palloc(sizeof(AttrNumber) * Max(ncols, 1));
	int			i;

	side->ps = ps;
	side->sidx = sidx;
	side->inner = sidx == 1;
	side->first_attno = first_attno;
	side->ncols = ncols;
	side->desc = ExecGetResultType(ps);
	if (side->desc->natts != ncols)
		elog(ERROR, "vexec: a VecHashJoin's %s side gives %d columns, its scan tuple %d",
			 side->inner ? "inner" : "outer", side->desc->natts, ncols);
	side->types = palloc(sizeof(VexecType *) * Max(ncols, 1));
	for (i = 0; i < ncols; i++)
	{
		Form_pg_attribute att = TupleDescAttr(side->desc, i);

		side->types[i] = vexec_type_make(att->atttypid, att->atttypmod, att->attcollation);
		attnos[i] = first_attno + i;
	}
	side->batches = vexec_is_vector_state(ps) && vexec_node_batchable((VexecNode *) ps);
	side->read_ahead = side->inner || side->batches || vexec_state_read_ahead_safe(ps);
	side->rowbatch = vexec_batch_create(mcxt, ncols, side->types);
	side->onebatch = vexec_batch_create(mcxt, ncols, side->types);

	/* the keys' programs, over the side's columns as the scan tuple's */
	side->eval = helper_node(s, estate, ncols, attnos);
	side->keys = palloc0(sizeof(VexecTop) * Max(s->nkeys, 1));
	compile_over(s, side->eval, keyexprs, false, side->keys);
	for (i = 0; i < s->nkeys; i++)
		if (side->keys[i].eager == NULL)
			side->any_lazy_key = true;
	hjbatch_init(s, &side->cur);
	hjbatch_init(s, &side->one);

	/*
	 * A plain int4 key is already present in the payload. Recover it from
	 * there on variable records and when it is the entire fixed payload.
	 * NULL keys never reach these files. Exclude semi/anti builds, which
	 * can spill a normalized key with an all-NULL placeholder row.
	 */
	side->spill_hash_col = ncols + s->nkeys;
	if (s->simple && s->nkeys == 1 && s->keys[0].type[sidx] == INT4OID &&
		s->keys[0].kind == HJ_KEY_INT && IsA(linitial(keyexprs), Var) &&
		(s->jointype == JOIN_INNER || s->jointype == JOIN_LEFT || s->jointype == JOIN_RIGHT))
	{
		Var		   *key = linitial_node(Var, keyexprs);
		int			col = key->varattno - first_attno + 1;

		if (key->varno == INDEX_VAR && col > 0 && col <= ncols)
			for (i = 0; i < ncols; i++)
				if (ncols == 1 || !TupleDescAttr(side->desc, i)->attbyval)
				{
					side->spill_key_col = col;
					side->spill_hash_col = ncols;
					break;
				}
	}
	side->spilldesc = CreateTemplateTupleDesc(side->spill_hash_col + 1);
	for (i = 0; i < ncols; i++)
		TupleDescCopyEntry(side->spilldesc, i + 1, side->desc, i + 1);
	for (i = 0; i < side->spill_hash_col - ncols; i++)
	{
		HjKey	   *k = &s->keys[i];
		Oid			typid = k->kind == HJ_KEY_INT || k->kind == HJ_KEY_BITS ? INT8OID :
			k->kind == HJ_KEY_BYTES ? BYTEAOID : k->type[sidx];

		TupleDescInitEntry(side->spilldesc, ncols + i + 1, NULL, typid, -1, 0);
	}
	TupleDescInitEntry(side->spilldesc, side->spill_hash_col + 1, NULL, INT4OID, -1, 0);
	TupleDescFinalize(side->spilldesc);
	/* Serialize native-width fields when every attribute is by value and the fixed
	 * record fits both the fully populated tuple and its smallest possible
	 * NULL-bearing form. Normalized keys and the hash are always present. */
	{
		int natts = side->spilldesc->natts;
		Size tuple_size = MAXALIGN(SizeofMinimalTupleHeader);
		Size null_size = MAXALIGN(SizeofMinimalTupleHeader + (ncols ? BITMAPLEN(natts) : 0));
		Size fixed_size = sizeof(bool) * natts;
		bool byval = true;

		for (i = 0; i < natts; i++)
		{
			Form_pg_attribute att = TupleDescAttr(side->spilldesc, i);

			if (!att->attbyval)
			{
				byval = false;
				break;
			}
			tuple_size = TYPEALIGN(TupleDescCompactAttr(side->spilldesc, i)->attalignby,
							   tuple_size) + att->attlen;
			if (i >= ncols)
				null_size = TYPEALIGN(TupleDescCompactAttr(side->spilldesc, i)->attalignby,
								  null_size) + att->attlen;
			fixed_size += att->attlen;
		}
		if (byval && fixed_size <= Min(tuple_size, null_size))
		{
			side->fixed_spill_size = fixed_size;
			side->spill_record = palloc(fixed_size);
		}
	}
	side->spillslot = ExecInitExtraTupleSlot(estate, side->spilldesc, &TTSOpsVirtual);
	side->readslot = ExecInitExtraTupleSlot(estate, side->spilldesc,
										 side->fixed_spill_size ? &TTSOpsVirtual : &TTSOpsMinimalTuple);
	side->rowslot = ExecInitExtraTupleSlot(estate, side->desc, &TTSOpsVirtual);
	side->nullslot = ExecInitExtraTupleSlot(estate, side->desc, &TTSOpsMinimalTuple);
}

/*
 * Whether each hash clause is its keys' equality, "outer key op inner key"
 * with the key's own operator, so that comparing the keys decides it.
 */
static bool
clauses_are_keys(HjState *s, List *okeys, List *ikeys)
{
	int			k = 0;
	ListCell   *lc;

	if (list_length(s->hashclauses) != s->nkeys)
		return false;
	foreach(lc, s->hashclauses)
	{
		OpExpr	   *op = (OpExpr *) lfirst(lc);

		if (!IsA(op, OpExpr) || list_length(op->args) != 2 ||
			op->opno != s->keys[k].hashop || !s->keys[k].eq_pure ||
			!equal(linitial(op->args), list_nth(okeys, k)) ||
			!equal(lsecond(op->args), list_nth(ikeys, k)))
			return false;
		k++;
	}
	return true;
}

/* A key-only match can supply only outer columns to post-join expressions. */
static bool
reads_inner_column(Node *expr, int *nouter)
{
	if (expr == NULL)
		return false;
	if (IsA(expr, Var))
	{
		Var *v = (Var *) expr;

		return v->varno != INDEX_VAR || v->varattno <= 0 || v->varattno > *nouter;
	}
	return expression_tree_walker(expr, reads_inner_column, nouter);
}

/* Identify a strict built-in integer inequality between the two inputs.
 * NULL residuals have no witness on either side. */
static bool
integer_inequality(HjState *s, AttrNumber *cols)
{
	OpExpr *op;
	Var *a, *b;

	if (list_length(s->joinqual) != 1 || !IsA(linitial(s->joinqual), OpExpr))
		return false;
	op = linitial_node(OpExpr, s->joinqual);
	switch (get_opcode(op->opno))
	{
		case F_INT2NE: case F_INT4NE: case F_INT8NE:
		case F_INT24NE: case F_INT42NE: case F_INT28NE:
		case F_INT82NE: case F_INT48NE: case F_INT84NE:
			break;
		default:
			return false;
	}
	if (list_length(op->args) != 2 || !IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Var))
		return false;
	a = linitial_node(Var, op->args);
	b = lsecond_node(Var, op->args);
	if (a->varattno > b->varattno)
	{
		Var *tmp = a;
		a = b;
		b = tmp;
	}
	if (a->varno != INDEX_VAR || b->varno != INDEX_VAR || a->varattno <= 0 ||
		a->varattno > s->plan.nouter || b->varattno <= s->plan.nouter ||
		b->varattno > s->nscan || !get_typbyval(b->vartype))
		return false;
	cols[0] = a->varattno;
	cols[1] = b->varattno - s->plan.nouter;
	return true;
}

static void
setup_direct_probe(HjState *s, List *okeys)
{
	Var		   *key;

	if (s->jointype != JOIN_INNER || s->single_match ||
		s->side[0].read_ahead || !s->simple || s->nkeys != 1 ||
		s->keys[0].kind != HJ_KEY_INT || !IsA(linitial(okeys), Var) ||
		!integer_inequality(s, s->direct_probe_qual))
		return;
	key = linitial_node(Var, okeys);
	if (key->varno != INDEX_VAR || key->varattno <= 0 || key->varattno > s->plan.nouter)
		return;
	/* The payload is priced against L2. The build also owns its column
	 * buffers, normalized keys and lookup directory.  A zero L2 size
	 * means unknown, so keep the existing hash memory budget. */
	if (vexec_l2_cache_bytes > 0)
		s->memlimit = 4 * Min(s->memlimit / 4, vexec_l2_cache_bytes);
	if (s->memlimit == 0)
		return;
	/* Discarding before conversion is valid for built-in integer columns. */
	for (int i = 0; i < s->side[0].ncols; i++)
	{
		Oid type = TupleDescAttr(s->side[0].desc, i)->atttypid;

		if (type != INT2OID && type != INT4OID && type != INT8OID)
			return;
	}
	s->direct_probe_key = key->varattno;
}

static void
setup_slot_probe(HjState *s, List *okeys)
{
	VexecNode  *node = &s->node;
	Plan	   *plan = node->css.ss.ps.plan;
	Var		   *key;
	ListCell   *lc;
	int			i = 0;

	if (!s->plan.slot_probe)
		return;
	node->row_input = true;
	if (!s->simple || s->nkeys != 1 || s->nl1 != 0 || s->dev || plan->qual ||
		(s->keys[0].type[0] != INT4OID && s->keys[0].kind != HJ_KEY_BYTES) ||
		!IsA(linitial(okeys), Var) ||
		s->side[0].ps->initPlan || s->side[1].ps->initPlan ||
		!s->side[0].read_ahead || !vexec_state_read_ahead_safe(s->side[1].ps))
		return;
	key = linitial_node(Var, okeys);
	if (key->varno != INDEX_VAR || key->varattno <= 0 || key->varattno > s->plan.nouter)
		return;
	s->slot_targets = palloc_array(AttrNumber, Max(node->ntargets, 1));
	foreach(lc, plan->targetlist)
	{
		Expr	   *expr = lfirst_node(TargetEntry, lc)->expr;
		Var		   *var;

		if (!IsA(expr, Var))
			return;
		var = (Var *) expr;
		if (var->varno != INDEX_VAR || var->varattno <= 0 || var->varattno > s->nscan)
			return;
		s->slot_targets[i++] = var->varattno - 1;
	}
	s->slot_key = key->varattno;
}

static void
hj_begin(CustomScanState *css, EState *estate, int eflags)
{
	HjState    *s = (HjState *) css;
	VexecNode  *node = &s->node;
	CustomScan *cscan = (CustomScan *) css->ss.ps.plan;
	List	   *okeys;
	List	   *ikeys;
	List	   *l1exprs;
	Bitmapset  *l1attnos = NULL;
	AttrNumber *attnos;
	int			i;
	int			x;

	vexec_node_begin(node, estate);
	node->fetch = hj_fetch;
	node->resolve_input = hj_resolve;
	vexec_join_plan_decode(cscan, &s->plan);
	s->jointype = s->plan.jointype;
	switch (s->jointype)
	{
		case JOIN_INNER:
			node->label = "Vec Hash Join";
			break;
		case JOIN_LEFT:
			node->label = "Vec Hash Left Join";
			break;
		case JOIN_SEMI:
			node->label = "Vec Hash Semi Join";
			break;
		case JOIN_ANTI:
			node->label = "Vec Hash Anti Join";
			break;
		case JOIN_RIGHT:
			node->label = "Vec Hash Right Join";
			break;
		default:
			elog(ERROR, "vexec: a VecHashJoin of join type %d", (int) s->jointype);
	}
	s->fill_outer = s->jointype == JOIN_LEFT || s->jointype == JOIN_ANTI;
	s->fill_inner = s->jointype == JOIN_RIGHT;
	s->single_match = s->plan.inner_unique || s->jointype == JOIN_SEMI;
	/* a shared table counts no inner row's matches (plan/orca.c) */
	if (cscan->scan.plan.parallel_aware && s->fill_inner)
		elog(ERROR, "vexec: a parallel-aware VecHashJoin of a right join");

	/* the children: neither runs backward or marks (nodeHashjoin.c) */
	eflags &= ~(EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK);
	s->slot_eflags = eflags;
	outerPlanState(css) = ExecInitNode(outerPlan(cscan), estate, eflags);
	innerPlanState(css) = ExecInitNode(innerPlan(cscan), estate, eflags);

	/* the scan tuple: a join row */
	s->scandesc = css->ss.ss_ScanTupleSlot->tts_tupleDescriptor;
	s->nscan = s->scandesc->natts;
	if (s->nscan != s->plan.nouter + s->plan.ninner)
		elog(ERROR, "vexec: a VecHashJoin's scan tuple of %d columns, its sides' %d and %d",
			 s->nscan, s->plan.nouter, s->plan.ninner);
	s->scantypes = palloc(sizeof(VexecType *) * Max(s->nscan, 1));
	node->input_attnos = palloc(sizeof(AttrNumber) * Max(s->nscan, 1));
	for (i = 0; i < s->nscan; i++)
	{
		Form_pg_attribute att = TupleDescAttr(s->scandesc, i);

		s->scantypes[i] = vexec_type_make(att->atttypid, att->atttypmod, att->attcollation);
		node->input_attnos[i] = i + 1;
	}
	node->input_varno = INDEX_VAR;
	node->ninput = s->nscan;
	node->input_slot = css->ss.ss_ScanTupleSlot;
	node->in = vexec_batch_create(node->mcxt, s->nscan, s->scantypes);
	vexec_node_compile(node, cscan->scan.plan.qual, cscan->scan.plan.targetlist);

	/* the hash clauses, the join quals, the keys */
	if (list_length(cscan->custom_exprs) != 4)
		elog(ERROR, "vexec: a VecHashJoin of %d custom expressions", list_length(cscan->custom_exprs));
	s->hashclauses = list_nth(cscan->custom_exprs, VEXEC_JOIN_HASHCLAUSES);
	s->joinqual = list_nth(cscan->custom_exprs, VEXEC_JOIN_JOINQUAL);
	okeys = list_nth(cscan->custom_exprs, VEXEC_JOIN_OUTERKEYS);
	ikeys = list_nth(cscan->custom_exprs, VEXEC_JOIN_INNERKEYS);
	s->nkeys = list_length(okeys);
	if (s->nkeys == 0 || list_length(ikeys) != s->nkeys ||
		list_length(s->plan.hashoperators) != s->nkeys ||
		list_length(s->plan.hashcollations) != s->nkeys)
		elog(ERROR, "vexec: a VecHashJoin of %d outer keys, %d inner keys, %d operators",
			 s->nkeys, list_length(ikeys), list_length(s->plan.hashoperators));
	s->keys = palloc0(sizeof(HjKey) * s->nkeys);
	for (i = 0; i < s->nkeys; i++)
	{
		HjKey	   *k = &s->keys[i];
		Oid			eqfn;

		k->hashop = list_nth_oid(s->plan.hashoperators, i);
		k->collation = list_nth_oid(s->plan.hashcollations, i);
		k->type[0] = exprType(list_nth(okeys, i));
		k->type[1] = exprType(list_nth(ikeys, i));
		get_typlenbyval(k->type[0], &k->typlen[0], &k->typbyval[0]);
		get_typlenbyval(k->type[1], &k->typlen[1], &k->typbyval[1]);
		if (!op_strict(k->hashop))
			elog(ERROR, "vexec: a VecHashJoin on hash operator %u, which is not strict", k->hashop);
		k->kind = key_kind(k);
		eqfn = get_opcode(k->hashop);
		k->eq_pure = k->kind != HJ_KEY_FMGR ||
			(func_volatile(eqfn) != PROVOLATILE_VOLATILE && get_func_leakproof(eqfn));
		if (k->kind == HJ_KEY_FMGR)
		{
			Oid			lhash;
			Oid			rhash;

			if (!get_op_hash_functions(k->hashop, &lhash, &rhash))
				elog(ERROR, "vexec: no hash functions for hash operator %u", k->hashop);
			fmgr_info(lhash, &k->hash[0]);
			fmgr_info(rhash, &k->hash[1]);
			fmgr_info(eqfn, &k->eq);
		}
	}
	s->simple = clauses_are_keys(s, okeys, ikeys);
	(void) param_ids_walker((Node *) ikeys, &s->inner_key_params);
	s->hashclauses_state = ExecInitQual(s->hashclauses, &css->ss.ps);
	s->joinqual_state = ExecInitQual(s->joinqual, &css->ss.ps);

	/* the sides */
	side_init(s, &s->side[0], outerPlanState(css), 0, 1, s->plan.nouter, okeys, estate);
	side_init(s, &s->side[1], innerPlanState(css), 1, s->plan.nouter + 1, s->plan.ninner,
			  ikeys, estate);
	join_filter_setup(s, okeys, ikeys);

	/* the first level: the hash clauses the keys do not decide, the join quals */
	l1exprs = list_concat(s->simple ? NIL : list_copy(s->hashclauses), list_copy(s->joinqual));
	s->nl1 = list_length(l1exprs);
	(void) index_attnos_walker((Node *) l1exprs, &l1attnos);
	attnos = palloc(sizeof(AttrNumber) * Max(bms_num_members(l1attnos), 1));
	i = 0;
	x = -1;
	while ((x = bms_next_member(l1attnos, x)) >= 0)
		attnos[i++] = x;
	s->match = helper_node(s, estate, i, attnos);
	s->l1 = palloc0(sizeof(VexecTop) * Max(s->nl1, 1));
	compile_over(s, s->match, l1exprs, true, s->l1);
	s->l1_first_lazy = s->nl1;
	for (i = 0; i < s->nl1; i++)
		if (s->l1[i].eager == NULL)
		{
			s->l1_first_lazy = i;
			break;
		}
	/* EXPLAIN's steps: the keys' and the join quals' programs too */
	node->nkernels += s->match->nkernels + s->side[0].eval->nkernels + s->side[1].eval->nkernels;
	node->nfallbacks += s->match->nfallbacks + s->side[0].eval->nfallbacks +
		s->side[1].eval->nfallbacks;
	node->declared = list_concat(list_concat(list_concat(node->declared, s->match->declared),
											 s->side[0].eval->declared),
								 s->side[1].eval->declared);
	{
		VexecType **types = palloc(sizeof(VexecType *) * Max(s->match->ninput, 1));

		for (i = 0; i < s->match->ninput; i++)
			types[i] = s->scantypes[s->match->input_attnos[i] - 1];
		s->candbatch = vexec_batch_create(node->mcxt, s->match->ninput, types);
	}

	/* the table, its columns in the PostgreSQL format, numerics as set */
	s->tablecxt = AllocSetContextCreate(node->mcxt, "VecHashJoin table", ALLOCSET_DEFAULT_SIZES);
	s->readcxt = AllocSetContextCreate(node->mcxt, "VecHashJoin files", ALLOCSET_DEFAULT_SIZES);
	s->memlimit = get_hash_memory_limit();
	if (!cscan->scan.plan.parallel_aware)
		s->memlimit = vexec_spill_limit(s->memlimit);
	s->store_shape = palloc(sizeof(VexecShape) * Max(s->plan.ninner, 1));
	s->store_uniform = palloc(sizeof(bool) * Max(s->plan.ninner, 1));
	for (i = 0; i < s->plan.ninner; i++)
	{
		VexecLayoutConfig cfg = {VEXEC_FORMAT_POSTGRES, VEXEC_VARLENA_DATUM, VEXEC_BOOL_BYTE,
		VEXEC_TEMPORAL_POSTGRES, node->layout.numeric};

		vexec_type_shape(s->side[1].types[i], &cfg, &s->store_shape[i]);
		s->store_uniform[i] = true;
	}
	if (cscan->scan.plan.parallel_aware)
		shared_layout(s);

	/* a round's arrays */
	s->c_outer = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	s->c_rid = palloc(sizeof(uint32) * VEXEC_BATCH_ROWS);
	s->c_status = palloc(sizeof(uint8) * VEXEC_BATCH_ROWS);
	s->c_idx = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	s->r_row = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	s->r_first = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	s->r_count = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	s->r_complete = palloc(sizeof(bool) * VEXEC_BATCH_ROWS);
	s->jr_outer = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	s->jr_inner = palloc(sizeof(int) * VEXEC_BATCH_ROWS);
	s->jr_kind = palloc(sizeof(uint8) * VEXEC_BATCH_ROWS);
	s->jr_flags = palloc(sizeof(uint8) * VEXEC_BATCH_ROWS);
	s->jr_tmp = palloc(sizeof(int) * VEXEC_BATCH_ROWS);

	s->phase = HJ_BUILD;
	s->inprog = -1;
	s->inprog_k = -1;

	/* V8c: the device strategy, where the node may take it */
	dev_setup(s);
	defer_probe_payload(s, okeys);
	s->cache_dict_probes = s->jointype == JOIN_INNER && s->plan.inner_unique &&
		!cscan->scan.plan.parallel_aware && s->dev == NULL && s->simple &&
		s->nl1 == 0 && s->nkeys == 1 && s->keys[0].kind == HJ_KEY_BYTES;
	s->key_only = (s->jointype == JOIN_SEMI || s->jointype == JOIN_ANTI) &&
		!cscan->scan.plan.parallel_aware && s->dev == NULL && s->simple &&
		s->nkeys == 1 && s->keys[0].kind == HJ_KEY_INT &&
		!reads_inner_column((Node *) cscan->scan.plan.targetlist, &s->plan.nouter) &&
		!reads_inner_column((Node *) cscan->scan.plan.qual, &s->plan.nouter) &&
		(s->nl1 == 0 || integer_inequality(s, s->unequal_col));
	setup_direct_probe(s, okeys);
	setup_slot_probe(s, okeys);
}

static void
hj_rescan(CustomScanState *css)
{
	HjState    *s = (HjState *) css;
	PlanState  *outer = outerPlanState(css);
	PlanState  *inner = innerPlanState(css);

	if (s->slot_fallback)
	{
		if (css->ss.ps.chgParam)
			UpdateChangedParamSet(s->slot_fallback, css->ss.ps.chgParam);
		if (!s->slot_fallback->chgParam)
			ExecReScan(s->slot_fallback);
		vexec_node_rescan(&s->node);
		return;
	}

	/*
	 * The table again where it is all in memory and neither the inner side's
	 * parameters nor its keys' changed, its rows' matches forgotten
	 * (ExecReScanHashJoin, whose Hash node's chgParam holds both); else made
	 * again -- and a shared one always, with the Gather's new participants,
	 * which hj_reinitialize_dsm() emptied.
	 */
	if (s->built && !s->filtered_build && !s->spilled && s->shared == NULL && inner->chgParam == NULL &&
		!bms_overlap(css->ss.ps.chgParam, s->inner_key_params))
	{
		if (s->fill_inner)
			for (int c = 0; c < s->nchunks; c++)
				memset(s->chunks[c]->matched, 0, sizeof(uint64) * VEXEC_WORDS(HJ_CHUNK_ROWS));
		if (s->side[1].nullrows != NULL)
			tuplestore_rescan(s->side[1].nullrows);
		s->outer_not_empty = false;
		s->phase = HJ_PROBE;
		dev_reset(s);
		if (s->dev != NULL)
			(void) dev_start(s);
	}
	else
	{
		table_reset(s);
		s->slot_probe_active = false;
		spill_close_all(s);
		s->spilled = false;
		s->jf_spill = false;
		s->built = false;
		/* X6: the keys of the table made again, once it is */
		if (s->jfilter != NULL)
			s->jfilter->active = false;
		if (s->side[1].nullrows != NULL)
		{
			tuplestore_end(s->side[1].nullrows);
			s->side[1].nullrows = NULL;
		}
		s->phase = HJ_BUILD;
		dev_reset(s);
		if (s->side[1].touched && inner->chgParam == NULL)
			ExecReScan(inner);
		s->side[1].done = false;
		s->side[1].touched = false;
	}
	if (s->side[0].nullrows != NULL)
	{
		tuplestore_end(s->side[0].nullrows);
		s->side[0].nullrows = NULL;
	}
	s->ob = NULL;
	s->opos = 0;
	s->in_one = false;
	s->inprog = -1;
	s->fill_rid = 0;
	s->jr_n = 0;
	s->side[0].done = false;
	if (outer->chgParam == NULL)
		ExecReScan(outer);
	vexec_node_rescan(&s->node);
}

static void
hj_end(CustomScanState *css)
{
	HjState    *s = (HjState *) css;

	dev_reset(s);
	spill_close_all(s);
	for (int i = 0; i < 2; i++)
	{
		if (s->side[i].nullrows != NULL)
			tuplestore_end(s->side[i].nullrows);
		s->side[i].nullrows = NULL;
		if (s->side[i].eval != NULL && s->side[i].eval->eager_econtext != NULL)
			FreeExprContext(s->side[i].eval->eager_econtext, true);
	}
	if (s->match != NULL && s->match->eager_econtext != NULL)
		FreeExprContext(s->match->eager_econtext, true);
	ExecEndNode(s->slot_fallback);
	ExecEndNode(outerPlanState(css));
	ExecEndNode(innerPlanState(css));
	vexec_node_end(&s->node);
}

/* ---------------------------------------------------------------------
 * The DSM of a parallel-aware VecHashJoin: its shared table
 * ---------------------------------------------------------------------
 */

static Size
hj_estimate_dsm(CustomScanState *css, ParallelContext *pcxt)
{
	(void) css;
	(void) pcxt;
	return MAXALIGN(sizeof(HjShared));
}

static void
hj_initialize_dsm(CustomScanState *css, ParallelContext *pcxt, void *coordinate)
{
	HjState    *s = (HjState *) css;

	vexec_pool_reserve(pcxt, &css->ss.ps);	/* F3: the pool's workers for the Gather's, where it may */

	(void) pcxt;
	shared_init((HjShared *) coordinate);
	s->shared = (HjShared *) coordinate;
	s->area = css->ss.ps.state->es_query_dsa;
}

/*
 * A Gather run again: its workers gone, the leader, its view dropped
 * (hj_rescan()), frees the table, which its new participants build again.
 */
static void
hj_reinitialize_dsm(CustomScanState *css, ParallelContext *pcxt, void *coordinate)
{
	HjState    *s = (HjState *) css;
	dsa_area   *area = css->ss.ps.state->es_query_dsa != NULL ?
		css->ss.ps.state->es_query_dsa : s->area;

	vexec_pool_reserve(pcxt, &css->ss.ps);	/* F3: the pool's workers for the Gather's, where it may */

	(void) pcxt;
	shared_free(area, (HjShared *) coordinate);
}

static void
hj_initialize_worker(CustomScanState *css, shm_toc *toc, void *coordinate)
{
	HjState    *s = (HjState *) css;

	(void) toc;
	s->shared = (HjShared *) coordinate;
	s->area = css->ss.ps.state->es_query_dsa;
}

/* ---------------------------------------------------------------------
 * EXPLAIN
 * ---------------------------------------------------------------------
 */

static const char *
side_input(HjSide *side)
{
	if (side->batches)
		return "batches";
	return side->read_ahead ? "rows" : "rows, one at a time";
}

static const char *
key_kind_name(HjKeyKind kind)
{
	switch (kind)
	{
		case HJ_KEY_INT:
			return "integers";
		case HJ_KEY_BITS:
			return "bits";
		case HJ_KEY_BYTES:
			return "bytes";
		default:
			return "the operator's functions";
	}
}

/* V8c: the device strategy -- the device, or why not -- and what it did. */
static void
hj_explain_device(HjState *s, ExplainState *es)
{
	HjDevice   *d = s->dev;

	if (d == NULL)
	{
		if (s->dev_why != NULL)
			ExplainPropertyText("Device", psprintf("none: %s", s->dev_why), es);
		return;
	}
	if (!es->analyze || !s->node.ran)
	{
		ExplainPropertyText("Device", "the GPU's probes, once the table is built", es);
		return;
	}
	if (d->device != NULL && !d->lost)
		ExplainPropertyText("Device", d->device, es);
	else if (d->device != NULL)
		ExplainPropertyText("Device", psprintf("%s, then the CPU: %s", d->device, d->why), es);
	else
		ExplainPropertyText("Device", psprintf("none: %s", d->why ? d->why : "it did not begin"), es);
	ExplainPropertyInteger("Device Windows", NULL, d->windows, es);
	ExplainPropertyInteger("Device Probe Rows", NULL, d->probe_rows, es);
	ExplainPropertyInteger("Device Pairs", NULL, d->pairs_total, es);
	if (d->bucket_rows > 0)
		ExplainPropertyInteger("Window Rows Walking Their Bucket", NULL, d->bucket_rows, es);
	if (es->verbose)
	{
		/* the ended tasks' figures, and the task's still running */
		VexecDevFigures f = d->fig;

		if (d->t != NULL)
		{
			f.bytes += d->t->fig.bytes;
			f.answer_bytes += d->t->fig.answer_bytes;
			f.wait_ms += d->t->fig.wait_ms;
			f.device_ms += d->t->fig.device_ms;
		}
		ExplainPropertyInteger("Device Bytes In", "kB", (f.bytes + 1023) / 1024, es);
		ExplainPropertyInteger("Device Bytes Out", "kB", (f.answer_bytes + 1023) / 1024, es);
		if (es->timing)
		{
			ExplainPropertyFloat("Device Wait Time", "ms", f.wait_ms, 3, es);
			ExplainPropertyFloat("Device Time", "ms", f.device_ms, 3, es);
		}
	}
}

/* Only workers populate ntuples2.  The leader may never have run the join. */
static int64
hj_spilled_rows(HjState *s)
{
	PlanState  *ps = &s->node.css.ss.ps;
	int64		rows = s->spilled_rows;

	if (!IsParallelWorker() && ps->instrument)
		rows += (int64) ps->instrument->ntuples2;
	return rows;
}

/*
 * pg_otel_probe's span of a VecHashJoin that ran (node.c; pg_vector_executor.md
 * §3.41): its device strategy, as hj_explain_device() prints it -- the task
 * still running added, but on a failed statement's error path (OT1) -- and
 * its table's memory and spills (OT2).  Its fields alone.
 */
void
vexec_hashjoin_figures(VexecNode *node, VexecNodeFigures *f, bool on_error)
{
	HjState    *s = (HjState *) node;
	HjDevice   *d = s->dev;
	int64		rows = hj_spilled_rows(s);

	f->join_rejected = s->join_filtered;
	f->outer_rows_one = s->outer_rows_one;
	f->read_ahead_blocked = s->side[0].ps != NULL && !s->side[0].read_ahead;
	if (rows > 0)
		f->spilled_rows = rows;
	if (!node->ran)
		return;
	if (d == NULL && s->dev_why != NULL)
	{
		f->device = "none";
		f->device_why = s->dev_why;
	}
	else if (d != NULL)
	{
		VexecDevFigures fig = d->fig;

		if (d->t != NULL && !on_error)
		{
			fig.requests += d->t->fig.requests;
			fig.bytes += d->t->fig.bytes;
			fig.answer_bytes += d->t->fig.answer_bytes;
			fig.wait_ms += d->t->fig.wait_ms;
			fig.device_ms += d->t->fig.device_ms;
			fig.gpu_ms += d->t->fig.gpu_ms;
		}
		f->device = d->device != NULL ? d->device : "none";
		if (d->device == NULL)
			f->device_why = d->why != NULL ? d->why : "it did not begin";
		else if (d->lost)
			f->device_why = d->why;
		f->device_requests = fig.requests;
		f->device_bytes_in = fig.bytes;
		f->device_bytes_out = fig.answer_bytes;
		f->device_ms = fig.device_ms;
		f->device_gpu_ms = fig.gpu_ms;
		f->device_wait_ms = fig.wait_ms;
	}
	f->memory_kb = (int64) ((s->peak_memory + 1023) / 1024);
	if (s->spilled_parts > 0)
	{
		f->spilled_partitions = s->spilled_parts;
		f->spill_depth = s->max_depth;
	}
}

static void
hj_explain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	HjState    *s = (HjState *) css;
	List	   *context;
	bool		useprefix = list_length(es->rtable) > 1 || es->verbose;

	vexec_node_relabel(&s->node, es);
	context = set_deparse_context_plan(es->deparse_cxt, css->ss.ps.plan, ancestors);
	if (s->hashclauses != NIL)
		ExplainPropertyText("Hash Cond",
							deparse_expression((Node *) make_ands_explicit(s->hashclauses),
											   context, useprefix, false), es);
	if (s->joinqual != NIL)
		ExplainPropertyText("Join Filter",
							deparse_expression((Node *) make_ands_explicit(s->joinqual),
											   context, useprefix, false), es);
	vexec_node_explain_properties(&s->node, ancestors, es);
	hj_explain_device(s, es);
	if (es->analyze && s->deferred_values)
		ExplainPropertyInteger("Probe Payload Values Deferred", NULL, s->deferred_values, es);
	if (es->analyze && s->slot_probe_active)
		ExplainPropertyBool("Direct Slot Probe", true, es);
	if (es->analyze && s->slot_fallback)
		ExplainPropertyBool("Native Hash Join Fallback", true, es);
	if (es->verbose)
	{
		StringInfoData buf;

		initStringInfo(&buf);
		for (int k = 0; k < s->nkeys; k++)
			appendStringInfo(&buf, "%s%s", k > 0 ? ", " : "", key_kind_name(s->keys[k].kind));
		ExplainPropertyText("Hash Keys Compared As", buf.data, es);
		if (s->nl1 > 0)
			ExplainPropertyText("Vector Join Quals",
								psprintf("%d of %d", s->l1_first_lazy, s->nl1), es);
		if (s->defer_outer)
			ExplainPropertyInteger("Deferred Probe Payload Columns", NULL, bms_num_members(s->defer_outer), es);
		ExplainPropertyText("Outer Input", side_input(&s->side[0]), es);
		ExplainPropertyText("Inner Input", side_input(&s->side[1]), es);
		/* X6: the inner keys lent to the outer scan */
		if (s->jf_lent && s->jfilter != NULL)
			ExplainPropertyText(s->jf_through_probe ? "Keys Lent Through Probe Joins" :
								s->jf_chain ? "Keys Lent to Nested Build Scan" : "Keys Lent to Outer Scan",
								s->jfilter->pair_words ? "integer range and composite Bloom filter" :
								s->jfilter->bits != NULL ? "range and bitmap" :
								s->jfilter->bloom != NULL ? "range and Bloom filter" : "range",
								es);
	}
	/*
	 * the sides it left unread: its own, or where the segments ran it, theirs
	 * (motion/gpcore.c)
	 */
	if (es->analyze && (s->node.ran || s->node.segments_seen > 0))
	{
		const VexecNodeStats *st = s->node.ran ? &s->node.stats : &s->node.segment_stats;

		if (st->drained_motions > 0)
		{
			ExplainPropertyInteger("Drained Motions", NULL, st->drained_motions, es);
			ExplainPropertyInteger("Drained Rows", NULL, st->drained_rows, es);
		}
		if (st->squelched > 0)
			ExplainPropertyInteger("Squelched", NULL, st->squelched, es);
	}
	if (es->analyze && s->node.ran)
	{
		uint64		hashed = 0;

		for (int k = 0; k < s->nkeys; k++)
			hashed += s->keys[k].dictionaries[0].values_hashed + s->keys[k].dictionaries[1].values_hashed;
		if (hashed)
			ExplainPropertyUInteger("Dictionary Join Values Hashed", NULL, hashed, es);
		if (s->dict_probes)
			ExplainPropertyUInteger("Dictionary Join Probes", NULL, s->dict_probes, es);
		if (s->nl1 > 0)
			ExplainPropertyInteger("Rows Removed by Join Filter", NULL, s->join_filtered, es);
		if (s->direct_probe_rejected)
			ExplainPropertyUInteger("Probe Rows Rejected Before Batching", NULL, s->direct_probe_rejected, es);
		ExplainPropertyInteger("Inner Rows", NULL, s->inner_rows, es);
		if (s->unequal_col[1])
			ExplainPropertyBool("Build Key Extrema", true, es);
		if (s->member_bits)
			ExplainPropertyInteger("Membership Bitmap Bytes", NULL, (int64) s->member_words * sizeof(uint64), es);
		if (s->key_only && !s->spilled)
			ExplainPropertyInteger("Distinct Build Keys", NULL, s->nrows, es);
		if (s->fingerprints)
			ExplainPropertyUInteger("Hash Fingerprint Slots", NULL, (uint64) s->mask + 1, es);
		if (s->fingerprint_batches)
			ExplainPropertyUInteger("Fingerprint Probe Batches", NULL, s->fingerprint_batches, es);
		if (s->dense_width)
			ExplainPropertyUInteger("Direct Integer Slots", NULL, s->dense_width, es);
		if (s->dense_rids)
			ExplainPropertyInteger("Contiguous Build Row IDs", NULL, s->nrows, es);
		if (s->shared_rows > 0)
			ExplainPropertyInteger("Shared Table Rows", NULL, s->shared_rows, es);
		ExplainPropertyInteger("Memory Usage", "kB", (int64) ((s->peak_memory + 1023) / 1024), es);
	}
	if (es->analyze)
	{
		int64		rows = hj_spilled_rows(s);

		/* Partitions and depth describe the local table only. */
		if (s->spilled_parts > 0)
			ExplainPropertyInteger("Spilled Partitions", NULL, s->spilled_parts, es);
		if (rows > 0)
			ExplainPropertyInteger("Spilled Rows", NULL, rows, es);
		if (s->spilled_parts > 0)
		{
			ExplainPropertyInteger("Spill Depth", NULL, s->max_depth, es);
			if (s->blocked_builds)
				ExplainPropertyInteger("Skew Build Blocks", NULL, s->blocked_builds, es);
		}
		if (es->verbose && s->node.ran)
		{
			ExplainPropertyInteger("Rounds", NULL, s->rounds, es);
			if (s->outer_rows_one > 0)
				ExplainPropertyInteger("Outer Rows One at a Time", NULL, s->outer_rows_one, es);
		}
	}
}
