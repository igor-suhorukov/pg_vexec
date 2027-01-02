/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * aggtrans.h
 *	  VecAgg's aggregates: PostgreSQL's transition, combine, serialization
 *	  and final functions, and the transitions vexec vectorizes
 *	  (pg_vector_executor.md §3.8).
 *
 * Every aggregate VecAgg runs is set up as nodeAgg.c sets it up
 * (PG19:src/backend/executor/nodeAgg.c:3746-4040, build_pertrans_for_aggref
 * :4131-4377): an AggStatePerTransData for each transition state, an
 * AggStatePerAggData for each aggregate, in an AggState of VecAgg's own that
 * is the functions' call context.  So AggCheckCallContext(), AggGetAggref(),
 * AggStateIsShared() and AggRegisterCallback() answer them as they answer
 * nodeAgg.c's: the group's memory, the Aggref, the callbacks of the group
 * table's context.
 *
 * A transition is either PostgreSQL's own, its function called through fmgr
 * a row at a time on the group's AggStatePerGroupData, with nodeAgg.c's
 * rules for strict functions, NULL initial values and by-reference states
 * (execExprInterp.c:2185-2300, 5690-5783); or one of the kinds below, whose
 * state VecAgg keeps in a layout of its own and advances a batch at a time.
 * A vectorized kind computes what its PostgreSQL function computes, bit for
 * bit and NULL for NULL, and hands PostgreSQL's state on where the state
 * leaves the node: to the final function, or serialized to the next stage.
 *
 *-------------------------------------------------------------------------
 */
#ifndef VEXEC_AGGTRANS_H
#define VEXEC_AGGTRANS_H

#include "common/int.h"
#include "executor/nodeAgg.h"
#include "lib/stringinfo.h"
#include "nodes/execnodes.h"

#include "vexec_device_format.h"

#include "batch/batch.h"

struct VexecExpr;

/* A checked affine int4 expression over one input column. */
#define VEXEC_SUM_EXPR_STEPS 4
typedef struct VexecAggSumExpr
{
	int col;
	int nsteps;
	struct
	{
		uint8 op;
		int32 constant;
	} steps[VEXEC_SUM_EXPR_STEPS];
} VexecAggSumExpr;

extern bool vexec_agg_sum_expr_bind(struct VexecExpr *expr, VexecAggSumExpr *program);
extern bool vexec_agg_sum_expr_batch(const VexecAggSumExpr *program, const VexecVec *input,
								   const uint64 *rows, int nrows, void *state);

/*
 * The vectorized transitions, by the transition function they compute
 * (pg_aggregate.dat).  A stage that combines states has its own kinds, by
 * the combine function (C1, §3.19): counts' and integer sums' int8pl,
 * int4_avg_combine, int8_avg_combine over serialized states, and the
 * transitions of min, max, bool_and and bool_or, which combine as they
 * advance. Final numeric sums combine small fixed-scale partials directly.
 * The other combine functions run through fmgr.
 */
typedef enum VexecAggKind
{
	VEXEC_AGG_FMGR,				/* PostgreSQL's transition function */
	VEXEC_AGG_COUNT_STAR,		/* int8inc: count(*) */
	VEXEC_AGG_COUNT,			/* int8inc_any: count(x) */
	VEXEC_AGG_SUM_INT,			/* int2_sum, int4_sum: an int8, NULL until a
								 * value */
	VEXEC_AGG_AVG_INT,			/* int2_avg_accum, int4_avg_accum: int8[2]
								 * {count, sum} */
	VEXEC_AGG_SUM_INT128,		/* int8_avg_accum: Int128AggState {N, sumX} */
	VEXEC_AGG_SUM_NUMERIC,		/* numeric_avg_accum: NumericAggState, no
								 * sumX2 */
	VEXEC_AGG_SUM_FLOAT,		/* float4pl, float8pl */
	VEXEC_AGG_ACCUM_FLOAT,		/* float4_accum, float8_accum: float8[3] {N,
								 * Sx, Sxx} */
	VEXEC_AGG_MINMAX,			/* larger and smaller over a by-value type */
	VEXEC_AGG_MINMAX_TEXT,		/* text_larger, text_smaller, by the
								 * collation */
	VEXEC_AGG_REGR,			/* float8_regr_accum */
	VEXEC_AGG_VAR_INT,			/* exact integer moments */
	VEXEC_AGG_BIT_AND,			/* integer bit_and */
	VEXEC_AGG_BOOL,				/* booland_statefunc, boolor_statefunc */
	VEXEC_AGG_SUM_OFFSET,		/* int4_sum of x + k, an int2 x: SUM(x) and
								 * COUNT(x), and k * COUNT(x) added (H8) */
	/* combining stages' (C1) */
	VEXEC_AGG_COMBINE_COUNT,	/* int8pl over counts: an int64 */
	VEXEC_AGG_COMBINE_SUM_INT,	/* int8pl over sum(int2/int4)'s: an int8,
								 * NULL until a state */
	VEXEC_AGG_COMBINE_AVG_INT,	/* int4_avg_combine over int8[2] states */
	VEXEC_AGG_COMBINE_INT128,	/* int8_avg_combine over Int128AggStates,
								 * serialized */
	VEXEC_AGG_DISTINCT_INT2,		/* exact set of smallint values */
	VEXEC_AGG_DISTINCT_INT4_RANGE,	/* bitmap over proven int4 bounds */
	VEXEC_AGG_COMBINE_NUMERIC		/* finite fixed-scale partial sums, else fmgr */
} VexecAggKind;

/* MINMAX: how the values compare. */
typedef enum VexecAggCmp
{
	VEXEC_CMP_INT,				/* signed integers: int2, int4, int8, date,
								 * time, timestamp(tz), money */
	VEXEC_CMP_UINT,				/* unsigned: oid */
	VEXEC_CMP_FLOAT4,			/* NaN above everything; a tie keeps the new
								 * value */
	VEXEC_CMP_FLOAT8
} VexecAggCmp;

typedef struct VexecAggTrans
{
	int			transno;		/* PostgreSQL's aggtransno */
	AggStatePerTrans pertrans;	/* in the AggState's array */
	Aggref	   *aggref;			/* the first aggregate of this state */
	VexecAggKind kind;
	const VexecVectorKernels *vector; /* direct transition over borrowed columns */
	const VexecVectorKernels *deserial; /* bytea column to temporary internal states */
	VexecType  *decoded_type;	/* internal, when combining serialized states */
	int64		deserial_calls;
	FunctionCallInfo batchfn;	/* optional batch implementation of SFUNC */
	int64	   *scalar_calls;	/* optional counter owned by VecAgg */
	int64		batch_calls;
	int64		batch_rows;
	const char *kindname;		/* for EXPLAIN */

	/* the kind's parameters */
	VexecAggCmp cmp;			/* MINMAX */
	bool		larger;			/* MINMAX, MINMAX_TEXT: max */
	bool		is_and;			/* BOOL: bool_and */
	bool		single;			/* SUM_FLOAT, ACCUM_FLOAT: a float4 input */
	bool		direct_sum;		/* SUM may bypass internal state deserialization */
	int16		width;			/* the input's bytes: SUM_INT, AVG_INT,
								 * MINMAX */
	Oid			collation;		/* MINMAX_TEXT */
	int64		offset;			/* SUM_OFFSET: k */
	int			share;			/* SUM_OFFSET: an earlier transition whose
								 * state, over the same x, it reads; else -1 */
	bool		c_collation;	/* MINMAX_TEXT: the collation is C's */

	/*
	 * Whether it may raise (a float's overflow), and whether its result
	 * depends on the rows' order (a float's sums): such a kind is advanced
	 * in row order, interleaved with the other aggregates as nodeAgg.c
	 * would, wherever an error elsewhere could come first (vecagg.c).
	 */
	bool		may_raise;
	bool		order_dependent;
	bool		user_combine;	/* its aggregate's combine function a user's:
								 * the device's merging of groups, which the
								 * combine function's place it takes, is not
								 * its (vexec_aggtrans_device_aggs()) */

	/* The owner's memory limit also applies to distinct states that grow. */
	struct VexecAggState *bitmap_owner;
	struct Int2BitmapFile *bitmap_file;
	int64		bitmap_disk_groups;
	int32		bitmap_min;
	int			bitmap_nvalues;

	/* its state in a group */
	Size		stateoff;
	Size		statesize;

	/* its inputs among the node's input targets */
	int			firstarg;
	int			nargs;
	int			filter;			/* its FILTER, or -1 */
} VexecAggTrans;

/*
 * The AggState the functions are called with: nodeAgg.c's fields that the
 * call-context functions and ExecAggCopyTransValue() read, and the arrays.
 */
extern AggState *vexec_agg_context_create(PlanState *parent, EState *estate,
										  AggSplit split, int naggs, int ntrans,
										  ExprContext *aggcontext,
										  ExprContext *tmpcontext);

/*
 * Set up the aggregates, as ExecInitAgg does: aggs are the node's Aggrefs in
 * executor form, each once, their aggno and aggtransno PostgreSQL's.  Fills
 * the AggState's peragg and pertrans arrays and returns the transitions,
 * *ntrans of them, in transno order, their kinds chosen for argtypes (the
 * input targets' types, from the arguments' first).
 */
extern VexecAggTrans *vexec_aggtrans_setup(AggState *aggstate, List *aggs, List *bitmap_range,
										   EState *estate, int *ntrans);

extern VexecAggTrans *vexec_aggtrans_window(AggState *, Aggref *, VexecAggTrans **inverse);

#define VEXEC_INT2_BITMAP_BYTES (65536 / 8)
#define VEXEC_INT2_INLINE_VALUES 16
extern bool vexec_agg_bitmap_room(struct VexecAggState *s);
extern void vexec_agg_bitmap_close(VexecAggTrans *t);
extern bool vexec_integer_distinct(const Aggref *agg, Oid type);

/* Discover the optional batch SFUNC and prepare its fmgr call at executor startup. */
extern bool vexec_window_batch_possible(Aggref *, Oid sfunc, Oid state);
extern bool vexec_agg_batch_bind(Aggref *aggref, AggSplit split, VexecAggTrans *t,
								 AggState *aggstate);
extern NullableDatum vexec_agg_deserialize(AggState *, AggStatePerTrans, NullableDatum wire);
extern void vexec_agg_store(AggState *aggstate, AggStatePerTrans pertrans,
							AggStatePerGroup group, Datum value, bool isnull);
extern void vexec_agg_invoke(AggState *aggstate, AggStatePerTrans pertrans,
							 AggStatePerGroup group, FunctionCallInfo fcinfo);
extern void vexec_agg_sql_batches(VexecAggTrans *trans, int ntrans, const bool *batched,
								  AggState *aggstate, VexecBatch *work, char **groups,
								  Size off, char *plain, const uint64 *rows, int nrows,
								  VexecVec **columns);
extern void vexec_agg_batch_advance(VexecAggTrans *t, AggState *aggstate, VexecBatch *work,
								   char **groups, Size off, char *plain, const uint64 *rows,
								   int nrows, VexecVec **args);

/* A kind for the transition, from its function and its argument's type. */
extern void vexec_aggtrans_choose(VexecAggTrans *t, AggSplit split, Oid argtype,
								  int32 argtypmod);

/* A group's state for a transition: its initial value. */
extern void vexec_aggtrans_init(VexecAggTrans *t, AggState *aggstate, void *state);

/*
 * One row through a transition, its arguments' values given, its FILTER
 * already passed: the transition function, or the kind's own step.
 */
extern void vexec_aggtrans_advance(VexecAggTrans *t, AggState *aggstate, void *state,
								   const Datum *args, const bool *nulls);

/*
 * The rows of a batch through a vectorized transition, in row order: each
 * row of `rows` whose FILTER passed into groups[row]'s state at `off`, or
 * into `plain` when groups is NULL.  args are the argument columns (NULL for
 * count(*)), filter the FILTER's, or NULL.
 */
extern void vexec_aggtrans_batch(VexecAggTrans *t, AggState *aggstate, VexecBatch *work,
								 char **groups, Size off, char *plain,
								 const uint64 *rows, int nrows,
								 VexecVec **args, VexecVec *filter);

/*
 * F32 (§3.38): a run's rows added at once to a count(*)'s state, an int64.
 */
pg_noreturn extern void vexec_aggtrans_count_overflow(void);

static inline void
vexec_aggtrans_count_run(void *state, int64 rows)
{
	int64	   *n = (int64 *) state;

	if (unlikely(pg_add_s64_overflow(*n, rows, n)))
		vexec_aggtrans_count_overflow();
}

/*
 * An aggregate's result for a group, into the output tuple's memory: its
 * final function's, or, past a stage that skips it, its state, serialized
 * where the split asks.
 */
extern void vexec_aggtrans_result(VexecAggTrans *t, AggState *aggstate, int aggno,
								  void *state, Datum *value, bool *isnull);

/*
 * H2: the requests a source answers from the statistics of a unit of its
 * rows (vexec_source.h) for the transition, over the table's column attnum
 * of type argtype, into reqs[0..2]; how many, or -1 where its state cannot
 * be had exactly from them.  count(*) needs none: the unit's rows.
 */
extern int	vexec_aggtrans_stats_requests(const VexecAggTrans *t, Oid argtype,
										  AttrNumber attnum, VexecSourceAgg *reqs);

/*
 * H2: a unit's answers to those requests into a state, as the unit's rows,
 * nrows of them, would have advanced it one by one.
 */
extern void vexec_aggtrans_stats_apply(VexecAggTrans *t, AggState *aggstate, void *state,
									   const VexecSourceAggAnswer *answers, int64 nrows);

/*
 * D2 (§3.20): whether the transition's state holds no pointer, so that a
 * group may be handed on to the next stage as it lies, and whether a
 * combining kind takes such a producer's state; and the merge, the
 * producer's state into the kind's as its combine function would take the
 * partial state the producer would have handed on.
 */
extern bool vexec_aggtrans_packable(const VexecAggTrans *t);
extern bool vexec_aggtrans_packs_value(const VexecAggTrans *t);
extern const varlena *vexec_aggtrans_state_value(const VexecAggTrans *t, const void *state);
extern void vexec_aggtrans_state_value_at(const VexecAggTrans *t, void *state, uint32 offset);
extern bool vexec_aggtrans_int64_result(const VexecAggTrans *t, AggState *aggstate, int aggno);
extern bool vexec_aggtrans_merges(const VexecAggTrans *t, const VexecAggTrans *producer);
extern bool vexec_aggtrans_state_as_is(const VexecAggTrans *t, const VexecAggTrans *producer);
extern void vexec_aggtrans_merge(VexecAggTrans *t, AggState *aggstate, void *state,
								 const VexecAggTrans *producer, const void *pstate);

/*
 * The device strategy (§3.11, V8b): a transition's aggregates on the
 * device, at most VEXEC_AGGTRANS_DEVICE_MAX, -1 where it has none, and a
 * group's results merged into its state.
 */
#define VEXEC_AGGTRANS_DEVICE_MAX	3

typedef struct VexecAggDevValue
{
	int64		i64;			/* INT64 results: counts and sums */
	int128		i128;			/* DECIMAL128 */
	int16		scale;			/* DECIMAL128: its digits after the point */
	Datum		d;				/* MIN, MAX, ALL, ANY: as the argument's Datum */
	const char *bytes;			/* W12: a STRING's MIN, MAX: its bytes, */
	int32		len;			/* as the answer's page holds them */
	bool		isnull;
} VexecAggDevValue;

extern int	vexec_aggtrans_device_aggs(const VexecAggTrans *t, int argtype, bool fast,
									   VexecDevAgg *aggs);
extern void vexec_aggtrans_device_merge(VexecAggTrans *t, AggState *aggstate, void *state,
										const VexecAggDevValue *v);
/* W2: the device aggregate whose value is the aggregate's result, or -1 */
extern int	vexec_aggtrans_device_rank(const VexecAggTrans *t, AggState *aggstate, int aggno);
extern bool vexec_agg_device_ok(Oid aggfnoid, AggSplit split, Oid argtype, int32 argtypmod, Oid collation,
								bool fast);
/* W17: whether the aggregate's result is one device aggregate's value, for a HAVING the device applies */
extern bool vexec_agg_device_result(Oid aggfnoid, AggSplit split, Oid argtype, int32 argtypmod, Oid collation,
									bool fast);

/* H8's SUM(x + k): over x, from the state of `share` where it is >= 0. */
extern void vexec_aggtrans_set_offset(VexecAggTrans *t, int64 offset, int share);

/* The transition's kind, for EXPLAIN. */
extern void vexec_aggtrans_name(VexecAggTrans *t, StringInfo buf);

/*
 * For the planners: whether an aggregate of this split over an argument of
 * this type has a vectorized transition, its name and the size of a state
 * it can copy inline when packing a group (zero for variable-width packed
 * states, -1 if the transition cannot be packed).
 */
extern bool vexec_agg_vectorized(Oid aggfnoid, AggSplit split, Oid argtype,
								 const char **name, int *packed_width);

#endif							/* VEXEC_AGGTRANS_H */
