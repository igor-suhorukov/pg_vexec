/* SPDX-License-Identifier: Apache-2.0 AND PostgreSQL */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * aggtrans.c
 *	  VecAgg's aggregates: set up as nodeAgg.c sets them up, advanced
 *	  through fmgr or by the vectorized transitions, finalized as nodeAgg.c
 *	  finalizes them (pg_vector_executor.md §3.8; aggtrans.h).
 *
 * Aggregate initialization adapts PostgreSQL 19's nodeAgg.c, including
 * GetAggInitVal() and build_pertrans_for_aggref().
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 * See NOTICE for the PostgreSQL License.
 *
 * The vectorized transitions, and what each keeps:
 *
 *	count(*), count(x)	an int64; int8inc's overflow error, which no
 *						table reaches, is kept
 *	sum(int2/int4)		an int64 that wraps as int4_sum's does, and
 *						whether a value came
 *	avg(int2/int4)		count and sum as int64s: int4_avg_accum's int8[2]
 *	sum/avg(int8)		an int128 and a count: int8_avg_accum's
 *						Int128AggState, which is internal to numeric.c and
 *						crosses as its serialization
 *	sum/avg(numeric)	an int128 at the largest display scale seen, the
 *						counts of NaN and the infinities, and a numeric for
 *						what 38 digits cannot hold: numeric_avg_accum's
 *						NumericAggState, which crosses likewise
 *	sum(float4/8)		the running sum, in row order, float4_pl's and
 *						float8_pl's overflow errors kept
 *	avg(float4/8) ...	float8_accum's Youngs-Cramer sums, in row order:
 *						every aggregate whose transition it is (avg,
 *						variance, stddev) gets it
 *	min, max			the value, compared as the type's larger and
 *						smaller functions compare, a tie keeping the new
 *						value as they do; text by its collation (varstr_cmp)
 *	bool_and, bool_or	a bool
 *
 * A stage that combines partial states (C1, §3.19) keeps the same states,
 * and its kinds add what the first stage's handed on: counts and the sums
 * of integers as int8pl adds them, its overflow error kept, which no table
 * reaches; avg's {count, sum} arrays as int4_avg_combine adds them; the
 * serialized Int128AggStates of sum and avg over int8 as
 * int8_avg_combine adds them, read straight from their bytes; and min,
 * max, bool_and and bool_or by their transitions, which are their combine
 * functions.  A group a first partial state makes takes it as it is, the
 * state starting empty.  Floats' sums, whose bits follow the order the
 * states come in, stay with their combine functions through fmgr. Final
 * numeric sums and averages can combine fixed-scale partials directly.
 *
 * Where a state leaves the node it becomes PostgreSQL's -- the int8, the
 * array, or the internal state that the aggregate's own deserialization
 * function builds from the bytes its serialization function would have
 * written -- and PostgreSQL's final or serialization function takes it from
 * there.  So every final function that shares a transition is served, and
 * a row Agg, a Motion or a Gather may follow the stage. A built-in SUM
 * can also return a finite accumulator directly at the final stage.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/detoast.h"
#include "access/transam.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "common/int.h"
#include "port/pg_bitutils.h"
#ifdef USE_AVX2_WITH_RUNTIME_CHECK
#include "port/pg_cpu.h"
#endif
#include "executor/execExpr.h"
#include "executor/executor.h"
#include "executor/nodeAgg.h"
#include "fmgr.h"
#include "libpq/pqformat.h"
#include "miscadmin.h"
#include "storage/buffile.h"
#include "parser/parse_agg.h"
#include "parser/parse_coerce.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/expandeddatum.h"
#include "utils/float.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/numeric.h"
#include "utils/pg_locale.h"
#include "utils/syscache.h"
#include "utils/varlena.h"
#include "varatt.h"

#include "vexec.h"
#include "batch/batch.h"
#include "exec/aggtrans.h"
#include "exec/device.h"
#include "exec/exec.h"
#include "expr/expr.h"
#include "expr/kernel.h"

/* ---------------------------------------------------------------------
 * The vectorized kinds' states
 * ---------------------------------------------------------------------
 */

/* Sparse partials are arrays of uint16. A dense partial has exactly 8192
 * bytes, including when read from a worker running the dense-only format. */
typedef struct Int2Distinct
{
	uint64	   *bits;
	int64		disk_slot;		/* one-based; zero when resident */
	uint16		nsmall;
	uint16		small[VEXEC_INT2_INLINE_VALUES];
} Int2Distinct;

/* A single write-back buffer for groups that promote after the hash memory
 * budget is exhausted. The file lives as long as this hash partition. */
typedef struct Int2BitmapFile
{
	BufFile	   *file;
	int64		slots;
	int64		current;
	bool		dirty;
	uint64		words[VEXEC_INT2_BITMAP_BYTES / sizeof(uint64)];
} Int2BitmapFile;

static void
bitmap_seek(Int2BitmapFile *f, int64 slot)
{
	if (BufFileSeek(f->file, 0, (slot - 1) * (int64) VEXEC_INT2_BITMAP_BYTES, SEEK_SET) != 0)
		elog(ERROR, "vexec: could not seek to a spilled distinct bitmap");
}

static uint64 *
disk_bitmap(VexecAggTrans *t, AggState *aggstate, Int2Distinct *s, bool writing)
{
	Int2BitmapFile *f = t->bitmap_file;

	if (!f)
	{
		MemoryContext old = MemoryContextSwitchTo(aggstate->hashcontext->ecxt_per_tuple_memory);

		f = t->bitmap_file = palloc0(sizeof(*f));
		f->file = BufFileCreateTemp(false);
		MemoryContextSwitchTo(old);
	}
	if (!s->disk_slot || s->disk_slot != f->current)
	{
		if (f->dirty)
		{
			bitmap_seek(f, f->current);
			BufFileWrite(f->file, f->words, sizeof(f->words));
		}
		if (!s->disk_slot)
		{
			s->disk_slot = ++f->slots;
			t->bitmap_disk_groups++;
			memset(f->words, 0, sizeof(f->words));
		}
		else
		{
			bitmap_seek(f, s->disk_slot);
			BufFileReadExact(f->file, f->words, sizeof(f->words));
		}
		f->current = s->disk_slot;
		f->dirty = false;
	}
	f->dirty |= writing;
	return f->words;
}

void
vexec_agg_bitmap_close(VexecAggTrans *t)
{
	if (t->bitmap_file)
	{
		BufFileClose(t->bitmap_file->file);
		pfree(t->bitmap_file);
		t->bitmap_file = NULL;
	}
}

static uint64 *
distinct_promote(VexecAggTrans *t, AggState *aggstate, Int2Distinct *s)
{
	uint64	   *bits;

	if (s->bits)
		return s->bits;
	if (s->disk_slot)
		return disk_bitmap(t, aggstate, s, true);
	if (vexec_agg_bitmap_room(t->bitmap_owner))
		bits = s->bits = MemoryContextAllocZero(aggstate->curaggcontext->ecxt_per_tuple_memory,
												VEXEC_INT2_BITMAP_BYTES);
	else
		bits = disk_bitmap(t, aggstate, s, true);
	for (int i = 0; i < s->nsmall; i++)
		vexec_bit_set(bits, s->small[i]);
	return bits;
}

static inline void
distinct_add(VexecAggTrans *t, AggState *aggstate, Int2Distinct *s, uint16 value)
{
	if (s->bits)
	{
		vexec_bit_set(s->bits, value);
		return;
	}
	if (!s->disk_slot)
	{
		for (int i = 0; i < s->nsmall; i++)
			if (s->small[i] == value)
				return;
		if (s->nsmall < VEXEC_INT2_INLINE_VALUES)
		{
			s->small[s->nsmall++] = value;
			return;
		}
	}
	vexec_bit_set(distinct_promote(t, aggstate, s), value);
}

static inline void
range_distinct_add(const VexecAggTrans *t, uint8 *bits, int32 value)
{
	uint32		bit = (uint32) value - (uint32) t->bitmap_min;

	if (unlikely(bit >= (uint32) t->bitmap_nvalues))
		elog(ERROR, "vexec: distinct value outside planned integer bounds");
	bits[bit >> 3] |= 1U << (bit & 7);
}

static void
distinct_union(VexecAggTrans *t, AggState *aggstate, Int2Distinct *s, bytea *partial)
{
	const char *src = VARDATA_ANY(partial);
	Size		len = VARSIZE_ANY_EXHDR(partial);

	if (len == VEXEC_INT2_BITMAP_BYTES)
	{
		unsigned char *dst = (unsigned char *) distinct_promote(t, aggstate, s);
		for (Size i = 0; i < len; i++)
			dst[i] |= (unsigned char) src[i];
	}
	else
	{
		if (len > sizeof(s->small) || len % sizeof(uint16))
			elog(ERROR, "vexec: invalid partial distinct bitmap size");
		for (Size i = 0; i < len; i += sizeof(uint16))
		{
			uint16		value;

			memcpy(&value, src + i, sizeof(value));
			distinct_add(t, aggstate, s, value);
		}
	}
}

typedef struct CountState
{
	int64		n;
} CountState;

typedef struct SumIntState
{
	int64		sum;
	bool		any;			/* a value came: else the state is NULL */
} SumIntState;

enum
{
	SUM_EXPR_ADD,
	SUM_EXPR_SUB,
	SUM_EXPR_MUL,
	SUM_EXPR_RSUB
};

/* Only built-in, checked int4 arithmetic with one variable leaf and plain
 * non-NULL constants. No calls, parameters, casts, FILTERs or other effects
 * may be moved into the reduction. The normal compiled target stays intact
 * for layouts we cannot read or a batch whose expression would overflow. */
bool
vexec_agg_sum_expr_bind(VexecExpr *expr, VexecAggSumExpr *program)
{
	VexecExpr *literal;
	VexecExpr *input;
	bool left;
	int op;

	check_stack_depth();
	if (expr == NULL || expr->type->typid != INT4OID)
		return false;
	if (expr->kind == VE_VAR)
	{
		program->col = expr->col;
		return true;
	}
	if (expr->kind != VE_CALL || !expr->kernel || expr->pack || expr->fused || expr->nargs != 2)
		return false;
	left = expr->args[0]->kind == VE_CONST;
	literal = expr->args[left ? 0 : 1];
	input = expr->args[left ? 1 : 0];
	if (literal->kind != VE_CONST || !IsA(literal->expr, Const) ||
		((Const *) literal->expr)->constisnull || literal->type->typid != INT4OID)
		return false;
	switch (expr->funcid)
	{
		case F_INT4PL: op = SUM_EXPR_ADD; break;
		case F_INT4MI: op = left ? SUM_EXPR_RSUB : SUM_EXPR_SUB; break;
		case F_INT4MUL: op = SUM_EXPR_MUL; break;
		default: return false;
	}
	if (!vexec_agg_sum_expr_bind(input, program) || program->nsteps >= VEXEC_SUM_EXPR_STEPS)
		return false;
	program->steps[program->nsteps].op = op;
	program->steps[program->nsteps++].constant = DatumGetInt32(((Const *) literal->expr)->constvalue);
	return true;
}

/* Reduce the original column once, then apply its affine transformation to
 * SUM/COUNT. The extrema prove EVERY intermediate int4 operation fits, in
 * expression order. On overflow decline without touching the aggregate's
 * state: the ordinary program then finds/raises the original error in row
 * order. Unsigned arithmetic keeps int4_sum's wrapping int64 semantics. */
static pg_always_inline bool
sum_expr_batch(const VexecAggSumExpr *program, const VexecVec *input,
			   const uint64 *rows, int nrows, void *state)
{
	SumIntState *s = state;
	const int32 *values = input->values;
	uint64 sum = 0;
	uint64 factor = 1;
	uint64 offset = 0;
	int64 count = 0;
	int32 minimum = PG_INT32_MAX;
	int32 maximum = PG_INT32_MIN;
	int64 low;
	int64 high;

	if (input->shape.layout != VEXEC_FIXED || input->shape.width != 4 ||
		(input->encoding == VEXEC_FLAT && input->shape.stride != sizeof(int32)) ||
		(input->encoding != VEXEC_FLAT && input->encoding != VEXEC_CONST))
		return false;
	if (input->encoding == VEXEC_CONST)
	{
		if (input->validity == NULL || vexec_bit(input->validity, 0))
		{
			count = vexec_bits_count(rows, nrows);
			minimum = maximum = values[0];
			sum = (uint64) (int64) minimum * (uint64) count;
		}
	}
	else
		for (int w = 0; w < VEXEC_WORDS(nrows); w++)
		{
			uint64 word = rows[w] & (input->validity ? input->validity[w] : ~UINT64CONST(0));
			int base = w * 64;

			if (word == ~UINT64CONST(0) && base + 64 <= nrows)
			{
				/* Keep base + j out of the loop so signed index wrap
				 * semantics don't inhibit vectorization under -fwrapv. */
				const int32 *p = values + base;
				int			len = 64;

				/* Keep vector accumulators across consecutive full words.
				 * Stop before any NULL, unselected lane or partial word. */
				while (w + 1 < nrows / 64 && rows[w + 1] == ~UINT64CONST(0) &&
					   (!input->validity || input->validity[w + 1] == ~UINT64CONST(0)))
				{
					w++;
					len += 64;
				}
				for (int j = 0; j < len; j++)
				{
					int32 value = p[j];

					sum += (uint64) (int64) value;
					minimum = Min(minimum, value);
					maximum = Max(maximum, value);
				}
				count += len;
			}
			else
				for (; word; word &= word - 1)
				{
					int32 value = values[base + pg_rightmost_one_pos64(word)];

					sum += (uint64) (int64) value;
					minimum = Min(minimum, value);
					maximum = Max(maximum, value);
					count++;
				}
		}
	if (count == 0)
		return true;
	low = minimum;
	high = maximum;
	for (int i = 0; i < program->nsteps; i++)
	{
		int64 constant = program->steps[i].constant;
		int64 a, b;

		switch (program->steps[i].op)
		{
			case SUM_EXPR_ADD:
				a = low + constant; b = high + constant;
				offset += (uint64) constant;
				break;
			case SUM_EXPR_SUB:
				a = low - constant; b = high - constant;
				offset -= (uint64) constant;
				break;
			case SUM_EXPR_MUL:
				a = low * constant; b = high * constant;
				factor *= (uint64) constant;
				offset *= (uint64) constant;
				break;
			default: /* constant - input */
				a = constant - high; b = constant - low;
				factor = 0 - factor;
				offset = (uint64) constant - offset;
				break;
		}
		low = Min(a, b);
		high = Max(a, b);
		if (low < PG_INT32_MIN || high > PG_INT32_MAX)
			return false;
	}
	s->sum = (int64) ((uint64) (s->any ? s->sum : 0) + sum * factor + offset * (uint64) count);
	s->any = true;
	return true;
}

/* Let the compiler reduce eight int4 lanes with signed min/max on AVX2.
 * Keep the overflow proof and sparse loop identical on other CPUs. */
#ifdef USE_AVX2_WITH_RUNTIME_CHECK
pg_attribute_target("avx2")
static bool
sum_expr_batch_avx2(const VexecAggSumExpr *program, const VexecVec *input,
					const uint64 *rows, int nrows, void *state)
{
	return sum_expr_batch(program, input, rows, nrows, state);
}
#endif

bool
vexec_agg_sum_expr_batch(const VexecAggSumExpr *program, const VexecVec *input,
						 const uint64 *rows, int nrows, void *state)
{
#ifdef USE_AVX2_WITH_RUNTIME_CHECK
	if (x86_feature_available(PG_AVX2))
		return sum_expr_batch_avx2(program, input, rows, nrows, state);
#endif
	return sum_expr_batch(program, input, rows, nrows, state);
}

typedef struct AvgIntState
{
	int64		count;
	int64		sum;
} AvgIntState;

typedef struct Int128State
{
	int128		sum;
	int64		n;
	bool		called;			/* int8_avg_accum ran: else the state is NULL */
} Int128State;

typedef struct NumericState
{
	int128		sum;			/* at accscale */
	int64		n;				/* finite values */
	int64		maxscalecount;
	int64		nan;
	int64		pinf;
	int64		ninf;
	int32		accscale;
	int32		maxscale;
	bool		called;
	Datum		overflow;		/* a numeric, in the group table's memory, of
								 * the values the int128 could not take; 0
								 * when none */
} NumericState;

/* int2 and int4 use PostgreSQL's polynomial state. Only bigint can
 * overflow the sum of squares within an int64 row count. */
typedef struct IntegerMoments
{
	int64		n;
	int128		sum;
	NumericState squares;
	bool		called;
} IntegerMoments;

/* A final group stays compact until it needs PostgreSQL's full accumulator. */
typedef struct NumericCombineState
{
	NumericState finite;
	AggStatePerGroupData pg;
	bool		fallback;
} NumericCombineState;

static bytea *numeric_serialized(const NumericState *s);

typedef struct FloatSumState
{
	float8		sum;			/* a float4's sum is kept as a float4 */
	bool		any;
} FloatSumState;

typedef struct FloatAccumState
{
	float8		n;
	float8		sx;
	float8		sxx;
} FloatAccumState;

typedef struct MinMaxState
{
	Datum		value;			/* by value; MINMAX_TEXT: a text in the group
								 * table's memory */
	bool		any;
} MinMaxState;

typedef struct BoolState
{
	bool		value;
	bool		any;
} BoolState;

typedef struct OffsetState
{
	int64		sum;			/* of x, wrapping as int4_sum's sum wraps */
	int64		count;
} OffsetState;

/* ---------------------------------------------------------------------
 * The AggState the functions are called with
 * ---------------------------------------------------------------------
 */

AggState *
vexec_agg_context_create(PlanState *parent, EState *estate, AggSplit split,
						 int naggs, int ntrans, ExprContext *aggcontext,
						 ExprContext *tmpcontext)
{
	AggState   *aggstate = makeNode(AggState);

	aggstate->ss.ps.plan = parent->plan;
	aggstate->ss.ps.state = estate;
	aggstate->ss.ps.ps_ExprContext = parent->ps_ExprContext;
	aggstate->aggsplit = split;
	aggstate->numaggs = naggs;
	aggstate->numtrans = ntrans;
	aggstate->maxsets = 0;
	aggstate->current_set = 0;
	aggstate->peragg = palloc0_array(AggStatePerAggData, Max(naggs, 1));
	aggstate->pertrans = palloc0_array(AggStatePerTransData, Max(ntrans, 1));
	aggstate->curaggcontext = aggcontext;
	aggstate->hashcontext = aggcontext;
	aggstate->aggcontexts = palloc0_array(ExprContext *, 1);
	aggstate->aggcontexts[0] = aggcontext;
	aggstate->tmpcontext = tmpcontext;
	aggstate->curperagg = NULL;
	aggstate->curpertrans = NULL;
	return aggstate;
}

/* An initial value from its text, as nodeAgg.c's GetAggInitVal() reads it. */
static Datum
agg_init_value(Datum textInitVal, Oid transtype)
{
	Oid			typinput,
				typioparam;
	char	   *strInitVal;
	Datum		initVal;

	getTypeInputInfo(transtype, &typinput, &typioparam);
	strInitVal = TextDatumGetCString(textInitVal);
	initVal = OidInputFunctionCall(typinput, strInitVal, typioparam, -1);
	pfree(strInitVal);
	return initVal;
}

/*
 * A transition's working state, as build_pertrans_for_aggref() fills it for
 * an aggregate with no ORDER BY and no DISTINCT
 * (PG19:src/backend/executor/nodeAgg.c:4131-4377).
 */
static void
setup_pertrans(AggStatePerTrans pertrans, AggState *aggstate, Aggref *aggref,
			   Oid transfn_oid, Oid aggtranstype, Oid serialfn_oid, Oid deserialfn_oid,
			   Datum initValue, bool initValueIsNull, Oid *inputTypes, int numArguments)
{
	Expr	   *transfnexpr;
	Expr	   *serialfnexpr = NULL;
	Expr	   *deserialfnexpr = NULL;
	int			numTransArgs;

	pertrans->aggref = aggref;
	pertrans->aggshared = false;
	pertrans->aggCollation = aggref->inputcollid;
	pertrans->transfn_oid = transfn_oid;
	pertrans->serialfn_oid = serialfn_oid;
	pertrans->deserialfn_oid = deserialfn_oid;
	pertrans->initValue = initValue;
	pertrans->initValueIsNull = initValueIsNull;
	pertrans->numInputs = list_length(aggref->args);
	pertrans->aggtranstype = aggtranstype;
	numTransArgs = pertrans->numTransInputs + 1;

	build_aggregate_transfn_expr(inputTypes, numArguments, list_length(aggref->aggdirectargs), aggref->aggvariadic,
								 aggtranstype, aggref->inputcollid, transfn_oid,
								 InvalidOid, &transfnexpr, NULL);
	fmgr_info(transfn_oid, &pertrans->transfn);
	fmgr_info_set_expr((Node *) transfnexpr, &pertrans->transfn);
	pertrans->transfn_fcinfo = (FunctionCallInfo) palloc(SizeForFunctionCallInfo(numTransArgs));
	InitFunctionCallInfoData(*pertrans->transfn_fcinfo, &pertrans->transfn, numTransArgs,
							 pertrans->aggCollation, (Node *) aggstate, NULL);
	get_typlenbyval(aggtranstype, &pertrans->transtypeLen, &pertrans->transtypeByVal);

	if (OidIsValid(serialfn_oid))
	{
		build_aggregate_serialfn_expr(serialfn_oid, &serialfnexpr);
		fmgr_info(serialfn_oid, &pertrans->serialfn);
		fmgr_info_set_expr((Node *) serialfnexpr, &pertrans->serialfn);
		pertrans->serialfn_fcinfo = (FunctionCallInfo) palloc(SizeForFunctionCallInfo(1));
		InitFunctionCallInfoData(*pertrans->serialfn_fcinfo, &pertrans->serialfn, 1,
								 InvalidOid, (Node *) aggstate, NULL);
	}
	if (OidIsValid(deserialfn_oid))
	{
		build_aggregate_deserialfn_expr(deserialfn_oid, &deserialfnexpr);
		fmgr_info(deserialfn_oid, &pertrans->deserialfn);
		fmgr_info_set_expr((Node *) deserialfnexpr, &pertrans->deserialfn);
		pertrans->deserialfn_fcinfo = (FunctionCallInfo) palloc(SizeForFunctionCallInfo(2));
		InitFunctionCallInfoData(*pertrans->deserialfn_fcinfo, &pertrans->deserialfn, 2,
								 InvalidOid, (Node *) aggstate, NULL);
	}

	pertrans->numSortCols = 0;
	pertrans->numDistinctCols = 0;
	pertrans->aggsortrequired = false;
	pertrans->sortstates = palloc0_array(Tuplesortstate *, 1);
}

/* Only PostgreSQL's built-in equality and count use this physical state. */
bool
vexec_integer_distinct(const Aggref *agg, Oid type)
{
	return agg->aggfnoid == F_COUNT_ANY && agg->aggkind == AGGKIND_NORMAL &&
		agg->aggorder == NIL && !agg->aggfilter && list_length(agg->aggargtypes) == 1 &&
		linitial_oid(agg->aggargtypes) == type && list_length(agg->aggdistinct) == 1 &&
		get_opcode(linitial_node(SortGroupClause, agg->aggdistinct)->eqop) == (type == INT2OID ? F_INT2EQ : F_INT4EQ);
}

/*
 * The aggregates, as ExecInitAgg() sets them up (nodeAgg.c:3746-4040): the
 * permission checks, the functions, the initial values, the checks on
 * strictness, each transition once however many aggregates share it.
 */
static VexecAggTrans *
setup_transitions(AggState *aggstate, List *aggs, List *bitmap_range, EState *estate, int *ntrans,
				  VexecAggTrans **inverse)
{
	VexecAggTrans *trans = palloc0_array(VexecAggTrans, Max(aggstate->numtrans, 1));
	ListCell   *l;

	foreach(l, aggs)
	{
		Aggref	   *aggref = lfirst_node(Aggref, l);

		/*
		 * Each aggregate in its own split: one stage may run one aggregate
		 * whole and combine the states of others, as H3's upper stage does
		 * (plan/agg.c).  nodeAgg.c has one split a node.
		 */
		AggSplit	split = aggref->aggsplit;
		AggStatePerAgg peragg;
		AggStatePerTrans pertrans;
		Oid			inputTypes[FUNC_MAX_ARGS];
		int			numArguments;
		HeapTuple	aggTuple;
		Form_pg_aggregate aggform;
		AclResult	aclresult;
		Oid			finalfn_oid;
		Oid			serialfn_oid = InvalidOid;
		Oid			deserialfn_oid = InvalidOid;
		Oid			aggOwner;
		Oid			aggtranstype = aggref->aggtranstype;
		HeapTuple	procTuple;

		if (aggref->aggno < 0 || aggref->aggno >= aggstate->numaggs ||
			aggref->aggtransno < 0 || aggref->aggtransno >= aggstate->numtrans)
			elog(ERROR, "vexec: aggregate %d of transition %d out of range",
				 aggref->aggno, aggref->aggtransno);
		/* never an answer without the DISTINCT or the ORDER BY asked for */
		if ((aggref->aggdistinct != NIL && !vexec_integer_distinct(aggref, bitmap_range ? INT4OID : INT2OID)) ||
			(aggref->aggorder && !AGGKIND_IS_ORDERED_SET(aggref->aggkind)))
			elog(ERROR, "vexec: VecAgg was given an aggregate with DISTINCT, ORDER BY or WITHIN GROUP");
		peragg = &aggstate->peragg[aggref->aggno];
		if (peragg->aggref != NULL)
			continue;
		peragg->aggref = aggref;
		peragg->transno = aggref->aggtransno;

		aggTuple = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(aggref->aggfnoid));
		if (!HeapTupleIsValid(aggTuple))
			elog(ERROR, "cache lookup failed for aggregate %u", aggref->aggfnoid);
		aggform = (Form_pg_aggregate) GETSTRUCT(aggTuple);

		aclresult = object_aclcheck(ProcedureRelationId, aggref->aggfnoid, GetUserId(),
									ACL_EXECUTE);
		if (aclresult != ACLCHECK_OK)
			aclcheck_error(aclresult, OBJECT_AGGREGATE, get_func_name(aggref->aggfnoid));
		InvokeFunctionExecuteHook(aggref->aggfnoid);

		if (DO_AGGSPLIT_SKIPFINAL(split))
			peragg->finalfn_oid = finalfn_oid = InvalidOid;
		else
			peragg->finalfn_oid = finalfn_oid = inverse ? aggform->aggmfinalfn : aggform->aggfinalfn;

		if (aggtranstype == INTERNALOID)
		{
			if (DO_AGGSPLIT_SERIALIZE(split))
			{
				if (!OidIsValid(aggform->aggserialfn))
					elog(ERROR, "serialfunc not provided for serialization aggregation");
				serialfn_oid = aggform->aggserialfn;
			}
			if (DO_AGGSPLIT_DESERIALIZE(split))
			{
				if (!OidIsValid(aggform->aggdeserialfn))
					elog(ERROR, "deserialfunc not provided for deserialization aggregation");
				deserialfn_oid = aggform->aggdeserialfn;
			}
		}

		procTuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(aggref->aggfnoid));
		if (!HeapTupleIsValid(procTuple))
			elog(ERROR, "cache lookup failed for function %u", aggref->aggfnoid);
		aggOwner = ((Form_pg_proc) GETSTRUCT(procTuple))->proowner;
		ReleaseSysCache(procTuple);
		vexec_check_execute(finalfn_oid, aggOwner);
		vexec_check_execute(serialfn_oid, aggOwner);
		vexec_check_execute(deserialfn_oid, aggOwner);

		numArguments = get_aggregate_argtypes(aggref, inputTypes);
		peragg->numFinalArgs = 1 + ((inverse ? aggform->aggmfinalextra : aggform->aggfinalextra) ? numArguments : list_length(aggref->aggdirectargs));
		peragg->aggdirectargs = ExecInitExprList(aggref->aggdirectargs, &aggstate->ss.ps);
		if (OidIsValid(finalfn_oid))
		{
			Expr	   *finalfnexpr;

			build_aggregate_finalfn_expr(inputTypes, peragg->numFinalArgs, aggtranstype,
										 aggref->aggtype, aggref->inputcollid, finalfn_oid,
										 &finalfnexpr);
			fmgr_info(finalfn_oid, &peragg->finalfn);
			fmgr_info_set_expr((Node *) finalfnexpr, &peragg->finalfn);
		}
		get_typlenbyval(aggref->aggtype, &peragg->resulttypeLen, &peragg->resulttypeByVal);

		pertrans = &aggstate->pertrans[aggref->aggtransno];
		if (pertrans->aggref == NULL)
		{
			Datum		textInitVal;
			Datum		initValue;
			bool		initValueIsNull;
			Oid			transfn_oid;
			VexecAggTrans *t = &trans[aggref->aggtransno];

			if (DO_AGGSPLIT_COMBINE(split))
			{
				transfn_oid = aggform->aggcombinefn;
				if (!OidIsValid(transfn_oid))
					elog(ERROR, "combinefn not set for aggregate function");
			}
			else
				transfn_oid = inverse ? aggform->aggmtransfn : aggform->aggtransfn;
			vexec_check_execute(transfn_oid, aggOwner);
			t->user_combine = OidIsValid(aggform->aggcombinefn) &&
				aggform->aggcombinefn >= FirstNormalObjectId;

			textInitVal = SysCacheGetAttr(AGGFNOID, aggTuple,
										  inverse ? Anum_pg_aggregate_aggminitval : Anum_pg_aggregate_agginitval,
										  &initValueIsNull);
			initValue = initValueIsNull ? (Datum) 0 : agg_init_value(textInitVal, aggtranstype);

			if (DO_AGGSPLIT_COMBINE(split))
			{
				Oid			combineFnInputTypes[] = {aggtranstype, aggtranstype};

				pertrans->numTransInputs = 1;
				setup_pertrans(pertrans, aggstate, aggref, transfn_oid, aggtranstype,
							   serialfn_oid, deserialfn_oid, initValue, initValueIsNull,
							   combineFnInputTypes, 2);
				if (pertrans->transfn.fn_strict && aggtranstype == INTERNALOID)
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
							 errmsg("combine function with transition type %s must not be declared STRICT",
									format_type_be(aggtranstype))));
			}
			else
			{
				pertrans->numTransInputs = numArguments - list_length(aggref->aggdirectargs);
				setup_pertrans(pertrans, aggstate, aggref, transfn_oid, aggtranstype,
							   serialfn_oid, deserialfn_oid, initValue, initValueIsNull,
							   inputTypes, numArguments);
				if (pertrans->transfn.fn_strict && pertrans->initValueIsNull)
				{
					if (pertrans->numTransInputs <= 0 ||
						!IsBinaryCoercible(inputTypes[list_length(aggref->aggdirectargs)], aggtranstype))
						ereport(ERROR,
								(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
								 errmsg("aggregate %u needs to have compatible input type and transition type",
										aggref->aggfnoid)));
				}
			}

			if (bitmap_range)
			{
				t->bitmap_min = linitial_int(bitmap_range);
				t->bitmap_nvalues = lsecond_int(bitmap_range);
			}
			t->transno = aggref->aggtransno;
			t->pertrans = pertrans;
			t->aggref = aggref;
			t->share = -1;
			t->kind = VEXEC_AGG_FMGR;
			t->kindname = "fmgr";
			t->statesize = sizeof(AggStatePerGroupData);
			t->filter = -1;
			t->nargs = pertrans->numTransInputs;
			if (inverse)
			{
				AggStatePerTrans inv = palloc0(sizeof(*inv));

				vexec_check_execute(aggform->aggminvtransfn, aggOwner);
				*inverse = palloc(sizeof(**inverse));
				**inverse = *t;
				(*inverse)->pertrans = inv;
				inv->numTransInputs = t->nargs;
				setup_pertrans(inv, aggstate, aggref, aggform->aggminvtransfn,
							   aggtranstype, InvalidOid, InvalidOid, initValue,
							   initValueIsNull, inputTypes, numArguments);
			}
		}
		else
			pertrans->aggshared = true;
		ReleaseSysCache(aggTuple);
	}
	*ntrans = aggstate->numtrans;
	return trans;
}

VexecAggTrans *
vexec_aggtrans_setup(AggState *aggstate, List *aggs, List *bitmap_range, EState *estate, int *ntrans)
{
	return setup_transitions(aggstate, aggs, bitmap_range, estate, ntrans, NULL);
}

VexecAggTrans *
vexec_aggtrans_window(AggState *aggstate, Aggref *agg, VexecAggTrans **inverse)
{
	int ntrans;

	return setup_transitions(aggstate, list_make1(agg), NIL, aggstate->ss.ps.state,
							 &ntrans, inverse);
}

/* ---------------------------------------------------------------------
 * The kinds
 * ---------------------------------------------------------------------
 */

static void
set_kind(VexecAggTrans *t, VexecAggKind kind, const char *name, Size size)
{
	t->kind = kind;
	t->kindname = name;
	t->statesize = size;
	if (kind == VEXEC_AGG_SUM_NUMERIC || kind == VEXEC_AGG_COMBINE_NUMERIC)
		t->direct_sum = vexec_kernel_permitted(F_NUMERIC_AVG_DESERIALIZE);
	else if (kind == VEXEC_AGG_SUM_INT128 || kind == VEXEC_AGG_COMBINE_INT128)
		t->direct_sum = vexec_kernel_permitted(F_INT8_AVG_DESERIALIZE);
}

/*
 * The vectorized transition for a transition function, where there is one
 * for its argument's type.  Only for a first stage: a combining stage reads
 * states, and calls the combine function.  An internal state whose stage
 * hands it on unserialized stays PostgreSQL's, since nothing but the
 * function's own memory can hold it.
 */
static void choose_minmax(VexecAggTrans *t, Oid fn, Oid argtype);

/* Specialized built-in states assume their original wire format. */
static bool
custom_wire(AggSplit split, Oid serial, Oid deserial)
{
	return (DO_AGGSPLIT_SERIALIZE(split) && serial >= FirstNormalObjectId) ||
		(DO_AGGSPLIT_DESERIALIZE(split) && deserial >= FirstNormalObjectId);
}

/* Match on the aggregate as well as its transition. A user aggregate
 * can reuse the same built-in function with a different initial state. */
static bool
choose_builtin(VexecAggTrans *t, Oid aggfnoid, Oid fn, AggSplit split, Oid argtype)
{
	/* The combine step of bit_and reads the same signed integer type. */
	if ((aggfnoid == F_BIT_AND_INT2 && argtype == INT2OID) ||
		(aggfnoid == F_BIT_AND_INT4 && argtype == INT4OID) ||
		(aggfnoid == F_BIT_AND_INT8 && argtype == INT8OID))
	{
		t->width = argtype == INT2OID ? 2 : argtype == INT4OID ? 4 : 8;
		set_kind(t, VEXEC_AGG_BIT_AND, "bit_and", sizeof(SumIntState));
		return true;
	}
	if (aggfnoid >= FirstNormalObjectId || DO_AGGSPLIT_COMBINE(split) ||
		(DO_AGGSPLIT_SKIPFINAL(split) && !DO_AGGSPLIT_SERIALIZE(split)))
		return false;
	if (fn == F_FLOAT8_REGR_ACCUM && argtype == FLOAT8OID)
	{
		set_kind(t, VEXEC_AGG_REGR, "float regression", sizeof(AggStatePerGroupData));
		t->may_raise = true;
		t->order_dependent = true;
		return true;
	}
	if (fn == F_INT2_ACCUM && argtype == INT2OID)
		t->width = 2;
	else if (fn == F_INT4_ACCUM && argtype == INT4OID)
		t->width = 4;
	else if (fn == F_INT8_ACCUM && argtype == INT8OID)
		t->width = 8;
	else
		return false;

	if (!vexec_kernel_permitted(t->width == 8 ? F_NUMERIC_DESERIALIZE :
								F_NUMERIC_POLY_DESERIALIZE))
		return false;
	set_kind(t, VEXEC_AGG_VAR_INT, "integer moments", sizeof(IntegerMoments));
	return true;
}

/* A combining stage's kind (C1), by the function that created its states. */
static void
choose_combine_kind(VexecAggTrans *t, Oid aggfnoid, Oid transfn, Oid combinefn, Oid transtype,
					Oid collation, AggSplit split, Oid argtype)
{
	switch (transfn)
	{
		case F_INT8INC:
		case F_INT8INC_ANY:
			if (combinefn == F_INT8PL && transtype == INT8OID && argtype == INT8OID)
				set_kind(t, VEXEC_AGG_COMBINE_COUNT, "combine count", sizeof(CountState));
			break;
		case F_INT2_SUM:
		case F_INT4_SUM:
			if (combinefn == F_INT8PL && transtype == INT8OID && argtype == INT8OID)
				set_kind(t, VEXEC_AGG_COMBINE_SUM_INT, "combine sum", sizeof(SumIntState));
			break;
		case F_INT2_AVG_ACCUM:
		case F_INT4_AVG_ACCUM:
			if (combinefn == F_INT4_AVG_COMBINE && transtype == INT8ARRAYOID &&
				argtype == INT8ARRAYOID)
				set_kind(t, VEXEC_AGG_COMBINE_AVG_INT, "combine avg", sizeof(AvgIntState));
			break;
		case F_NUMERIC_AVG_ACCUM:
			if ((aggfnoid == F_SUM_NUMERIC || aggfnoid == F_AVG_NUMERIC) &&
				combinefn == F_NUMERIC_AVG_COMBINE && transtype == INTERNALOID &&
				DO_AGGSPLIT_DESERIALIZE(split) && !DO_AGGSPLIT_SKIPFINAL(split) &&
				argtype == BYTEAOID && vexec_kernel_permitted(F_NUMERIC_AVG_DESERIALIZE))
			{
				set_kind(t, VEXEC_AGG_COMBINE_NUMERIC, "combine numeric sum",
						 sizeof(NumericCombineState));
				t->may_raise = true;
			}
			break;
		case F_INT8_AVG_ACCUM:
			if (combinefn == F_INT8_AVG_COMBINE && transtype == INTERNALOID &&
				DO_AGGSPLIT_DESERIALIZE(split) && argtype == BYTEAOID &&
				(!DO_AGGSPLIT_SKIPFINAL(split) || DO_AGGSPLIT_SERIALIZE(split)))
				set_kind(t, VEXEC_AGG_COMBINE_INT128, "combine int128 sum",
						 sizeof(Int128State));
			break;
		case F_BOOLAND_STATEFUNC:
		case F_BOOLOR_STATEFUNC:
			if (combinefn == transfn && argtype == BOOLOID)
			{
				set_kind(t, VEXEC_AGG_BOOL, transfn == F_BOOLAND_STATEFUNC ?
						 "combine bool_and" : "combine bool_or", sizeof(BoolState));
				t->is_and = transfn == F_BOOLAND_STATEFUNC;
			}
			break;
		case F_TEXT_LARGER:
		case F_TEXT_SMALLER:
			if (combinefn == transfn && (argtype == TEXTOID || argtype == VARCHAROID))
			{
				set_kind(t, VEXEC_AGG_MINMAX_TEXT, transfn == F_TEXT_LARGER ?
						 "combine max" : "combine min", sizeof(MinMaxState));
				t->larger = transfn == F_TEXT_LARGER;
				t->collation = collation;
				t->c_collation = OidIsValid(collation) &&
					pg_newlocale_from_collation(collation)->collate_is_c;
			}
			break;
		default:
			if (combinefn == transfn)
			{
				choose_minmax(t, transfn, argtype);
				if (t->kind == VEXEC_AGG_MINMAX)
					t->kindname = t->larger ? "combine max" : "combine min";
			}
			break;
	}
}

/* The aggregate's transition function, whatever stage runs it. */
static Oid
aggregate_transfn(Oid aggfnoid)
{
	HeapTuple	tup = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(aggfnoid));
	Oid			fn;

	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for aggregate %u", aggfnoid);
	fn = ((Form_pg_aggregate) GETSTRUCT(tup))->aggtransfn;
	ReleaseSysCache(tup);
	return fn;
}

static void
choose_kind(VexecAggTrans *t, Oid fn, Oid transtype, Oid collation, AggSplit split,
			Oid argtype)
{
	if (DO_AGGSPLIT_COMBINE(split))
		return;					/* choose_combine_kind()'s */
	if (transtype == INTERNALOID &&
		DO_AGGSPLIT_SKIPFINAL(split) && !DO_AGGSPLIT_SERIALIZE(split))
		return;

	switch (fn)
	{
		case F_INT8INC:
			set_kind(t, VEXEC_AGG_COUNT_STAR, "count(*)", sizeof(CountState));
			break;
		case F_INT8INC_ANY:
			set_kind(t, VEXEC_AGG_COUNT, "count", sizeof(CountState));
			break;
		case F_INT2_SUM:
		case F_INT4_SUM:
			if (argtype != (fn == F_INT2_SUM ? INT2OID : INT4OID))
				return;
			set_kind(t, VEXEC_AGG_SUM_INT, "sum", sizeof(SumIntState));
			t->width = fn == F_INT2_SUM ? 2 : 4;
			break;
		case F_INT2_AVG_ACCUM:
		case F_INT4_AVG_ACCUM:
			if (argtype != (fn == F_INT2_AVG_ACCUM ? INT2OID : INT4OID))
				return;
			set_kind(t, VEXEC_AGG_AVG_INT, "avg", sizeof(AvgIntState));
			t->width = fn == F_INT2_AVG_ACCUM ? 2 : 4;
			break;
		case F_INT8_AVG_ACCUM:
			if (argtype != INT8OID)
				return;
			set_kind(t, VEXEC_AGG_SUM_INT128, "int128 sum", sizeof(Int128State));
			break;
		case F_NUMERIC_AVG_ACCUM:
			if (argtype != NUMERICOID)
				return;
			set_kind(t, VEXEC_AGG_SUM_NUMERIC, "numeric sum", sizeof(NumericState));
			break;
		case F_FLOAT4PL:
		case F_FLOAT8PL:
			if (argtype != (fn == F_FLOAT4PL ? FLOAT4OID : FLOAT8OID))
				return;
			set_kind(t, VEXEC_AGG_SUM_FLOAT, "float sum", sizeof(FloatSumState));
			t->single = fn == F_FLOAT4PL;
			t->may_raise = true;
			t->order_dependent = true;
			break;
		case F_FLOAT4_ACCUM:
		case F_FLOAT8_ACCUM:
			if (argtype != (fn == F_FLOAT4_ACCUM ? FLOAT4OID : FLOAT8OID))
				return;
			set_kind(t, VEXEC_AGG_ACCUM_FLOAT, "float accum", sizeof(FloatAccumState));
			t->single = fn == F_FLOAT4_ACCUM;
			t->may_raise = true;
			t->order_dependent = true;
			break;
		case F_BOOLAND_STATEFUNC:
		case F_BOOLOR_STATEFUNC:
			if (argtype != BOOLOID)
				return;
			set_kind(t, VEXEC_AGG_BOOL, fn == F_BOOLAND_STATEFUNC ? "bool_and" : "bool_or",
					 sizeof(BoolState));
			t->is_and = fn == F_BOOLAND_STATEFUNC;
			break;
		case F_TEXT_LARGER:
		case F_TEXT_SMALLER:
			if (argtype != TEXTOID && argtype != VARCHAROID)
				return;
			set_kind(t, VEXEC_AGG_MINMAX_TEXT, fn == F_TEXT_LARGER ? "max" : "min",
					 sizeof(MinMaxState));
			t->larger = fn == F_TEXT_LARGER;
			t->collation = collation;
			t->c_collation = OidIsValid(collation) &&
				pg_newlocale_from_collation(collation)->collate_is_c;
			break;
		default:
			choose_minmax(t, fn, argtype);
			break;
	}
}

/* larger and smaller over by-value types, whose states are their values */
static void
choose_minmax(VexecAggTrans *t, Oid fn, Oid argtype)
{
	static const struct
	{
		Oid			larger;
		Oid			smaller;
		Oid			type;
		VexecAggCmp cmp;
		int16		width;
	}			mm[] =
	{
		{F_INT2LARGER, F_INT2SMALLER, INT2OID, VEXEC_CMP_INT, 2},
		{F_INT4LARGER, F_INT4SMALLER, INT4OID, VEXEC_CMP_INT, 4},
		{F_INT8LARGER, F_INT8SMALLER, INT8OID, VEXEC_CMP_INT, 8},
		{F_OIDLARGER, F_OIDSMALLER, OIDOID, VEXEC_CMP_UINT, 4},
		{F_FLOAT4LARGER, F_FLOAT4SMALLER, FLOAT4OID, VEXEC_CMP_FLOAT4, 4},
		{F_FLOAT8LARGER, F_FLOAT8SMALLER, FLOAT8OID, VEXEC_CMP_FLOAT8, 8},
		{F_DATE_LARGER, F_DATE_SMALLER, DATEOID, VEXEC_CMP_INT, 4},
		{F_TIME_LARGER, F_TIME_SMALLER, TIMEOID, VEXEC_CMP_INT, 8},
		{F_TIMESTAMP_LARGER, F_TIMESTAMP_SMALLER, TIMESTAMPOID, VEXEC_CMP_INT, 8},
		{F_TIMESTAMPTZ_LARGER, F_TIMESTAMPTZ_SMALLER, TIMESTAMPTZOID, VEXEC_CMP_INT, 8},
		{F_CASHLARGER, F_CASHSMALLER, MONEYOID, VEXEC_CMP_INT, 8},
	};

	for (int i = 0; i < lengthof(mm); i++)
	{
		if ((fn == mm[i].larger || fn == mm[i].smaller) && argtype == mm[i].type)
		{
			set_kind(t, VEXEC_AGG_MINMAX, fn == mm[i].larger ? "max" : "min",
					 sizeof(MinMaxState));
			t->larger = fn == mm[i].larger;
			t->cmp = mm[i].cmp;
			t->width = mm[i].width;
			break;
		}
	}
}

void
vexec_aggtrans_choose(VexecAggTrans *t, AggSplit split, Oid argtype, int32 argtypmod)
{
	(void) argtypmod;
	if (t->bitmap_nvalues > 0)
	{
		if (argtype != (DO_AGGSPLIT_COMBINE(split) ? BYTEAOID : INT4OID))
			elog(ERROR, "vexec: unexpected bounded distinct input type %u", argtype);
		set_kind(t, VEXEC_AGG_DISTINCT_INT4_RANGE, "bounded integer distinct bitmap", (t->bitmap_nvalues + 7) / 8);
		return;
	}
	if (vexec_integer_distinct(t->aggref, INT2OID))
	{
		if (argtype != (DO_AGGSPLIT_COMBINE(split) ? BYTEAOID : INT2OID))
			elog(ERROR, "vexec: unexpected bitmap distinct input type %u", argtype);
		set_kind(t, VEXEC_AGG_DISTINCT_INT2, "smallint distinct bitmap", sizeof(Int2Distinct));
		return;
	}
	/* Specialized internal states encode a built-in wire format. Preserve
	 * the actual PostgreSQL state for a user serializer or deserializer. */
	if (custom_wire(split, t->pertrans->serialfn_oid, t->pertrans->deserialfn_oid))
		return;
	if (choose_builtin(t, t->aggref->aggfnoid, t->pertrans->transfn_oid, split, argtype))
		return;
	if (DO_AGGSPLIT_COMBINE(split))
		choose_combine_kind(t, t->aggref->aggfnoid, aggregate_transfn(t->aggref->aggfnoid),
							t->pertrans->transfn_oid, t->pertrans->aggtranstype,
							t->pertrans->aggCollation, split, argtype);
	else
		choose_kind(t, t->pertrans->transfn_oid, t->pertrans->aggtranstype,
					t->pertrans->aggCollation, split, argtype);
}

bool
vexec_agg_vectorized(Oid aggfnoid, AggSplit split, Oid argtype, const char **name, int *packed_width)
{
	VexecAggTrans t;
	HeapTuple	tup;
	Form_pg_aggregate aggform;

	memset(&t, 0, sizeof(t));
	t.kind = VEXEC_AGG_FMGR;
	t.kindname = "fmgr";
	tup = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(aggfnoid));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for aggregate %u", aggfnoid);
	aggform = (Form_pg_aggregate) GETSTRUCT(tup);
	if (custom_wire(split, aggform->aggserialfn, aggform->aggdeserialfn))
	{
		ReleaseSysCache(tup);
		if (packed_width)
			*packed_width = -1;
		if (name)
			*name = t.kindname;
		return false;
	}
	if (choose_builtin(&t, aggfnoid, aggform->aggtransfn, split, argtype))
		goto chosen;
	if (DO_AGGSPLIT_COMBINE(split))
	{
		/* its input is the state, serialized where it is internal */
		Oid			statetype = aggform->aggtranstype == INTERNALOID ? BYTEAOID :
			aggform->aggtranstype;

		choose_combine_kind(&t, aggfnoid, aggform->aggtransfn, aggform->aggcombinefn,
							aggform->aggtranstype, InvalidOid, split, statetype);
	}
	else
		choose_kind(&t, aggform->aggtransfn, aggform->aggtranstype, InvalidOid, split, argtype);
chosen:
	ReleaseSysCache(tup);
	if (name)
		*name = t.kindname;
	if (packed_width)
	{
		if (!vexec_aggtrans_packable(&t))
			*packed_width = -1;
		else
			*packed_width = vexec_aggtrans_packs_value(&t) ? 0 : (int) t.statesize;
	}
	return t.kind != VEXEC_AGG_FMGR;
}

/*
 * V8b, for the planners: whether an aggregate of this split over an
 * argument of this type has a state the device keeps (as
 * vexec_aggtrans_device_aggs() maps the transition the node would choose).
 */
bool
vexec_agg_device_ok(Oid aggfnoid, AggSplit split, Oid argtype, int32 argtypmod, Oid collation, bool fast)
{
	VexecAggTrans t;
	HeapTuple	tup;
	Form_pg_aggregate aggform;
	VexecDevAgg aggs[VEXEC_AGGTRANS_DEVICE_MAX];
	int			devtype = VEXEC_DEV_NONE;

	if (DO_AGGSPLIT_COMBINE(split))
		return false;
	memset(&t, 0, sizeof(t));
	t.kind = VEXEC_AGG_FMGR;
	t.kindname = "fmgr";
	t.share = -1;
	tup = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(aggfnoid));
	if (!HeapTupleIsValid(tup))
		return false;
	aggform = (Form_pg_aggregate) GETSTRUCT(tup);
	if (!custom_wire(split, aggform->aggserialfn, aggform->aggdeserialfn))
		choose_kind(&t, aggform->aggtransfn, aggform->aggtranstype, collation, split, argtype);
	t.user_combine = OidIsValid(aggform->aggcombinefn) && aggform->aggcombinefn >= FirstNormalObjectId;
	ReleaseSysCache(tup);
	if (OidIsValid(argtype))
	{
		int16		scale;

		devtype = vexec_dev_type_of(vexec_type_make(argtype, argtypmod, InvalidOid), &scale);
	}
	return t.kind != VEXEC_AGG_FMGR && vexec_aggtrans_device_aggs(&t, devtype, fast, aggs) >= 0;
}

/*
 * W17 (§3.28), for the planners: whether an aggregate of this split over an
 * argument of this type has its result in one device aggregate's value, as
 * vexec_aggtrans_device_rank() has it of the transition the node would
 * choose -- a count, an integer's sum, a minimum or maximum, bool_and or
 * bool_or, with no final function -- so that a HAVING over it is the
 * device's to apply to its answer's groups.
 */
bool
vexec_agg_device_result(Oid aggfnoid, AggSplit split, Oid argtype, int32 argtypmod, Oid collation, bool fast)
{
	VexecAggTrans t;
	HeapTuple	tup;
	Form_pg_aggregate aggform;
	VexecDevAgg aggs[VEXEC_AGGTRANS_DEVICE_MAX];
	int			devtype = VEXEC_DEV_NONE;
	bool		final;

	if (DO_AGGSPLIT_COMBINE(split))
		return false;
	memset(&t, 0, sizeof(t));
	t.kind = VEXEC_AGG_FMGR;
	t.kindname = "fmgr";
	t.share = -1;
	tup = SearchSysCache1(AGGFNOID, ObjectIdGetDatum(aggfnoid));
	if (!HeapTupleIsValid(tup))
		return false;
	aggform = (Form_pg_aggregate) GETSTRUCT(tup);
	if (!custom_wire(split, aggform->aggserialfn, aggform->aggdeserialfn))
		choose_kind(&t, aggform->aggtransfn, aggform->aggtranstype, collation, split, argtype);
	t.user_combine = OidIsValid(aggform->aggcombinefn) && aggform->aggcombinefn >= FirstNormalObjectId;
	final = OidIsValid(aggform->aggfinalfn);
	ReleaseSysCache(tup);
	if (OidIsValid(argtype))
	{
		int16		scale;

		devtype = vexec_dev_type_of(vexec_type_make(argtype, argtypmod, InvalidOid), &scale);
	}
	if (t.kind == VEXEC_AGG_FMGR || vexec_aggtrans_device_aggs(&t, devtype, fast, aggs) != 1)
		return false;
	switch (t.kind)
	{
		case VEXEC_AGG_COUNT_STAR:
		case VEXEC_AGG_COUNT:
		case VEXEC_AGG_SUM_INT:
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_MINMAX_TEXT:
		case VEXEC_AGG_BOOL:
			return !final;
		default:
			return false;
	}
}

/*
 * SUM(x + k), int4_sum over int2 x and an int4 constant k with which no x
 * overflows int4 (vecagg.c): its state is SUM(x) and COUNT(x), shared by
 * every such sum over the same x.  sum(x + k) over n values is sum(x) +
 * n * k, and the same bits where int4_sum's int64 wraps, since a sum modulo
 * 2^64 is the same however it is grouped.
 */
void
vexec_aggtrans_set_offset(VexecAggTrans *t, int64 offset, int share)
{
	t->offset = offset;
	t->share = share;
	set_kind(t, VEXEC_AGG_SUM_OFFSET, "sum of x + k", share >= 0 ? 0 : sizeof(OffsetState));
}

void
vexec_aggtrans_name(VexecAggTrans *t, StringInfo buf)
{
	appendStringInfoString(buf, t->kindname);
	if (t->kind == VEXEC_AGG_DISTINCT_INT4_RANGE)
		appendStringInfo(buf, " (%zu bytes)", t->statesize);
}

/* ---------------------------------------------------------------------
 * Groups' states: initial values
 * ---------------------------------------------------------------------
 */

void
vexec_aggtrans_init(VexecAggTrans *t, AggState *aggstate, void *state)
{
	if (t->kind == VEXEC_AGG_FMGR || t->kind == VEXEC_AGG_REGR)
	{
		AggStatePerTrans pertrans = t->pertrans;
		AggStatePerGroup pergroup = (AggStatePerGroup) state;

		/* initialize_aggregate() (nodeAgg.c:581-660) */
		if (pertrans->initValueIsNull)
			pergroup->transValue = pertrans->initValue;
		else
		{
			MemoryContext old = MemoryContextSwitchTo(aggstate->curaggcontext->ecxt_per_tuple_memory);

			pergroup->transValue = datumCopy(pertrans->initValue, pertrans->transtypeByVal,
											 pertrans->transtypeLen);
			MemoryContextSwitchTo(old);
		}
		pergroup->transValueIsNull = pertrans->initValueIsNull;
		pergroup->noTransValue = pertrans->initValueIsNull;
		return;
	}
	memset(state, 0, t->statesize);
}

/* ---------------------------------------------------------------------
 * One row: through fmgr, or a kind's own step
 * ---------------------------------------------------------------------
 */

/* The caller applies strictness to the wire value before invoking this.
 * The second SQL argument is non-NULL and contains a null C pointer. */
NullableDatum
vexec_agg_deserialize(AggState *aggstate, AggStatePerTrans pt, NullableDatum wire)
{
	FunctionCallInfo ds = pt->deserialfn_fcinfo;
	MemoryContext old;
	NullableDatum result;

	ds->args[0] = wire;
	ds->args[1] = (NullableDatum) {PointerGetDatum(NULL), false};
	ds->isnull = false;
	old = MemoryContextSwitchTo(aggstate->tmpcontext->ecxt_per_tuple_memory);
	result.value = FunctionCallInvoke(ds);
	result.isnull = ds->isnull;
	MemoryContextSwitchTo(old);
	return result;
}

/*
 * A transition through fmgr, as the steps ExecBuildAggTrans() emits for an
 * aggregate without ORDER BY or DISTINCT run it (execExpr.c:3700-3960,
 * execExprInterp.c:2185-2300): the deserialization a combining stage asks
 * for, the strict input check, the first input as the state of a strict
 * function with no initial value, and the by-reference state copied into
 * the group's memory.
 */
static void
fmgr_advance(VexecAggTrans *t, AggState *aggstate, AggStatePerGroup pergroup,
			 const Datum *args, const bool *nulls)
{
	AggStatePerTrans pertrans = t->pertrans;
	FunctionCallInfo fcinfo = pertrans->transfn_fcinfo;
	int			n = pertrans->numTransInputs;
	MemoryContext old;
	int			i;

	for (i = 0; i < n; i++)
	{
		fcinfo->args[i + 1].value = args[i];
		fcinfo->args[i + 1].isnull = nulls[i];
	}

	if (OidIsValid(pertrans->deserialfn_oid))
	{
		if (pertrans->deserialfn.fn_strict && nulls[0])
			return;
		fcinfo->args[1] = vexec_agg_deserialize(aggstate, pertrans, fcinfo->args[1]);
	}

	if (pertrans->transfn.fn_strict)
	{
		for (i = 0; i < n; i++)
			if (fcinfo->args[i + 1].isnull)
				return;
		if (pergroup->noTransValue)
		{
			/* ExecAggInitGroup(): the input becomes the state */
			old = MemoryContextSwitchTo(aggstate->curaggcontext->ecxt_per_tuple_memory);
			pergroup->transValue = datumCopy(fcinfo->args[1].value,
											 pertrans->transtypeByVal,
											 pertrans->transtypeLen);
			pergroup->transValueIsNull = false;
			pergroup->noTransValue = false;
			MemoryContextSwitchTo(old);
			return;
		}
		if (pergroup->transValueIsNull)
			return;
	}

	/* Count actual scalar dispatches, after strictness and first-value checks. */
	if (unlikely(t->scalar_calls != NULL))
		(*t->scalar_calls)++;
	vexec_agg_invoke(aggstate, pertrans, pergroup, fcinfo);
}

/* Both entry points return the ordinary PostgreSQL transition state. */
void
vexec_agg_invoke(AggState *aggstate, AggStatePerTrans pertrans,
				 AggStatePerGroup pergroup, FunctionCallInfo fcinfo)
{
	MemoryContext old;
	Datum		newVal;

	aggstate->curpertrans = pertrans;
	aggstate->current_set = 0;
	old = MemoryContextSwitchTo(aggstate->tmpcontext->ecxt_per_tuple_memory);
	fcinfo->args[0].value = pergroup->transValue;
	fcinfo->args[0].isnull = pergroup->transValueIsNull;
	fcinfo->isnull = false;
	newVal = FunctionCallInvoke(fcinfo);
	vexec_agg_store(aggstate, pertrans, pergroup, newVal, fcinfo->isnull);
	MemoryContextSwitchTo(old);
	aggstate->curpertrans = NULL;
}

/* PostgreSQL's state ownership rules for scalar, array and vector SFUNCs. */
void
vexec_agg_store(AggState *aggstate, AggStatePerTrans pertrans,
				AggStatePerGroup pergroup, Datum newVal, bool isnull)
{
	if (!pertrans->transtypeByVal &&
		DatumGetPointer(newVal) != DatumGetPointer(pergroup->transValue))
	{
		MemoryContext old = CurrentMemoryContext;

		newVal = ExecAggCopyTransValue(aggstate, pertrans, newVal, isnull,
									   pergroup->transValue, pergroup->transValueIsNull);
		MemoryContextSwitchTo(old);
	}
	pergroup->transValue = newVal;
	pergroup->transValueIsNull = isnull;
}

static inline int64
wrap_add64(int64 a, int64 b)
{
	return (int64) ((uint64) a + (uint64) b);
}

static void count_add(CountState *s, int64 k);

static void
count_one(CountState *s)
{
	if (unlikely(pg_add_s64_overflow(s->n, 1, &s->n)))
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("bigint out of range")));
}

/* float8_accum()'s step (PG19:src/backend/utils/adt/float.c:3090-3168). */
static inline void
accum_float(FloatAccumState *s, float8 newval)
{
	float8		N = s->n;
	float8		Sx = s->sx;
	float8		Sxx = s->sxx;
	float8		tmp;

	N += 1.0;
	Sx += newval;
	if (s->n > 0.0)
	{
		tmp = newval * N - Sx;
		Sxx += tmp * tmp / (N * s->n);
		if (isinf(Sx) || isinf(Sxx))
		{
			if (!isinf(s->sx) && !isinf(newval))
				float_overflow_error();
			Sxx = get_float8_nan();
		}
	}
	else
	{
		if (isnan(newval) || isinf(newval))
			Sxx = get_float8_nan();
	}
	s->n = N;
	s->sx = Sx;
	s->sxx = Sxx;
}

static inline void
sum_float(VexecAggTrans *t, FloatSumState *s, float8 v)
{
	if (!s->any)
	{
		s->sum = v;
		s->any = true;
	}
	else if (t->single)
		s->sum = (float8) float4_pl((float4) s->sum, (float4) v);
	else
		s->sum = float8_pl(s->sum, v);
}

/* Whether the new value replaces the state: the type's larger or smaller. */
static inline bool
minmax_takes(const VexecAggTrans *t, Datum state, Datum value)
{
	switch (t->cmp)
	{
		case VEXEC_CMP_INT:
			{
				int64		a,
							b;

				if (t->width == 2)
				{
					a = DatumGetInt16(state);
					b = DatumGetInt16(value);
				}
				else if (t->width == 4)
				{
					a = DatumGetInt32(state);
					b = DatumGetInt32(value);
				}
				else
				{
					a = DatumGetInt64(state);
					b = DatumGetInt64(value);
				}
				/* larger keeps the state where state > new; smaller where < */
				return t->larger ? !(a > b) : !(a < b);
			}
		case VEXEC_CMP_UINT:
			{
				Oid			a = DatumGetObjectId(state);
				Oid			b = DatumGetObjectId(value);

				return t->larger ? !(a > b) : !(a < b);
			}
		case VEXEC_CMP_FLOAT4:
			{
				float4		a = DatumGetFloat4(state);
				float4		b = DatumGetFloat4(value);

				return t->larger ? !float4_gt(a, b) : !float4_lt(a, b);
			}
		case VEXEC_CMP_FLOAT8:
			{
				float8		a = DatumGetFloat8(state);
				float8		b = DatumGetFloat8(value);

				return t->larger ? !float8_gt(a, b) : !float8_lt(a, b);
			}
	}
	return false;
}

/* A text value's bytes, detoasted into the current context when it must be. */
static void
text_bytes(Datum d, const char **p, int *len)
{
	varlena    *vl = (varlena *) DatumGetPointer(d);

	if (VARATT_IS_EXTENDED(vl))
		vl = pg_detoast_datum_packed(vl);
	*p = VARDATA_ANY(vl);
	*len = VARSIZE_ANY_EXHDR(vl);
}

/* varstr_cmp() under C: the bytes, then the length. */
static inline int
text_cmp_c(const char *a, int alen, const char *b, int blen)
{
	int			c = memcmp(a, b, Min(alen, blen));

	if (c == 0 && alen != blen)
		c = alen < blen ? -1 : 1;
	return c;
}

/*
 * text_larger() and text_smaller(): the state stays where it compares
 * above (below) the new value, which takes ties.  A tie between the same
 * bytes changes nothing to keep.
 */
static void
minmax_text(VexecAggTrans *t, AggState *aggstate, MinMaxState *s, const char *p, int len)
{
	const char *sp;
	int			slen;
	int			c;
	MemoryContext old;
	text	   *copy;

	if (s->any)
	{
		text_bytes(s->value, &sp, &slen);
		if (t->c_collation)
			c = text_cmp_c(sp, slen, p, len);
		else
			c = varstr_cmp(sp, slen, p, len, t->collation);
		if (t->larger ? c > 0 : c < 0)
			return;
		if (c == 0 && slen == len && memcmp(sp, p, len) == 0)
			return;
	}
	old = MemoryContextSwitchTo(aggstate->curaggcontext->ecxt_per_tuple_memory);
	copy = (text *) palloc(VARHDRSZ + len);
	SET_VARSIZE(copy, VARHDRSZ + len);
	memcpy(VARDATA(copy), p, len);
	MemoryContextSwitchTo(old);
	if (s->any)
		pfree(DatumGetPointer(s->value));
	s->value = PointerGetDatum(copy);
	s->any = true;
}

/* ---- numeric ---- */

static const int128 pow10_tab[] = {
	1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000,
	(int128) 10000000000LL, (int128) 100000000000LL, (int128) 1000000000000LL,
	(int128) 10000000000000LL, (int128) 100000000000000LL, (int128) 1000000000000000LL,
	(int128) 10000000000000000LL, (int128) 100000000000000000LL,
	(int128) 1000000000000000000LL,
};

/* 10^n, 0 <= n <= 38 */
static int128
pow10_128(int n)
{
	int128		r = 1;

	while (n > 18)
	{
		r *= pow10_tab[18];
		n -= 18;
	}
	return r * pow10_tab[n];
}

/* What the int128 cannot hold goes to the overflow numeric. */
static void
numeric_overflow_add(AggState *aggstate, NumericState *s, Datum num)
{
	MemoryContext old;
	Datum		sum;

	if (s->overflow == (Datum) 0)
		sum = num;
	else
		sum = DirectFunctionCall2(numeric_add, s->overflow, num);
	old = MemoryContextSwitchTo(aggstate->curaggcontext->ecxt_per_tuple_memory);
	sum = datumCopy(sum, false, -1);
	MemoryContextSwitchTo(old);
	if (s->overflow != (Datum) 0)
		pfree(DatumGetPointer(s->overflow));
	s->overflow = sum;
}

/* The int128 accumulator into the overflow numeric, emptied. */
static void
numeric_spill_acc(AggState *aggstate, NumericState *s)
{
	if (s->sum != 0)
		numeric_overflow_add(aggstate, s,
							 vexec_scaled_to_numeric(NULL, s->sum, s->accscale));
	s->sum = 0;
}

/* A finite value x / 10^scale into the accumulator. */
static void
numeric_add_scaled(AggState *aggstate, NumericState *s, int128 x, int scale)
{
	int128		r;

	if (scale > s->accscale)
	{
		/* the accumulator moves to the larger scale */
		if (s->sum != 0 &&
			__builtin_mul_overflow(s->sum, pow10_128(scale - s->accscale), &r))
			numeric_spill_acc(aggstate, s);
		else
			s->sum = s->sum != 0 ? r : 0;
		s->accscale = scale;
	}
	else if (scale < s->accscale)
	{
		if (__builtin_mul_overflow(x, pow10_128(s->accscale - scale), &r))
		{
			numeric_overflow_add(aggstate, s, vexec_scaled_to_numeric(NULL, x, scale));
			return;
		}
		x = r;
	}
	if (__builtin_add_overflow(s->sum, x, &r))
	{
		numeric_spill_acc(aggstate, s);
		r = x;
	}
	s->sum = r;
}

/* do_numeric_accum()'s counts (numeric.c): the display scales, N. */
static inline void
numeric_count(NumericState *s, int dscale, int64 k)
{
	if (dscale > s->maxscale)
	{
		s->maxscale = dscale;
		s->maxscalecount = k;
	}
	else if (dscale == s->maxscale)
		s->maxscalecount += k;
	s->n += k;
}

/* One numeric value, as do_numeric_accum() takes it. */
static void
numeric_accum_datum(AggState *aggstate, NumericState *s, Datum d)
{
	VexecNumericParts parts;
	int128		x;

	if (!vexec_numeric_parts(d, &parts))
	{
		if (parts.special == VEXEC_NUMERIC_PINF)
			s->pinf++;
		else if (parts.special == VEXEC_NUMERIC_NINF)
			s->ninf++;
		else
			s->nan++;
		return;
	}
	numeric_count(s, parts.dscale, 1);
	if (parts.dscale <= 38 && vexec_numeric_to_scaled(d, parts.dscale, 38, 16, &x))
		numeric_add_scaled(aggstate, s, x, parts.dscale);
	else
		numeric_overflow_add(aggstate, s, d);
}

/* int8pl's addition of two partial states: its overflow error kept */
static inline int64
add_states(int64 a, int64 b)
{
	int64		r;

	if (unlikely(pg_add_s64_overflow(a, b, &r)))
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("bigint out of range")));
	return r;
}

/*
 * avg's partial state, an int8[2] {count, sum}, from its bytes after the
 * varlena header -- the same in a short header and a long one -- as
 * int4_avg_combine() checks and reads it (PG19:src/backend/utils/adt/
 * numeric.c:6511-6540).
 */
static void
avg_state_values(const char *p, Size len, int64 *count, int64 *sum)
{
	const Size	data = ARR_OVERHEAD_NONULLS(1) - VARHDRSZ;
	int32		dataoffset;

	memcpy(&dataoffset, p + sizeof(int32), sizeof(int32));
	if (len != data + 2 * sizeof(int64) || dataoffset != 0)
		elog(ERROR, "expected 2-element int8 array");
	memcpy(count, p + data, sizeof(int64));
	memcpy(sum, p + data + sizeof(int64), sizeof(int64));
}

/*
 * int8_avg_serialize()'s bytes -- N, then sumX's high and low halves, in
 * network order -- as int8_avg_deserialize() reads them (numeric.c:5797-5857).
 */
static void
int128_state_values(const char *p, Size len, int64 *n, int128 *sum)
{
	uint64		w[3];

	if (len != sizeof(w))
		elog(ERROR, "vexec: a serialized bigint sum of %zu bytes", len);
	memcpy(w, p, sizeof(w));
	*n = (int64) pg_ntoh64(w[0]);
	*sum = (int128) ((uint128) pg_ntoh64(w[1]) << 64 | (uint128) pg_ntoh64(w[2]));
}

/* A partial state's bytes into a combining kind's state (C1). */
static void
combine_bytes(VexecAggTrans *t, void *state, const char *p, Size len)
{
	if (t->kind == VEXEC_AGG_COMBINE_AVG_INT)
	{
		AvgIntState *s = state;
		int64		count;
		int64		sum;

		avg_state_values(p, len, &count, &sum);
		/* int4_avg_combine() adds them unchecked */
		s->count = wrap_add64(s->count, count);
		s->sum = wrap_add64(s->sum, sum);
	}
	else
	{
		Int128State *s = state;
		int64		n;
		int128		sum;

		int128_state_values(p, len, &n, &sum);
		s->called = true;
		if (n > 0)
		{
			s->n += n;
			s->sum += sum;
		}
	}
}

/*
 * Read numeric_avg_serialize()'s N, NumericVar and counts (see
 * numeric_serialized below). Accept only finite states where every input
 * has the same scale. Four base-10000 digits and up to two extra decimal
 * zeros fit in int64. Do not modify the group before all checks pass.
 */
static bool
combine_numeric_small(NumericState *s, char *p, Size len)
{
	StringInfoData buf;
	int64		n;
	int			ndigits;
	int			weight;
	int			sign;
	int			scale;
	int			exponent;
	int64		value = 0;
	int128		sum;

	/* Five int64 counts and five int32 fields surround the digit array. */
	const Size	fixed = 5 * sizeof(int64) + 5 * sizeof(int32);

	if (len < fixed || len > fixed + 4 * sizeof(int16))
		return false;
	initReadOnlyStringInfo(&buf, p, len);
	n = pq_getmsgint64(&buf);
	ndigits = pq_getmsgint(&buf, 4);
	weight = pq_getmsgint(&buf, 4);
	sign = pq_getmsgint(&buf, 4);
	scale = pq_getmsgint(&buf, 4);
	if (n <= 0 || n > PG_INT64_MAX - s->n ||
		ndigits < 0 || ndigits > 4 || len != fixed + sizeof(int16) * ndigits ||
		weight < -10 || weight > 4 || (sign != 0 && sign != 0x4000) ||
		scale < 0 || scale > 38 || (s->called && scale != s->accscale))
		return false;
	for (int i = 0; i < ndigits; i++)
	{
		int			digit = pq_getmsgint(&buf, 2);

		if (digit >= 10000)
			return false;
		value = value * 10000 + digit;
	}
	if (pq_getmsgint(&buf, 4) != scale || pq_getmsgint64(&buf) != n ||
		pq_getmsgint64(&buf) || pq_getmsgint64(&buf) || pq_getmsgint64(&buf))
		return false;
	exponent = 4 * (weight - ndigits + 1) + scale;
	if (value != 0)
	{
		if (exponent < -3 || exponent > 2)
			return false;
		if (exponent < 0)
		{
			int64		divisor = (int64) pow10_tab[-exponent];

			if (value % divisor)
				return false;
			value /= divisor;
		}
		else
			value *= (int64) pow10_tab[exponent];
	}
	if (__builtin_add_overflow(s->sum, sign ? -value : value, &sum))
		return false;
	s->sum = sum;
	s->accscale = scale;
	s->called = true;
	numeric_count(s, scale, n);
	return true;
}

/* Hand this group back to the ordinary combine function on a mixed scale,
 * special value, or large sum. Replay the exact accumulated state once. */
static void
combine_numeric(VexecAggTrans *t, AggState *aggstate, NumericCombineState *s, Datum d)
{
	bool		isnull = false;

	if (!s->fallback)
	{
		bytea	   *b = DatumGetByteaPP(d);

		if (combine_numeric_small(&s->finite, VARDATA_ANY(b), VARSIZE_ANY_EXHDR(b)))
			return;
		s->fallback = true;
		s->pg.transValueIsNull = s->pg.noTransValue = true;
		if (s->finite.called)
		{
			Datum		prior = PointerGetDatum(numeric_serialized(&s->finite));

			fmgr_advance(t, aggstate, &s->pg, &prior, &isnull);
		}
	}
	fmgr_advance(t, aggstate, &s->pg, &d, &isnull);
}

static inline void
integer_moment(AggState *aggstate, IntegerMoments *s, int64 x)
{
	int128		square = (int128) x * x;
	int128		total;

	s->n++;
	s->sum += x;
	if (unlikely(__builtin_add_overflow(s->squares.sum, square, &total)))
	{
		numeric_spill_acc(aggstate, &s->squares);
		total = square;
	}
	s->squares.sum = total;
}

static inline void
and_integer(SumIntState *s, int64 value)
{
	s->sum = s->any ? s->sum & value : value;
	s->any = true;
}

void
vexec_aggtrans_advance(VexecAggTrans *t, AggState *aggstate, void *state,
					   const Datum *args, const bool *nulls)
{
	switch (t->kind)
	{
		case VEXEC_AGG_COMBINE_NUMERIC:
			if (!nulls[0])
				combine_numeric(t, aggstate, state, args[0]);
			break;
		case VEXEC_AGG_REGR:
		case VEXEC_AGG_FMGR:
			fmgr_advance(t, aggstate, (AggStatePerGroup) state, args, nulls);
			break;
		case VEXEC_AGG_DISTINCT_INT4_RANGE:
			if (!nulls[0])
			{
				if (DO_AGGSPLIT_COMBINE(t->aggref->aggsplit))
				{
					bytea	   *partial = DatumGetByteaPP(args[0]);
					const uint8 *src = (const uint8 *) VARDATA_ANY(partial);

					if (VARSIZE_ANY_EXHDR(partial) != t->statesize)
						elog(ERROR, "vexec: wrong size for partial integer distinct bitmap");
					for (Size i = 0; i < t->statesize; i++)
						((uint8 *) state)[i] |= src[i];
				}
				else
					range_distinct_add(t, state, DatumGetInt32(args[0]));
			}
			break;
		case VEXEC_AGG_DISTINCT_INT2:
			if (!nulls[0])
			{
				if (DO_AGGSPLIT_COMBINE(t->aggref->aggsplit))
				{
					distinct_union(t, aggstate, state, DatumGetByteaPP(args[0]));
				}
				else
					distinct_add(t, aggstate, state, (uint16) DatumGetInt16(args[0]));
			}
			break;
		case VEXEC_AGG_COUNT_STAR:
			count_one((CountState *) state);
			break;
		case VEXEC_AGG_COUNT:
			if (!nulls[0])
				count_one((CountState *) state);
			break;
		case VEXEC_AGG_VAR_INT:
			((IntegerMoments *) state)->called = true;
			if (!nulls[0])
				integer_moment(aggstate, state, t->width == 2 ? DatumGetInt16(args[0]) :
							   t->width == 4 ? DatumGetInt32(args[0]) : DatumGetInt64(args[0]));
			break;
		case VEXEC_AGG_BIT_AND:
			if (!nulls[0])
				and_integer(state, t->width == 2 ? DatumGetInt16(args[0]) :
							t->width == 4 ? DatumGetInt32(args[0]) : DatumGetInt64(args[0]));
			break;
		case VEXEC_AGG_SUM_INT:
			if (!nulls[0])
			{
				SumIntState *s = state;
				int64		v = t->width == 2 ? DatumGetInt16(args[0]) : DatumGetInt32(args[0]);

				s->sum = s->any ? wrap_add64(s->sum, v) : v;
				s->any = true;
			}
			break;
		case VEXEC_AGG_AVG_INT:
			if (!nulls[0])
			{
				AvgIntState *s = state;
				int64		v = t->width == 2 ? DatumGetInt16(args[0]) : DatumGetInt32(args[0]);

				s->count++;
				s->sum = wrap_add64(s->sum, v);
			}
			break;
		case VEXEC_AGG_SUM_INT128:
			{
				Int128State *s = state;

				s->called = true;
				if (!nulls[0])
				{
					s->n++;
					s->sum += DatumGetInt64(args[0]);
				}
			}
			break;
		case VEXEC_AGG_SUM_NUMERIC:
			{
				NumericState *s = state;

				s->called = true;
				if (!nulls[0])
					numeric_accum_datum(aggstate, s, args[0]);
			}
			break;
		case VEXEC_AGG_SUM_FLOAT:
			if (!nulls[0])
				sum_float(t, (FloatSumState *) state,
						  t->single ? (float8) DatumGetFloat4(args[0]) : DatumGetFloat8(args[0]));
			break;
		case VEXEC_AGG_ACCUM_FLOAT:
			if (!nulls[0])
				accum_float((FloatAccumState *) state,
							t->single ? (float8) DatumGetFloat4(args[0]) : DatumGetFloat8(args[0]));
			break;
		case VEXEC_AGG_MINMAX:
			if (!nulls[0])
			{
				MinMaxState *s = state;

				if (!s->any || minmax_takes(t, s->value, args[0]))
				{
					s->value = args[0];
					s->any = true;
				}
			}
			break;
		case VEXEC_AGG_MINMAX_TEXT:
			if (!nulls[0])
			{
				const char *p;
				int			len;

				text_bytes(args[0], &p, &len);
				minmax_text(t, aggstate, (MinMaxState *) state, p, len);
			}
			break;
		case VEXEC_AGG_BOOL:
			if (!nulls[0])
			{
				BoolState *s = state;
				bool		v = DatumGetBool(args[0]);

				if (!s->any)
					s->value = v;
				else
					s->value = t->is_and ? (s->value && v) : (s->value || v);
				s->any = true;
			}
			break;
		case VEXEC_AGG_SUM_OFFSET:
			if (!nulls[0] && t->share < 0)
			{
				OffsetState *s = state;

				s->sum = wrap_add64(s->sum, DatumGetInt16(args[0]));
				s->count++;
			}
			break;
		case VEXEC_AGG_COMBINE_COUNT:
			if (!nulls[0])
				count_add((CountState *) state, DatumGetInt64(args[0]));
			break;
		case VEXEC_AGG_COMBINE_SUM_INT:
			if (!nulls[0])
			{
				SumIntState *s = state;

				s->sum = s->any ? add_states(s->sum, DatumGetInt64(args[0])) :
					DatumGetInt64(args[0]);
				s->any = true;
			}
			break;
		case VEXEC_AGG_COMBINE_AVG_INT:
		case VEXEC_AGG_COMBINE_INT128:
			if (!nulls[0])
			{
				varlena    *vl = (varlena *) DatumGetPointer(args[0]);

				if (VARATT_IS_EXTENDED(vl) && !VARATT_IS_SHORT(vl))
					vl = pg_detoast_datum_packed(vl);
				combine_bytes(t, state, VARDATA_ANY(vl), VARSIZE_ANY_EXHDR(vl));
			}
			break;
	}
}

/* ---------------------------------------------------------------------
 * A batch
 * ---------------------------------------------------------------------
 */

/*
 * The rows a transition takes: those asked for whose FILTER is true.  A
 * NULL filter is no FILTER.
 */
static uint64 *
filtered_rows(VexecBatch *work, const uint64 *rows, int nrows, VexecVec *filter)
{
	uint64	   *out = vexec_bitmap_alloc(work, nrows, false);

	memcpy(out, rows, sizeof(uint64) * VEXEC_WORDS(nrows));
	if (filter == NULL)
		return out;
	/* Comparisons already produced a truth bitmap. Keep only selected
	 * rows where the predicate is both valid and true. */
	if (filter->encoding == VEXEC_FLAT && filter->shape.layout == VEXEC_BIT_BOOL)
	{
		const uint64 *truth = filter->values;

		for (int w = 0; w < VEXEC_WORDS(nrows); w++)
		{
			out[w] &= truth[w];
			if (filter->validity)
				out[w] &= filter->validity[w];
		}
		return out;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		bool		isnull;
		Datum		d = vexec_vec_datum(work, filter, i, &isnull);

		if (isnull || !DatumGetBool(d))
			vexec_bit_clear(out, i);
	}
	return out;
}

/* Rows whose argument is not NULL, for a strict transition. */
static void
drop_nulls(uint64 *rows, int nrows, const VexecVec *arg)
{
	int			w;

	if (arg->encoding == VEXEC_CONST)
	{
		if (vexec_vec_isnull(arg, 0))
			memset(rows, 0, sizeof(uint64) * VEXEC_WORDS(nrows));
		return;
	}
	if (arg->validity == NULL)
		return;
	for (w = 0; w < VEXEC_WORDS(nrows); w++)
		rows[w] &= arg->validity[w];
}

/*
 * The argument flat, in the shape the loops read: the type's PostgreSQL
 * shape, a dictionary expanded and Arrow's epochs moved to PostgreSQL's.
 * NULL where it cannot be: the loop reads Datums then.
 */
static VexecVec *
flat_arg(VexecBatch *work, VexecVec *arg, bool scaled_ok)
{
	VexecVec   *c;
	VexecShape	want;

	if (arg->encoding != VEXEC_FLAT)
		return NULL;			/* a constant or a dictionary: by Datum */
	c = vexec_batch_alloc(work, sizeof(VexecVec));
	*c = *arg;
	if (scaled_ok && c->shape.layout == VEXEC_SCALED)
		return c;
	vexec_type_build_shape(c->type, &want);
	if (!vexec_shape_equal(&c->shape, &want) && !vexec_vec_convert(work, c, &want))
		return NULL;
	return c;
}

#define STATE(T)	((T *) (groups ? groups[i] + off : plain))

/*
 * One constant and a nonempty selection, all for the same state. Repeating
 * an extremum or a boolean input has the effect of one transition. For
 * integer totals the product fits in the accumulator for a single batch.
 * Floating sums must still round and check for overflow at every step.
 */
static bool
plain_constant(VexecAggTrans *t, AggState *aggstate, VexecBatch *work,
			   void *state, const uint64 *rows, int nrows, const VexecVec *arg)
{
	bool		isnull;
	Datum		d;
	int64		n;
	int64		x;

	switch (t->kind)
	{
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_MINMAX_TEXT:
		case VEXEC_AGG_BOOL:
			d = vexec_vec_datum(work, arg, 0, &isnull);
			vexec_aggtrans_advance(t, aggstate, state, &d, &isnull);
			return true;
		case VEXEC_AGG_SUM_INT:
		case VEXEC_AGG_AVG_INT:
		case VEXEC_AGG_SUM_INT128:
			break;
		default:
			return false;
	}

	/* int8_avg_accum initializes its state even on a NULL input. */
	if (t->kind == VEXEC_AGG_SUM_INT128)
		((Int128State *) state)->called = true;
	d = vexec_vec_datum(work, arg, 0, &isnull);
	if (isnull)
		return true;
	n = vexec_bits_count(rows, nrows);
	if (t->kind == VEXEC_AGG_SUM_INT128)
	{
		Int128State *s = state;

		s->n += n;
		s->sum += (int128) DatumGetInt64(d) * n;
		return true;
	}
	x = t->width == 2 ? DatumGetInt16(d) : DatumGetInt32(d);
	if (t->kind == VEXEC_AGG_SUM_INT)
	{
		SumIntState *s = state;

		s->sum = wrap_add64(s->sum, x * n);
		s->any = true;
	}
	else
	{
		AvgIntState *s = state;

		s->count += n;
		s->sum = wrap_add64(s->sum, x * n);
	}
	return true;
}

/* Through the kind's one-row step, a Datum at a time. */
static void
batch_by_datum(VexecAggTrans *t, AggState *aggstate, VexecBatch *work, char **groups,
			   Size off, char *plain, const uint64 *rows, int nrows, VexecVec *arg)
{
	if (groups == NULL && arg && arg->encoding == VEXEC_CONST &&
		vexec_bits_any(rows, nrows) &&
		plain_constant(t, aggstate, work, plain, rows, nrows, arg))
		return;

	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		Datum		d = (Datum) 0;
		bool		isnull = true;

		if (arg != NULL)
			d = vexec_vec_datum(work, arg, i, &isnull);
		vexec_aggtrans_advance(t, aggstate, STATE(void), &d, &isnull);
	}
}

void
vexec_aggtrans_count_overflow(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
			 errmsg("bigint out of range")));
}

static void
batch_count(char **groups, Size off, char *plain, const uint64 *rows, int nrows)
{
	if (groups == NULL)
	{
		CountState *s = (CountState *) plain;
		int64		k = vexec_bits_count(rows, nrows);

		if (unlikely(pg_add_s64_overflow(s->n, k, &s->n)))
			ereport(ERROR,
					(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
					 errmsg("bigint out of range")));
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
		count_one(STATE(CountState));
}

static inline int64
int_at(const VexecVec *v, int width, int i)
{
	if (width == 2)
		return ((const int16 *) v->values)[i];
	if (width == 4)
		return ((const int32 *) v->values)[i];
	return ((const int64 *) v->values)[i];
}

/*
 * X7 (§3.18): the sum, wrapping, of an integer column's rows of `rows`, and
 * their count: a whole word of selected rows by a loop of its width, which
 * the compiler vectorizes, as Velox runs a dense loop where every row is
 * selected (velox/vector/SelectivityVector.h); the others as the bits give
 * them.
 */
static inline uint64
sum_rows(const VexecVec *v, int width, const uint64 *rows, int nrows, int64 *count)
{
	uint64		sum = 0;
	int64		c = 0;

	for (int w = 0; w < VEXEC_WORDS(nrows); w++)
	{
		uint64		word = rows[w];
		int			base = w * 64;

		if (word == ~UINT64CONST(0) && base + 64 <= nrows)
		{
			if (width == 2)
			{
				const int16 *p = (const int16 *) v->values + base;

				for (int j = 0; j < 64; j++)
					sum += (uint64) (int64) p[j];
			}
			else if (width == 4)
			{
				const int32 *p = (const int32 *) v->values + base;

				for (int j = 0; j < 64; j++)
					sum += (uint64) (int64) p[j];
			}
			else
			{
				const int64 *p = (const int64 *) v->values + base;

				for (int j = 0; j < 64; j++)
					sum += (uint64) p[j];
			}
			c += 64;
			continue;
		}
		for (; word != 0; word &= word - 1)
		{
			sum += (uint64) int_at(v, width, base + pg_rightmost_one_pos64(word));
			c++;
		}
	}
	*count = c;
	return sum;
}

static void
batch_sum_int(VexecAggTrans *t, char **groups, Size off, char *plain,
			  const uint64 *rows, int nrows, const VexecVec *v)
{
	int			width = t->width;

	if (groups == NULL)
	{
		SumIntState *s = (SumIntState *) plain;
		int64		count;
		uint64		sum = (uint64) s->sum + sum_rows(v, width, rows, nrows, &count);
		bool		any = s->any || count > 0;

		s->sum = any ? (int64) sum : 0;
		s->any = any;
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		SumIntState *s = STATE(SumIntState);

		s->sum = s->any ? wrap_add64(s->sum, int_at(v, width, i)) : int_at(v, width, i);
		s->any = true;
	}
}

static void
batch_avg_int(VexecAggTrans *t, char **groups, Size off, char *plain,
			  const uint64 *rows, int nrows, const VexecVec *v)
{
	int			width = t->width;

	if (groups == NULL)
	{
		AvgIntState *s = (AvgIntState *) plain;
		int64		count;
		uint64		sum = (uint64) s->sum + sum_rows(v, width, rows, nrows, &count);

		s->sum = (int64) sum;
		s->count += count;
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		AvgIntState *s = STATE(AvgIntState);

		s->count++;
		s->sum = wrap_add64(s->sum, int_at(v, width, i));
	}
}

static pg_always_inline void
batch_int128(char **groups, Size off, char *plain, const uint64 *called,
			 const uint64 *rows, int nrows, const VexecVec *v)
{
	const int64 *vals = (const int64 *) v->values;

	if (groups == NULL)
	{
		Int128State *s = (Int128State *) plain;
		int128		sum = s->sum;
		int64		n = 0;

		for (int w = 0; w < VEXEC_WORDS(nrows); w++)
		{
			uint64		word = rows[w];
			int			base = w * 64;

			if (word == ~UINT64CONST(0) && base + 64 <= nrows)
			{
				const int64 *p = vals + base;
				uint64		lo = 0;
				uint64		hi = 0;

				/*
				 * x = signed_high32(x) * 2^32 + unsigned_low32(x).
				 * Each sum of 64 halves fits in 64 bits, so both reductions
				 * can use SIMD without an int128 carry chain.
				 * Bias each high half by 2^31 to use unsigned shifts, which
				 * also vectorize on CPUs without signed int64 SIMD shifts.
				 * Reconstruct in int128: sum(bigint) must remain exact,
				 * even for INT64_MIN/MAX and totals beyond int64.
				 */
				for (int j = 0; j < 64; j++)
				{
					int64		x = p[j];

					lo += (uint64) x & UINT64CONST(0xffffffff);
					hi += ((uint64) x ^ (UINT64CONST(1) << 63)) >> 32;
				}
				sum += ((int128) hi - (INT64CONST(64) << 31)) *
					(UINT64CONST(1) << 32) + lo;
				n += 64;
			}
			else
			{
				for (; word != 0; word &= word - 1)
				{
					sum += vals[base + pg_rightmost_one_pos64(word)];
					n++;
				}
			}
		}
		s->sum = sum;
		s->n += n;
		if (vexec_bits_any(called, nrows))
			s->called = true;
		return;
	}
	VEXEC_FOREACH_ROW(called, nrows, i)
		STATE(Int128State)->called = true;
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		Int128State *s = STATE(Int128State);

		s->sum += vals[i];
		s->n++;
	}
}

#ifdef USE_AVX2_WITH_RUNTIME_CHECK
/* Widen both half-word reductions without changing the int128 merge. */
pg_attribute_target("avx2")
static void
plain_int128_avx2(char *plain, const uint64 *called, const uint64 *rows,
				  int nrows, const VexecVec *v)
{
	batch_int128(NULL, 0, plain, called, rows, nrows, v);
}
#endif

static inline int128
scaled_value(const VexecVec *v, int i)
{
	if (v->shape.width == 8)
		return ((const int64 *) v->values)[i];
	else
	{
		int128		x;

		memcpy(&x, (const char *) v->values + (Size) i * 16, sizeof(int128));
		return x;
	}
}

static void
batch_numeric_scaled(AggState *aggstate, char **groups, Size off, char *plain,
					 const uint64 *called, const uint64 *rows, int nrows, const VexecVec *v)
{
	int			scale = v->shape.scale;

	if (groups == NULL)
	{
		NumericState *s = (NumericState *) plain;
		int128		sum = 0;
		int64		k = 0;
		bool		over = false;

		/* the batch's sum first, at its own scale, then into the state */
		VEXEC_FOREACH_ROW(rows, nrows, i)
		{
			if (!over && __builtin_add_overflow(sum, scaled_value(v, i), &sum))
				over = true;
			k++;
		}
		if (vexec_bits_any(called, nrows))
			s->called = true;
		if (k == 0)
			return;
		numeric_count(s, scale, k);
		if (!over)
			numeric_add_scaled(aggstate, s, sum, scale);
		else
		{
			VEXEC_FOREACH_ROW(rows, nrows, i)
				numeric_add_scaled(aggstate, s, scaled_value(v, i), scale);
		}
		return;
	}
	VEXEC_FOREACH_ROW(called, nrows, i)
		STATE(NumericState)->called = true;
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		NumericState *s = STATE(NumericState);
		int128		x = scaled_value(v, i);
		int128		r;

		numeric_count(s, scale, 1);
		/* the common case inline: the accumulator at the batch's scale */
		if (s->accscale == scale && !__builtin_add_overflow(s->sum, x, &r))
			s->sum = r;
		else
			numeric_add_scaled(aggstate, s, x, scale);
	}
}

/*
 * Keep all three accumulators local across the batch. If a nonfinite value
 * enters the state, leave it to the original loop below. Register allocation
 * can change which NaN wins when two NaNs with different payloads are added.
 */
static pg_noinline bool
plain_float_accum(FloatAccumState *s, bool single, const uint64 *rows,
				  int nrows, const VexecVec *v)
{
	FloatAccumState acc = *s;

	if (unlikely(!isfinite(acc.sx) || !isfinite(acc.sxx)))
		return false;
	if (single)
	{
		const float4 *values = v->values;

		VEXEC_FOREACH_ROW(rows, nrows, i)
			accum_float(&acc, values[i]);
	}
	else
	{
		const float8 *values = v->values;

		VEXEC_FOREACH_ROW(rows, nrows, i)
			accum_float(&acc, values[i]);
	}
	if (unlikely(!isfinite(acc.sx) || !isfinite(acc.sxx)))
		return false;
	*s = acc;
	return true;
}

/* Keep the floating loops out of the common transition dispatcher. */
static pg_noinline void
batch_float(VexecAggTrans *t, char **groups, Size off, char *plain,
			const uint64 *rows, int nrows, const VexecVec *v)
{
	if (groups == NULL && t->kind == VEXEC_AGG_ACCUM_FLOAT &&
		plain_float_accum((FloatAccumState *) plain, t->single, rows, nrows, v))
		return;

	/* Keep a plain sum in its transition type and in row order. */
	if (groups == NULL && t->kind == VEXEC_AGG_SUM_FLOAT)
	{
		FloatSumState *s = (FloatSumState *) plain;
		bool		any = s->any;

		if (t->single)
		{
			const float4 *values = v->values;
			float4		sum = (float4) s->sum;

			VEXEC_FOREACH_ROW(rows, nrows, i)
			{
				float4		x = values[i];

				/* The compiler may swap the operands of +. Let the server
				 * choose the payload when both operands are different NaNs. */
				if (!any)
					sum = x;
				else if (unlikely(isnan(x)) && isnan(sum) &&
						 Float4GetDatum(x) != Float4GetDatum(sum))
					sum = DatumGetFloat4(DirectFunctionCall2(float4pl,
														 Float4GetDatum(sum),
														 Float4GetDatum(x)));
				else
					sum = float4_pl(sum, x);
				any = true;
			}
			s->sum = sum;
		}
		else
		{
			const float8 *values = v->values;
			float8		sum = s->sum;

			VEXEC_FOREACH_ROW(rows, nrows, i)
			{
				sum = any ? float8_pl(sum, values[i]) : values[i];
				any = true;
			}
			s->sum = sum;
		}
		s->any = any;
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		float8		x = t->single ? (float8) ((const float4 *) v->values)[i] :
			((const float8 *) v->values)[i];

		if (t->kind == VEXEC_AGG_SUM_FLOAT)
			sum_float(t, STATE(FloatSumState), x);
		else
			accum_float(STATE(FloatAccumState), x);
	}
}

static inline Datum
fixed_datum(const VexecAggTrans *t, const VexecVec *v, int i)
{
	switch (t->cmp)
	{
		case VEXEC_CMP_FLOAT4:
			return Float4GetDatum(((const float4 *) v->values)[i]);
		case VEXEC_CMP_FLOAT8:
			return Float8GetDatum(((const float8 *) v->values)[i]);
		case VEXEC_CMP_UINT:
			return ObjectIdGetDatum(((const Oid *) v->values)[i]);
		default:
			if (t->width == 2)
				return Int16GetDatum(((const int16 *) v->values)[i]);
			if (t->width == 4)
				return Int32GetDatum(((const int32 *) v->values)[i]);
			return Int64GetDatum(((const int64 *) v->values)[i]);
	}
}

/*
 * Keep the type and comparison fixed in the dense loop so the compiler can
 * vectorize it.
 * PostgreSQL's integer endpoints are values, not NULL sentinels: `rows`
 * already excludes NULLs. Sparse words and the last partial word read only
 * selected values, including for expressions computed on a subset of rows.
 */
#define DEFINE_MINMAX_ROWS(NAME, TYPE, GET, SET, INIT, PICK) \
static void \
NAME(MinMaxState *s, const VexecVec *v, const uint64 *rows, int nrows) \
{ \
	const TYPE *values = (const TYPE *) v->values; \
	TYPE		best = s->any ? GET(s->value) : (INIT); \
	bool		any = s->any; \
	\
	for (int w = 0; w < VEXEC_WORDS(nrows); w++) \
	{ \
		uint64		word = rows[w]; \
		int			base = w * 64; \
		\
		if (word == ~UINT64CONST(0) && base + 64 <= nrows) \
		{ \
			const TYPE *p = values + base; \
			\
			for (int j = 0; j < 64; j++) \
			{ \
				TYPE		x = p[j]; \
				\
				best = PICK(best, x); \
			} \
			any = true; \
		} \
		else \
		{ \
			any |= word != 0; \
			for (; word != 0; word &= word - 1) \
			{ \
				TYPE		x = values[base + pg_rightmost_one_pos64(word)]; \
				\
				best = PICK(best, x); \
			} \
		} \
	} \
	if (any) \
		s->value = SET(best); \
	s->any = any; \
}

DEFINE_MINMAX_ROWS(min_int2_rows, int16, DatumGetInt16, Int16GetDatum, PG_INT16_MAX, Min)
DEFINE_MINMAX_ROWS(max_int2_rows, int16, DatumGetInt16, Int16GetDatum, PG_INT16_MIN, Max)
DEFINE_MINMAX_ROWS(min_int4_rows, int32, DatumGetInt32, Int32GetDatum, PG_INT32_MAX, Min)
DEFINE_MINMAX_ROWS(max_int4_rows, int32, DatumGetInt32, Int32GetDatum, PG_INT32_MIN, Max)
DEFINE_MINMAX_ROWS(min_int8_rows, int64, DatumGetInt64, Int64GetDatum, PG_INT64_MAX, Min)
DEFINE_MINMAX_ROWS(max_int8_rows, int64, DatumGetInt64, Int64GetDatum, PG_INT64_MIN, Max)
DEFINE_MINMAX_ROWS(min_oid_rows, Oid, DatumGetObjectId, ObjectIdGetDatum, PG_UINT32_MAX, Min)
DEFINE_MINMAX_ROWS(max_oid_rows, Oid, DatumGetObjectId, ObjectIdGetDatum, 0, Max)

/*
 * PostgreSQL orders NaN above +Infinity and takes the new value on a tie.
 * Keep the comparisons in row order so even the sign of zero is preserved.
 */
DEFINE_MINMAX_ROWS(min_float4_rows, float4, DatumGetFloat4, Float4GetDatum, get_float4_nan(), float4_min)
DEFINE_MINMAX_ROWS(max_float4_rows, float4, DatumGetFloat4, Float4GetDatum, -get_float4_infinity(), float4_max)
DEFINE_MINMAX_ROWS(min_float8_rows, float8, DatumGetFloat8, Float8GetDatum, get_float8_nan(), float8_min)
DEFINE_MINMAX_ROWS(max_float8_rows, float8, DatumGetFloat8, Float8GetDatum, -get_float8_infinity(), float8_max)

#undef DEFINE_MINMAX_ROWS

static void
batch_minmax(VexecAggTrans *t, char **groups, Size off, char *plain,
			 const uint64 *rows, int nrows, const VexecVec *v)
{
	if (groups == NULL)
	{
		MinMaxState *s = (MinMaxState *) plain;

		if (t->cmp == VEXEC_CMP_FLOAT4)
			(t->larger ? max_float4_rows : min_float4_rows)(s, v, rows, nrows);
		else if (t->cmp == VEXEC_CMP_FLOAT8)
			(t->larger ? max_float8_rows : min_float8_rows)(s, v, rows, nrows);
		else if (t->cmp == VEXEC_CMP_UINT)
			(t->larger ? max_oid_rows : min_oid_rows)(s, v, rows, nrows);
		else if (t->width == 2)
			(t->larger ? max_int2_rows : min_int2_rows)(s, v, rows, nrows);
		else if (t->width == 4)
			(t->larger ? max_int4_rows : min_int4_rows)(s, v, rows, nrows);
		else
			(t->larger ? max_int8_rows : min_int8_rows)(s, v, rows, nrows);
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		MinMaxState *s = STATE(MinMaxState);
		Datum		x = fixed_datum(t, v, i);

		if (!s->any || minmax_takes(t, s->value, x))
		{
			s->value = x;
			s->any = true;
		}
	}
}

/* DATUM values may need detoasting. Views and offsets already hold bytes. */
static inline int
text_at(const VexecVec *v, int i, const char **p)
{
	Size		len;

	if (v->shape.layout == VEXEC_DATUM)
	{
		int			l;

		text_bytes(((const Datum *) v->values)[i], p, &l);
		return l;
	}
	vexec_vec_value_bytes(v, i, p, &len);
	return (int) len;
}

/*
 * Under C, compare borrowed bytes while the batch and detoasted values are
 * live. Only the batch winner may need a persistent copy. Keep this loop
 * out of the dispatch function shared with the other transitions.
 */
static pg_noinline void
plain_text_c(VexecAggTrans *t, AggState *aggstate, MinMaxState *s,
			 const uint64 *rows, int nrows, const VexecVec *v)
{
	const char *best = NULL;
	int			bestlen = -1;

	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		const char *p;
		int			len = text_at(v, i, &p);

		if (bestlen >= 0)
		{
			int			c = text_cmp_c(best, bestlen, p, len);

			if (t->larger ? c >= 0 : c <= 0)
				continue;
		}
		best = p;
		bestlen = len;
	}
	if (bestlen >= 0)
		minmax_text(t, aggstate, s, best, bestlen);
}

static void
batch_text(VexecAggTrans *t, AggState *aggstate, char **groups, Size off, char *plain,
		   const uint64 *rows, int nrows, const VexecVec *v)
{
	if (groups == NULL && t->c_collation)
	{
		plain_text_c(t, aggstate, (MinMaxState *) plain, rows, nrows, v);
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		const char *p;
		int			len = text_at(v, i, &p);

		minmax_text(t, aggstate, STATE(MinMaxState), p, len);
	}
}

static void
batch_offset(char **groups, Size off, char *plain, const uint64 *rows, int nrows,
			 const VexecVec *v)
{
	if (groups == NULL)
	{
		OffsetState *s = (OffsetState *) plain;
		uint64		sum = (uint64) s->sum;
		int64		count = 0;

		VEXEC_FOREACH_ROW(rows, nrows, i)
		{
			sum += (uint64) (int64) ((const int16 *) v->values)[i];
			count++;
		}
		s->sum = (int64) sum;
		s->count += count;
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		OffsetState *s = STATE(OffsetState);

		s->sum = wrap_add64(s->sum, ((const int16 *) v->values)[i]);
		s->count++;
	}
}

/*
 * All arguments have been evaluated. Only the transition can stop early:
 * one false settles AND and one true settles OR. Leave the state empty
 * until a non-NULL row passes the filter.
 */
static void
plain_bool(BoolState *s, bool is_and, const uint64 *rows, int nrows, const VexecVec *v)
{
	if (!s->any)
	{
		if (!vexec_bits_any(rows, nrows))
			return;
		s->any = true;
		s->value = is_and;
	}
	if (s->value != is_and)
		return;
	if (v->shape.layout == VEXEC_BIT_BOOL)
	{
		const uint64 *bits = v->values;

		for (int w = 0; w < VEXEC_WORDS(nrows); w++)
		{
			if (rows[w] & (is_and ? ~bits[w] : bits[w]))
			{
				s->value = !is_and;
				return;
			}
		}
	}
	else
	{
		const uint8 *bytes = v->values;

		VEXEC_FOREACH_ROW(rows, nrows, i)
		{
			if ((bytes[i] != 0) != is_and)
			{
				s->value = !is_and;
				return;
			}
		}
	}
}

static void
batch_bool(VexecAggTrans *t, char **groups, Size off, char *plain,
		   const uint64 *rows, int nrows, const VexecVec *v)
{
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		BoolState  *s = STATE(BoolState);
		bool		x = v->shape.layout == VEXEC_BIT_BOOL ?
			vexec_bit((const uint64 *) v->values, i) : ((const uint8 *) v->values)[i] != 0;

		if (!s->any)
			s->value = x;
		else
			s->value = t->is_and ? (s->value && x) : (s->value || x);
		s->any = true;
	}
}

/* Counts' and integer sums' partial states added (C1). */
static void
batch_combine_int(VexecAggTrans *t, char **groups, Size off, char *plain,
				  const uint64 *rows, int nrows, const VexecVec *v)
{
	const int64 *vals = (const int64 *) v->values;

	if (t->kind == VEXEC_AGG_COMBINE_COUNT)
	{
		VEXEC_FOREACH_ROW(rows, nrows, i)
			count_add(STATE(CountState), vals[i]);
		return;
	}
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		SumIntState *s = STATE(SumIntState);

		s->sum = s->any ? add_states(s->sum, vals[i]) : vals[i];
		s->any = true;
	}
}

/* avg's arrays and serialized int128 sums, read where they lie (C1). */
static void
batch_combine_bytes(VexecAggTrans *t, char **groups, Size off, char *plain,
					const uint64 *rows, int nrows, const VexecVec *v)
{
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		const char *p;
		Size		len;

		if (v->shape.layout == VEXEC_DATUM)
		{
			varlena    *vl = (varlena *) DatumGetPointer(((const Datum *) v->values)[i]);

			if (VARATT_IS_EXTENDED(vl) && !VARATT_IS_SHORT(vl))
				vl = pg_detoast_datum_packed(vl);
			p = VARDATA_ANY(vl);
			len = VARSIZE_ANY_EXHDR(vl);
		}
		else
			vexec_vec_value_bytes(v, i, &p, &len);
		combine_bytes(t, STATE(void), p, len);
	}
}

/*
 * PostgreSQL updates the regression array in place in aggregate context.
 * Keep its row order, overflow checks and handling of constant inputs and
 * infinities. Enter the transition context once per batch. The two inputs
 * are a pair, so a NULL in either removes the row from both series.
 */
static void
batch_regression(VexecAggTrans *t, AggState *aggstate, VexecBatch *work,
				 char **groups, Size off, char *plain, uint64 *rows, int nrows,
				 VexecVec **args)
{
	AggStatePerTrans trans = t->pertrans;
	FunctionCallInfo fcinfo = trans->transfn_fcinfo;
	MemoryContext old;
	VexecVec   *y = flat_arg(work, args[0], false);
	VexecVec   *x = flat_arg(work, args[1], false);

	drop_nulls(rows, nrows, args[0]);
	drop_nulls(rows, nrows, args[1]);
	aggstate->curpertrans = trans;
	aggstate->current_set = 0;
	old = MemoryContextSwitchTo(aggstate->tmpcontext->ecxt_per_tuple_memory);
	VEXEC_FOREACH_ROW(rows, nrows, i)
	{
		AggStatePerGroup group = STATE(AggStatePerGroupData);
		bool		isnull;

		fcinfo->args[0] = (NullableDatum) {group->transValue, false};
		fcinfo->args[1].value = y ? Float8GetDatum(((const double *) y->values)[i]) :
			vexec_vec_datum(work, args[0], i, &isnull);
		fcinfo->args[2].value = x ? Float8GetDatum(((const double *) x->values)[i]) :
			vexec_vec_datum(work, args[1], i, &isnull);
		fcinfo->args[1].isnull = fcinfo->args[2].isnull = false;
		fcinfo->isnull = false;
		group->transValue = FunctionCallInvoke(fcinfo);
	}
	MemoryContextSwitchTo(old);
	aggstate->curpertrans = NULL;
}

void
vexec_aggtrans_batch(VexecAggTrans *t, AggState *aggstate, VexecBatch *work,
					 char **groups, Size off, char *plain,
					 const uint64 *rows, int nrows, VexecVec **args, VexecVec *filter)
{
	VexecVec   *arg = args ? args[0] : NULL;
	uint64	   *take = filtered_rows(work, rows, nrows, filter);
	uint64	   *called;
	VexecVec   *v;

	if (!vexec_bits_any(take, nrows))
		return;
	if (t->batchfn)
	{
		vexec_agg_batch_advance(t, aggstate, work, groups, off, plain, take, nrows, args);
		return;
	}
	if (t->kind == VEXEC_AGG_REGR)
	{
		batch_regression(t, aggstate, work, groups, off, plain, take, nrows, args);
		return;
	}
	if (t->kind == VEXEC_AGG_COUNT_STAR)
	{
		batch_count(groups, off, plain, take, nrows);
		return;
	}
	if (arg == NULL)
		elog(ERROR, "vexec: an aggregate's argument was not computed");
	if (t->kind == VEXEC_AGG_COUNT)
	{
		drop_nulls(take, nrows, arg);
		batch_count(groups, off, plain, take, nrows);
		return;
	}

	/* the non-strict ones run for NULLs too: their state is made */
	called = take;
	if (t->kind == VEXEC_AGG_SUM_INT128 || t->kind == VEXEC_AGG_SUM_NUMERIC ||
		t->kind == VEXEC_AGG_VAR_INT)
		take = vexec_bits_copy(work, called, nrows);
	drop_nulls(take, nrows, arg);

	if (t->kind == VEXEC_AGG_DISTINCT_INT4_RANGE)
	{
		if (!DO_AGGSPLIT_COMBINE(t->aggref->aggsplit) && arg->encoding == VEXEC_FLAT &&
			arg->shape.layout == VEXEC_FIXED && arg->shape.stride == sizeof(int32) &&
			arg->shape.width == sizeof(int32))
		{
			VEXEC_FOREACH_ROW(take, nrows, i)
				range_distinct_add(t, STATE(uint8), ((const int32 *) arg->values)[i]);
		}
		else
			batch_by_datum(t, aggstate, work, groups, off, plain, take, nrows, arg);
		return;
	}

	if (t->kind == VEXEC_AGG_DISTINCT_INT2)
	{
		if (!DO_AGGSPLIT_COMBINE(t->aggref->aggsplit) && arg->encoding == VEXEC_FLAT &&
			arg->shape.layout == VEXEC_FIXED && arg->shape.stride == sizeof(int16) &&
			arg->shape.width == sizeof(int16))
		{
			VEXEC_FOREACH_ROW(take, nrows, i)
				distinct_add(t, aggstate, STATE(Int2Distinct), ((const uint16 *) arg->values)[i]);
		}
		else
			batch_by_datum(t, aggstate, work, groups, off, plain, take, nrows, arg);
		return;
	}

	if (t->kind == VEXEC_AGG_COMBINE_NUMERIC)
	{
		batch_by_datum(t, aggstate, work, groups, off, plain, take, nrows, arg);
		return;
	}
	if (t->kind == VEXEC_AGG_COMBINE_AVG_INT || t->kind == VEXEC_AGG_COMBINE_INT128)
	{
		if (arg->encoding == VEXEC_FLAT &&
			(arg->shape.layout == VEXEC_DATUM || arg->shape.layout == VEXEC_VIEW ||
			 arg->shape.layout == VEXEC_OFFSETS))
			batch_combine_bytes(t, groups, off, plain, take, nrows, arg);
		else
			batch_by_datum(t, aggstate, work, groups, off, plain, take, nrows, arg);
		return;
	}
	if (t->kind == VEXEC_AGG_MINMAX_TEXT)
	{
		/* a constant or a dictionary: its values a row at a time */
		if (arg->encoding == VEXEC_FLAT &&
			(arg->shape.layout == VEXEC_DATUM || arg->shape.layout == VEXEC_VIEW ||
			 arg->shape.layout == VEXEC_OFFSETS))
			batch_text(t, aggstate, groups, off, plain, take, nrows, arg);
		else
			batch_by_datum(t, aggstate, work, groups, off, plain, take, nrows, arg);
		return;
	}

	/* Consume packed booleans before flat_arg expands them to bytes. */
	if (t->kind == VEXEC_AGG_BOOL && groups == NULL && arg->encoding == VEXEC_FLAT &&
		(arg->shape.layout == VEXEC_BIT_BOOL || arg->shape.layout == VEXEC_BYTE_BOOL))
	{
		plain_bool((BoolState *) plain, t->is_and, take, nrows, arg);
		return;
	}

	v = flat_arg(work, arg, t->kind == VEXEC_AGG_SUM_NUMERIC);
	if (v == NULL || (t->kind == VEXEC_AGG_SUM_NUMERIC && v->shape.layout != VEXEC_SCALED))
	{
		if (t->kind == VEXEC_AGG_SUM_INT128 || t->kind == VEXEC_AGG_SUM_NUMERIC ||
			t->kind == VEXEC_AGG_VAR_INT)
			batch_by_datum(t, aggstate, work, groups, off, plain, called, nrows, arg);
		else
			batch_by_datum(t, aggstate, work, groups, off, plain, take, nrows, arg);
		return;
	}

	switch (t->kind)
	{
		case VEXEC_AGG_VAR_INT:
			if (groups == NULL)
				((IntegerMoments *) plain)->called = true;
			else
			{
				VEXEC_FOREACH_ROW(called, nrows, i)
					STATE(IntegerMoments)->called = true;
			}
			VEXEC_FOREACH_ROW(take, nrows, i)
				integer_moment(aggstate, STATE(IntegerMoments), int_at(v, t->width, i));
			break;
		case VEXEC_AGG_BIT_AND:
			if (groups == NULL)
			{
				SumIntState *s = (SumIntState *) plain;
				int64		bits = s->any ? s->sum : -1;
				int			width = t->width;

				VEXEC_FOREACH_ROW(take, nrows, i)
				{
					bits &= int_at(v, width, i);
					s->any = true;
				}
				s->sum = bits;
			}
			else
			{
				VEXEC_FOREACH_ROW(take, nrows, i)
					and_integer(STATE(SumIntState), int_at(v, t->width, i));
			}
			break;
		case VEXEC_AGG_SUM_INT:
			batch_sum_int(t, groups, off, plain, take, nrows, v);
			break;
		case VEXEC_AGG_AVG_INT:
			batch_avg_int(t, groups, off, plain, take, nrows, v);
			break;
		case VEXEC_AGG_SUM_INT128:
#ifdef USE_AVX2_WITH_RUNTIME_CHECK
			if (groups == NULL && x86_feature_available(PG_AVX2))
			{
				plain_int128_avx2(plain, called, take, nrows, v);
				break;
			}
#endif
			batch_int128(groups, off, plain, called, take, nrows, v);
			break;
		case VEXEC_AGG_SUM_NUMERIC:
			batch_numeric_scaled(aggstate, groups, off, plain, called, take, nrows, v);
			break;
		case VEXEC_AGG_SUM_FLOAT:
		case VEXEC_AGG_ACCUM_FLOAT:
			batch_float(t, groups, off, plain, take, nrows, v);
			break;
		case VEXEC_AGG_MINMAX:
			batch_minmax(t, groups, off, plain, take, nrows, v);
			break;
		case VEXEC_AGG_BOOL:
			batch_bool(t, groups, off, plain, take, nrows, v);
			break;
		case VEXEC_AGG_SUM_OFFSET:
			if (t->share < 0)
				batch_offset(groups, off, plain, take, nrows, v);
			break;
		case VEXEC_AGG_COMBINE_COUNT:
		case VEXEC_AGG_COMBINE_SUM_INT:
			batch_combine_int(t, groups, off, plain, take, nrows, v);
			break;
		default:
			batch_by_datum(t, aggstate, work, groups, off, plain, take, nrows, arg);
			break;
	}
}

/* ---------------------------------------------------------------------
 * A unit of rows from a source's statistics (H2)
 * ---------------------------------------------------------------------
 */

int
vexec_aggtrans_stats_requests(const VexecAggTrans *t, Oid argtype, AttrNumber attnum,
							  VexecSourceAgg *reqs)
{
	int			n = 0;

#define STATS_REQUEST(k, ty) \
	(reqs[n].kind = (k), reqs[n].attnum = attnum, reqs[n].type = (ty), \
	 reqs[n].collation = InvalidOid, n++)

	switch (t->kind)
	{
		case VEXEC_AGG_COUNT_STAR:
			break;
		case VEXEC_AGG_COUNT:
			STATS_REQUEST(VEXEC_SRC_AGG_COUNT, INT8OID);
			break;
		case VEXEC_AGG_MINMAX:

			/*
			 * Integers, dates, times and timestamps, which every btree
			 * ordering of theirs orders as their larger and smaller
			 * functions do; not oid, nor a float, whose NaN a source's
			 * ordering may place elsewhere.
			 */
			if (t->cmp != VEXEC_CMP_INT || argtype == MONEYOID)
				return -1;
			STATS_REQUEST(t->larger ? VEXEC_SRC_AGG_MAX : VEXEC_SRC_AGG_MIN, argtype);
			break;
		case VEXEC_AGG_MINMAX_TEXT:

			/*
			 * A text's, under C's collation, which orders it as a source's
			 * statistics of its bytes do (§3.36, "Universal?": the planner
			 * priced such a minimum answered, the node read every unit)
			 */
			if (!t->c_collation)
				return -1;
			STATS_REQUEST(t->larger ? VEXEC_SRC_AGG_MAX : VEXEC_SRC_AGG_MIN, argtype);
			reqs[n - 1].collation = t->collation;
			break;
		case VEXEC_AGG_SUM_INT:
			STATS_REQUEST(VEXEC_SRC_AGG_SUM, INT8OID);
			break;
		case VEXEC_AGG_AVG_INT:
			STATS_REQUEST(VEXEC_SRC_AGG_COUNT, INT8OID);
			STATS_REQUEST(VEXEC_SRC_AGG_SUM, INT8OID);
			break;
		case VEXEC_AGG_SUM_INT128:
			STATS_REQUEST(VEXEC_SRC_AGG_COUNT, INT8OID);
			STATS_REQUEST(VEXEC_SRC_AGG_SUM, NUMERICOID);
			break;
		default:
			return -1;
	}
#undef STATS_REQUEST
	return n;
}

static void
count_add(CountState *s, int64 k)
{
	if (unlikely(pg_add_s64_overflow(s->n, k, &s->n)))
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("bigint out of range")));
}

/*
 * Each kind as its batch step takes the unit's rows: count(*) counts them,
 * count(x) its values; min and max take the unit's least or greatest value
 * as one more input; sum and avg of int2 and int4 add the unit's sum, which
 * wraps as int4_sum's does, being the same sum; sum and avg of int8 take
 * the numeric sum as an int128, int8_avg_accum having been called for each
 * row, NULL or not.
 */
void
vexec_aggtrans_stats_apply(VexecAggTrans *t, AggState *aggstate, void *state,
						   const VexecSourceAggAnswer *answers, int64 nrows)
{
	switch (t->kind)
	{
		case VEXEC_AGG_COUNT_STAR:
			count_add((CountState *) state, nrows);
			break;
		case VEXEC_AGG_COUNT:
			count_add((CountState *) state, DatumGetInt64(answers[0].value));
			break;
		case VEXEC_AGG_MINMAX:
			if (!answers[0].isnull)
			{
				Datum		d = answers[0].value;
				bool		isnull = false;

				vexec_aggtrans_advance(t, aggstate, state, &d, &isnull);
			}
			break;
		case VEXEC_AGG_MINMAX_TEXT:
			if (!answers[0].isnull)
			{
				text	   *v = DatumGetTextPP(answers[0].value);

				minmax_text(t, aggstate, (MinMaxState *) state, VARDATA_ANY(v), (int) VARSIZE_ANY_EXHDR(v));
			}
			break;
		case VEXEC_AGG_SUM_INT:
			if (!answers[0].isnull)
			{
				SumIntState *s = (SumIntState *) state;
				int64		sum = DatumGetInt64(answers[0].value);

				s->sum = s->any ? wrap_add64(s->sum, sum) : sum;
				s->any = true;
			}
			break;
		case VEXEC_AGG_AVG_INT:
			{
				AvgIntState *s = (AvgIntState *) state;

				s->count += DatumGetInt64(answers[0].value);
				if (!answers[1].isnull)
					s->sum = wrap_add64(s->sum, DatumGetInt64(answers[1].value));
			}
			break;
		case VEXEC_AGG_SUM_INT128:
			{
				Int128State *s = (Int128State *) state;
				int64		n = DatumGetInt64(answers[0].value);
				int128		sum;

				if (nrows > 0)
					s->called = true;
				if (n == 0)
					break;
				if (answers[1].isnull ||
					!vexec_numeric_to_scaled(answers[1].value, 0, 38, 16, &sum))
					elog(ERROR, "vexec: a batch source's sum of %lld bigint values is not an integer of 38 digits",
						 (long long) n);
				s->sum += sum;
				s->n += n;
			}
			break;
		default:
			elog(ERROR, "vexec: no statistics give the state of the %s transition",
				 t->kindname);
	}
}

/* ---------------------------------------------------------------------
 * Results
 * ---------------------------------------------------------------------
 */

/* int8_avg_serialize()'s bytes (numeric.c:5797-5826) of N and sumX. */
static bytea *
int128_serialized(const Int128State *s)
{
	StringInfoData buf;

	pq_begintypsend(&buf);
	pq_sendint64(&buf, s->n);
	pq_sendint64(&buf, (int64) (s->sum >> 64));
	pq_sendint64(&buf, (uint64) s->sum);
	return pq_endtypsend(&buf);
}

/* numericvar_serialize() for a finite accumulator. */
static void
send_accumulator(StringInfo buf, const NumericState *s)
{
	Datum		sum = vexec_scaled_to_numeric(NULL, s->sum, s->accscale);
	VexecNumericParts parts;
	int			i;

	if (s->overflow != (Datum) 0)
		sum = DirectFunctionCall2(numeric_add, sum, s->overflow);
	if (!vexec_numeric_parts(sum, &parts))
		elog(ERROR, "vexec: a numeric sum of finite values is not finite");
	pq_sendint32(buf, parts.ndigits);
	pq_sendint32(buf, parts.weight);
	pq_sendint32(buf, parts.sign);
	pq_sendint32(buf, parts.dscale);
	for (i = 0; i < parts.ndigits; i++)
	{
		int16		d;

		memcpy(&d, parts.digits + i * sizeof(int16), sizeof(int16));
		pq_sendint16(buf, d);
	}
}

/* numeric_poly_serialize() and numeric_serialize() include sumX2.
 * Integer inputs have scale zero and no special values. */
static bytea *
moments_serialized(const IntegerMoments *s, bool wide)
{
	StringInfoData buf;

	pq_begintypsend(&buf);
	pq_sendint64(&buf, s->n);
	if (wide)
	{
		NumericState total = {0};

		total.sum = s->sum;
		send_accumulator(&buf, &total);
		send_accumulator(&buf, &s->squares);
		pq_sendint32(&buf, 0);
		pq_sendint64(&buf, s->n);
		pq_sendint64(&buf, 0);
		pq_sendint64(&buf, 0);
		pq_sendint64(&buf, 0);
	}
	else
	{
		pq_sendint64(&buf, (int64) (s->sum >> 64));
		pq_sendint64(&buf, (uint64) s->sum);
		pq_sendint64(&buf, (int64) (s->squares.sum >> 64));
		pq_sendint64(&buf, (uint64) s->squares.sum);
	}
	return pq_endtypsend(&buf);
}

/* numeric_avg_serialize()'s bytes (numeric.c:5184-5232). */
static bytea *
numeric_serialized(const NumericState *s)
{
	StringInfoData buf;

	pq_begintypsend(&buf);
	pq_sendint64(&buf, s->n);
	send_accumulator(&buf, s);
	pq_sendint32(&buf, s->maxscale);
	pq_sendint64(&buf, s->maxscalecount);
	pq_sendint64(&buf, s->nan);
	pq_sendint64(&buf, s->pinf);
	pq_sendint64(&buf, s->ninf);
	return pq_endtypsend(&buf);
}

/* An internal state, from its bytes, by the aggregate's deserialization. */
static Datum
internal_state(AggState *aggstate, Oid deserialfn, bytea *bytes)
{
	LOCAL_FCINFO(fcinfo, 2);
	FmgrInfo	flinfo;
	Datum		result;

	fmgr_info(deserialfn, &flinfo);
	InitFunctionCallInfoData(*fcinfo, &flinfo, 2, InvalidOid, (Node *) aggstate, NULL);
	fcinfo->args[0].value = PointerGetDatum(bytes);
	fcinfo->args[0].isnull = false;
	fcinfo->args[1].value = PointerGetDatum(NULL);
	fcinfo->args[1].isnull = false;
	result = FunctionCallInvoke(fcinfo);
	if (fcinfo->isnull)
		elog(ERROR, "vexec: deserialization function %u returned NULL", deserialfn);
	return result;
}

/*
 * A vectorized kind's state as PostgreSQL's transition function would
 * have left it, in the current memory context.  *bytes, for an internal
 * state, its serialization.
 */
static void
pg_state(VexecAggTrans *t, AggState *aggstate, void *state, bool internal,
		 Datum *value, bool *isnull, bytea **bytes)
{
	*value = (Datum) 0;
	*isnull = true;
	*bytes = NULL;
	switch (t->kind)
	{
		case VEXEC_AGG_REGR:
		case VEXEC_AGG_FMGR:
			{
				AggStatePerGroup pergroup = (AggStatePerGroup) state;

				*value = pergroup->transValue;
				*isnull = pergroup->transValueIsNull;
			}
			break;
		case VEXEC_AGG_DISTINCT_INT4_RANGE:
			*isnull = false;
			if (DO_AGGSPLIT_SKIPFINAL(t->aggref->aggsplit))
			{
				bytea	   *result = palloc(VARHDRSZ + t->statesize);

				SET_VARSIZE(result, VARHDRSZ + t->statesize);
				memcpy(VARDATA(result), state, t->statesize);
				*value = PointerGetDatum(result);
			}
			else
				*value = Int64GetDatum(pg_popcount((const char *) state, t->statesize));
			break;
		case VEXEC_AGG_DISTINCT_INT2:
			{
				Int2Distinct *set = state;
				uint64	   *bits = set->disk_slot ? disk_bitmap(t, aggstate, set, false) : set->bits;

				*isnull = false;
				if (DO_AGGSPLIT_SKIPFINAL(t->aggref->aggsplit))
				{
					Size		len = bits ? VEXEC_INT2_BITMAP_BYTES : set->nsmall * sizeof(uint16);
					bytea	   *result = palloc(VARHDRSZ + len);

					SET_VARSIZE(result, VARHDRSZ + len);
					memcpy(VARDATA(result), bits ? (void *) bits : (void *) set->small, len);
					*value = PointerGetDatum(result);
				}
				else
					*value = Int64GetDatum(bits ? pg_popcount((const char *) bits, VEXEC_INT2_BITMAP_BYTES) : set->nsmall);
				break;
			}
		case VEXEC_AGG_COUNT_STAR:
		case VEXEC_AGG_COUNT:
		case VEXEC_AGG_COMBINE_COUNT:
			*value = Int64GetDatum(((CountState *) state)->n);
			*isnull = false;
			break;
		case VEXEC_AGG_VAR_INT:
			if (((IntegerMoments *) state)->called)
			{
				*bytes = moments_serialized(state, t->width == 8);
				if (internal)
					*value = internal_state(aggstate, t->width == 8 ?
											F_NUMERIC_DESERIALIZE : F_NUMERIC_POLY_DESERIALIZE, *bytes);
				*isnull = false;
			}
			break;
		case VEXEC_AGG_BIT_AND:
			if (((SumIntState *) state)->any)
			{
				int64		bits = ((SumIntState *) state)->sum;

				*value = t->width == 2 ? Int16GetDatum((int16) bits) :
					t->width == 4 ? Int32GetDatum((int32) bits) : Int64GetDatum(bits);
				*isnull = false;
			}
			break;
		case VEXEC_AGG_SUM_INT:
		case VEXEC_AGG_COMBINE_SUM_INT:
			if (((SumIntState *) state)->any)
			{
				*value = Int64GetDatum(((SumIntState *) state)->sum);
				*isnull = false;
			}
			break;
		case VEXEC_AGG_AVG_INT:
		case VEXEC_AGG_COMBINE_AVG_INT:
			{
				Datum		d[2];

				d[0] = Int64GetDatum(((AvgIntState *) state)->count);
				d[1] = Int64GetDatum(((AvgIntState *) state)->sum);
				*value = PointerGetDatum(construct_array_builtin(d, 2, INT8OID));
				*isnull = false;
			}
			break;
		case VEXEC_AGG_SUM_INT128:
		case VEXEC_AGG_COMBINE_INT128:
			if (((Int128State *) state)->called)
			{
				*bytes = int128_serialized((Int128State *) state);
				if (internal)
					*value = internal_state(aggstate, F_INT8_AVG_DESERIALIZE, *bytes);
				*isnull = false;
			}
			break;
		case VEXEC_AGG_COMBINE_NUMERIC:
			{
				NumericCombineState *s = state;

				if (s->fallback)
				{
					*value = s->pg.transValue;
					*isnull = s->pg.transValueIsNull;
					break;
				}
				state = &s->finite;
			}
			pg_fallthrough;
		case VEXEC_AGG_SUM_NUMERIC:
			if (((NumericState *) state)->called)
			{
				*bytes = numeric_serialized((NumericState *) state);
				if (internal)
					*value = internal_state(aggstate, F_NUMERIC_AVG_DESERIALIZE, *bytes);
				*isnull = false;
			}
			break;
		case VEXEC_AGG_SUM_FLOAT:
			if (((FloatSumState *) state)->any)
			{
				float8		sum = ((FloatSumState *) state)->sum;

				*value = t->single ? Float4GetDatum((float4) sum) : Float8GetDatum(sum);
				*isnull = false;
			}
			break;
		case VEXEC_AGG_ACCUM_FLOAT:
			{
				FloatAccumState *s = state;
				Datum		d[3];

				d[0] = Float8GetDatum(s->n);
				d[1] = Float8GetDatum(s->sx);
				d[2] = Float8GetDatum(s->sxx);
				*value = PointerGetDatum(construct_array_builtin(d, 3, FLOAT8OID));
				*isnull = false;
			}
			break;
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_MINMAX_TEXT:
			if (((MinMaxState *) state)->any)
			{
				*value = ((MinMaxState *) state)->value;
				*isnull = false;
			}
			break;
		case VEXEC_AGG_BOOL:
			if (((BoolState *) state)->any)
			{
				*value = BoolGetDatum(((BoolState *) state)->value);
				*isnull = false;
			}
			break;
		case VEXEC_AGG_SUM_OFFSET:
			if (((OffsetState *) state)->count > 0)
			{
				OffsetState *s = state;

				*value = Int64GetDatum(wrap_add64(s->sum, (int64) ((uint64) t->offset * (uint64) s->count)));
				*isnull = false;
			}
			break;
	}
}

/*
 * SUM and AVG can share a transition. Only the built-in SUM finalizer
 * needs just the accumulated digits and display scale. Keep the internal
 * state path for wrapped functions, special values and overflow numerics.
 */
static inline bool
direct_sum_result(VexecAggTrans *t, AggStatePerAgg peragg, void *state, Datum *value)
{
	if (peragg->numFinalArgs != 1 || peragg->aggdirectargs != NIL)
		return false;
	if ((t->kind == VEXEC_AGG_SUM_NUMERIC || t->kind == VEXEC_AGG_COMBINE_NUMERIC) &&
		peragg->finalfn.fn_addr == numeric_sum)
	{
		const NumericState *s;

		if (t->kind == VEXEC_AGG_COMBINE_NUMERIC)
		{
			const NumericCombineState *combined = state;

			if (combined->fallback)
				return false;
			s = &combined->finite;
		}
		else
			s = state;

		if (!s->called || s->n == 0 || s->nan || s->pinf || s->ninf ||
			s->overflow || s->accscale != s->maxscale)
			return false;
		*value = vexec_scaled_to_numeric(NULL, s->sum, s->accscale);
		return true;
	}
	if ((t->kind == VEXEC_AGG_SUM_INT128 || t->kind == VEXEC_AGG_COMBINE_INT128) &&
		peragg->finalfn.fn_addr == numeric_poly_sum)
	{
		const Int128State *s = state;

		if (!s->called || s->n == 0)
			return false;
		*value = vexec_scaled_to_numeric(NULL, s->sum, 0);
		return true;
	}
	return false;
}

/*
 * An aggregate's result for a group, as finalize_aggregate() and
 * finalize_partialaggregate() make it (nodeAgg.c:1046-1195), in the output
 * tuple's memory.
 */
void
vexec_aggtrans_result(VexecAggTrans *t, AggState *aggstate, int aggno, void *state,
					  Datum *value, bool *isnull)
{
	AggStatePerAgg peragg = &aggstate->peragg[aggno];
	AggStatePerTrans pertrans = t->pertrans;
	AggSplit	split = peragg->aggref->aggsplit;
	MemoryContext old;
	Datum		sv;
	bool		snull;
	bytea	   *bytes;

	bool		serialized = DO_AGGSPLIT_SKIPFINAL(split) &&
		OidIsValid(pertrans->serialfn_oid);

	old = MemoryContextSwitchTo(aggstate->ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
	if (t->direct_sum && !DO_AGGSPLIT_SKIPFINAL(split) &&
		direct_sum_result(t, peragg, state, value))
	{
		*isnull = false;
		MemoryContextSwitchTo(old);
		return;
	}
	pg_state(t, aggstate, state, !serialized, &sv, &snull, &bytes);

	if (DO_AGGSPLIT_SKIPFINAL(split))
	{
		if (serialized)
		{
			if (pertrans->serialfn.fn_strict && snull)
			{
				*value = (Datum) 0;
				*isnull = true;
			}
			else if (bytes != NULL)
			{
				/* the serialization function's bytes, written here */
#ifdef USE_ASSERT_CHECKING
				{
					FunctionCallInfo fcinfo = pertrans->serialfn_fcinfo;
					bytea	   *theirs;

					fcinfo->args[0].value =
						internal_state(aggstate, t->kind == VEXEC_AGG_VAR_INT ?
									   (t->width == 8 ? F_NUMERIC_DESERIALIZE : F_NUMERIC_POLY_DESERIALIZE) :
									   t->kind == VEXEC_AGG_SUM_INT128 ||
									   t->kind == VEXEC_AGG_COMBINE_INT128 ?
									   F_INT8_AVG_DESERIALIZE : F_NUMERIC_AVG_DESERIALIZE,
									   bytes);
					fcinfo->args[0].isnull = false;
					fcinfo->isnull = false;
					theirs = DatumGetByteaPP(FunctionCallInvoke(fcinfo));
					Assert(VARSIZE_ANY_EXHDR(theirs) == VARSIZE_ANY_EXHDR(bytes) &&
						   memcmp(VARDATA_ANY(theirs), VARDATA_ANY(bytes),
								  VARSIZE_ANY_EXHDR(bytes)) == 0);
				}
#endif
				*value = PointerGetDatum(bytes);
				*isnull = false;
			}
			else
			{
				FunctionCallInfo fcinfo = pertrans->serialfn_fcinfo;
				Datum		result;

				fcinfo->args[0].value = MakeExpandedObjectReadOnly(sv, snull, pertrans->transtypeLen);
				fcinfo->args[0].isnull = snull;
				fcinfo->isnull = false;
				result = FunctionCallInvoke(fcinfo);
				*isnull = fcinfo->isnull;
				*value = MakeExpandedObjectReadOnly(result, fcinfo->isnull, peragg->resulttypeLen);
			}
		}
		else
		{
			*value = MakeExpandedObjectReadOnly(sv, snull, pertrans->transtypeLen);
			*isnull = snull;
		}
		MemoryContextSwitchTo(old);
		return;
	}

	if (OidIsValid(peragg->finalfn_oid))
	{
		LOCAL_FCINFO(fcinfo, FUNC_MAX_ARGS);
		int			numFinalArgs = peragg->numFinalArgs;
		bool		anynull = snull;
		int			i;

		aggstate->curperagg = peragg;
		InitFunctionCallInfoData(*fcinfo, &peragg->finalfn, numFinalArgs,
								 pertrans->aggCollation, (Node *) aggstate, NULL);
		fcinfo->args[0].value = MakeExpandedObjectReadOnly(sv, snull, pertrans->transtypeLen);
		fcinfo->args[0].isnull = snull;
		i = 1;
		foreach_ptr(ExprState, expr, peragg->aggdirectargs)
		{
			fcinfo->args[i].value = ExecEvalExpr(expr, aggstate->ss.ps.ps_ExprContext, &fcinfo->args[i].isnull);
			anynull |= fcinfo->args[i++].isnull;
		}
		for (; i < numFinalArgs; i++)
		{
			fcinfo->args[i].value = (Datum) 0;
			fcinfo->args[i].isnull = true;
			anynull = true;
		}
		if (fcinfo->flinfo->fn_strict && anynull)
		{
			*value = (Datum) 0;
			*isnull = true;
		}
		else
		{
			Datum		result = FunctionCallInvoke(fcinfo);

			*isnull = fcinfo->isnull;
			*value = MakeExpandedObjectReadOnly(result, fcinfo->isnull, peragg->resulttypeLen);
		}
		aggstate->curperagg = NULL;
	}
	else
	{
		foreach_ptr(ExprState, expr, peragg->aggdirectargs)
		{
			bool unused;
			(void) ExecEvalExpr(expr, aggstate->ss.ps.ps_ExprContext, &unused);
		}
		*value = MakeExpandedObjectReadOnly(sv, snull, pertrans->transtypeLen);
		*isnull = snull;
	}
	MemoryContextSwitchTo(old);
}

/* ---------------------------------------------------------------------
 * D2: states handed on as they lie
 * ---------------------------------------------------------------------
 */

/*
 * Whether a final stage's result of the aggregate is the int64 its state
 * holds first -- a count's, which has no final function -- so that a
 * ranking may read it there.
 */
bool
vexec_aggtrans_int64_result(const VexecAggTrans *t, AggState *aggstate, int aggno)
{
	AggStatePerAgg peragg = &aggstate->peragg[aggno];

	return (t->kind == VEXEC_AGG_COUNT_STAR || t->kind == VEXEC_AGG_COUNT ||
			t->kind == VEXEC_AGG_COMBINE_COUNT) &&
		!DO_AGGSPLIT_SKIPFINAL(peragg->aggref->aggsplit) && !OidIsValid(peragg->finalfn_oid) &&
		offsetof(CountState, n) == 0;
}

/*
 * W2 (§3.26): which of the transition's device aggregates -- its place among
 * vexec_aggtrans_device_aggs()'s -- holds the aggregate's result as a final
 * stage gives it, its NULL where the result is NULL, so that the device may
 * rank its groups by it: a count's; sum(int2)'s and sum(int4)'s, an int8;
 * sum(int8)'s and a scaled numeric's, a DECIMAL128 that numeric_poly_sum()
 * and numeric_sum() make a numeric of the same order; a min's or a max's;
 * bool_and's and bool_or's.  -1 for any other: an average's, which
 * divides; H8's sum of x + k; a stage that hands on its states.
 */
int
vexec_aggtrans_device_rank(const VexecAggTrans *t, AggState *aggstate, int aggno)
{
	AggStatePerAgg peragg = &aggstate->peragg[aggno];
	Oid			finalfn = peragg->finalfn_oid;

	if (DO_AGGSPLIT_SKIPFINAL(peragg->aggref->aggsplit) || t->share >= 0)
		return -1;
	switch (t->kind)
	{
		case VEXEC_AGG_COUNT_STAR:
		case VEXEC_AGG_COUNT:
		case VEXEC_AGG_SUM_INT:
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_MINMAX_TEXT:	/* W17: its value the text, under C's collation (W12) */
		case VEXEC_AGG_BOOL:
		case VEXEC_AGG_COMBINE_COUNT:	/* W19: the whole stages' combining transitions */
		case VEXEC_AGG_COMBINE_SUM_INT:
			return OidIsValid(finalfn) ? -1 : 0;
		case VEXEC_AGG_SUM_INT128:
			return finalfn == F_NUMERIC_POLY_SUM ? 2 : -1;
		case VEXEC_AGG_SUM_NUMERIC:
			return finalfn == F_NUMERIC_SUM ? 2 : -1;
		default:
			return -1;
	}
}

bool
vexec_aggtrans_packable(const VexecAggTrans *t)
{
	switch (t->kind)
	{
		case VEXEC_AGG_COUNT_STAR:
		case VEXEC_AGG_COUNT:
		case VEXEC_AGG_SUM_INT:
		case VEXEC_AGG_AVG_INT:
		case VEXEC_AGG_SUM_INT128:
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_BOOL:
		case VEXEC_AGG_SUM_OFFSET:
		case VEXEC_AGG_COMBINE_COUNT:
		case VEXEC_AGG_COMBINE_SUM_INT:
		case VEXEC_AGG_COMBINE_AVG_INT:
		case VEXEC_AGG_COMBINE_INT128:
			return true;
		case VEXEC_AGG_MINMAX_TEXT:
		case VEXEC_AGG_SUM_NUMERIC:
			/*
			 * F5: by its value's bytes, in a copy of its group
			 * (vexec_aggtrans_packs_value()) -- a text's minimum or maximum,
			 * or a numeric sum's numeric of what its int128 could not take
			 */
			return true;
		default:
			return false;
	}
}

/*
 * F5 (§3.28): whether a packed group holds the transition's state by a
 * value's bytes after the group's own -- a text's minimum or maximum, or a
 * numeric sum's numeric of what its int128 could not take, whose states hold
 * a pointer: its group packed by a copy, never made where it is handed on
 * and advanced there (vecagg.c's pack_group()), the value's bytes at the
 * offset from the state that its Datum then holds.
 */
bool
vexec_aggtrans_packs_value(const VexecAggTrans *t)
{
	return t->kind == VEXEC_AGG_MINMAX_TEXT || t->kind == VEXEC_AGG_SUM_NUMERIC;
}

/* F5: such a state's value in a group's state, or NULL where it has none */
const varlena *
vexec_aggtrans_state_value(const VexecAggTrans *t, const void *state)
{
	if (t->kind == VEXEC_AGG_SUM_NUMERIC)
	{
		const NumericState *s = state;

		return s->overflow != (Datum) 0 ? (const varlena *) DatumGetPointer(s->overflow) : NULL;
	}
	Assert(t->kind == VEXEC_AGG_MINMAX_TEXT);
	return ((const MinMaxState *) state)->any ? (const varlena *) DatumGetPointer(((const MinMaxState *) state)->value) :
		NULL;
}

/* F5: the state of it in a packed group, its value's bytes `offset` bytes past the state */
void
vexec_aggtrans_state_value_at(const VexecAggTrans *t, void *state, uint32 offset)
{
	if (t->kind == VEXEC_AGG_SUM_NUMERIC)
	{
		NumericState *s = state;

		Assert(s->overflow != (Datum) 0);
		s->overflow = UInt32GetDatum(offset);
		return;
	}
	Assert(t->kind == VEXEC_AGG_MINMAX_TEXT && ((MinMaxState *) state)->any);
	((MinMaxState *) state)->value = UInt32GetDatum(offset);
}

bool
vexec_aggtrans_merges(const VexecAggTrans *t, const VexecAggTrans *producer)
{
	switch (t->kind)
	{
		/*
		 * A first stage's own groups, packed and spilled by its device
		 * strategy (§3.11): merged as the transition would have advanced
		 * them, a sum wrapping as int4_sum's does
		 */
		case VEXEC_AGG_COUNT_STAR:
		case VEXEC_AGG_COUNT:
		case VEXEC_AGG_SUM_INT128:
		case VEXEC_AGG_SUM_NUMERIC:
			return producer->kind == t->kind;
		case VEXEC_AGG_SUM_INT:
		case VEXEC_AGG_AVG_INT:
			return producer->kind == t->kind && producer->width == t->width;
		case VEXEC_AGG_SUM_OFFSET:
			return producer->kind == t->kind && producer->offset == t->offset &&
				producer->share == t->share;
		case VEXEC_AGG_COMBINE_COUNT:
			return producer->kind == VEXEC_AGG_COUNT_STAR ||
				producer->kind == VEXEC_AGG_COUNT ||
				producer->kind == VEXEC_AGG_COMBINE_COUNT;
		case VEXEC_AGG_COMBINE_SUM_INT:
			return producer->kind == VEXEC_AGG_SUM_INT ||
				producer->kind == VEXEC_AGG_COMBINE_SUM_INT ||
				producer->kind == VEXEC_AGG_SUM_OFFSET;
		case VEXEC_AGG_COMBINE_AVG_INT:
			return producer->kind == VEXEC_AGG_AVG_INT ||
				producer->kind == VEXEC_AGG_COMBINE_AVG_INT;
		case VEXEC_AGG_COMBINE_INT128:
			return producer->kind == VEXEC_AGG_SUM_INT128 ||
				producer->kind == VEXEC_AGG_COMBINE_INT128;
		case VEXEC_AGG_MINMAX:
			/* the combine function is the transition: the same type's */
			return producer->kind == VEXEC_AGG_MINMAX && producer->cmp == t->cmp &&
				producer->larger == t->larger && producer->width == t->width;
		case VEXEC_AGG_BOOL:
			return producer->kind == VEXEC_AGG_BOOL && producer->is_and == t->is_and;
		case VEXEC_AGG_MINMAX_TEXT:
			/* F5: the combine function is the transition, under the same collation */
			return producer->kind == VEXEC_AGG_MINMAX_TEXT && producer->larger == t->larger &&
				producer->collation == t->collation;
		default:
			return false;
	}
}

/*
 * F29 (pg_vector_executor.md §3.38): whether a producer's state, as it lies,
 * is the state this transition would make of it merged into its initial
 * one (vexec_aggtrans_init(), zeroes) -- the same layout, by value: a
 * count's, a sum's, an average's, an int128 sum's, a by-value minimum's or
 * maximum's, a bool_and's or bool_or's.  Not a numeric sum, nor a text's
 * minimum or maximum, whose values lie after the state.
 */
bool
vexec_aggtrans_state_as_is(const VexecAggTrans *t, const VexecAggTrans *producer)
{
	if (t->statesize != producer->statesize || t->share >= 0 || producer->share >= 0 ||
		!vexec_aggtrans_merges(t, producer))
		return false;
	switch (t->kind)
	{
		case VEXEC_AGG_COMBINE_COUNT:
			return producer->kind == VEXEC_AGG_COUNT_STAR || producer->kind == VEXEC_AGG_COUNT ||
				producer->kind == VEXEC_AGG_COMBINE_COUNT;
		case VEXEC_AGG_COMBINE_SUM_INT:
			return producer->kind == VEXEC_AGG_SUM_INT || producer->kind == VEXEC_AGG_COMBINE_SUM_INT;
		case VEXEC_AGG_COMBINE_AVG_INT:
			return producer->kind == VEXEC_AGG_AVG_INT || producer->kind == VEXEC_AGG_COMBINE_AVG_INT;
		case VEXEC_AGG_COMBINE_INT128:
			return producer->kind == VEXEC_AGG_SUM_INT128 || producer->kind == VEXEC_AGG_COMBINE_INT128;
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_BOOL:
			return producer->kind == t->kind;
		default:
			return false;
	}
}

/*
 * A producer's state into a combining kind's, as the combine function
 * would take the producer's partial state as pg_state() makes it: a NULL
 * one -- a sum of no values, an int8 sum never called -- skipped, as the
 * strict and the non-strict combine functions alike leave the state.
 */
void
vexec_aggtrans_merge(VexecAggTrans *t, AggState *aggstate, void *state,
					 const VexecAggTrans *producer, const void *pstate)
{
	switch (t->kind)
	{
		case VEXEC_AGG_COUNT_STAR:
		case VEXEC_AGG_COUNT:
			count_add((CountState *) state, ((const CountState *) pstate)->n);
			break;
		case VEXEC_AGG_SUM_INT:
			{
				SumIntState *s = state;
				const SumIntState *p = pstate;

				if (!p->any)
					return;
				s->sum = s->any ? wrap_add64(s->sum, p->sum) : p->sum;
				s->any = true;
			}
			break;
		case VEXEC_AGG_AVG_INT:
			{
				AvgIntState *s = state;
				const AvgIntState *p = pstate;

				s->count = wrap_add64(s->count, p->count);
				s->sum = wrap_add64(s->sum, p->sum);
			}
			break;
		case VEXEC_AGG_SUM_INT128:
			{
				Int128State *s = state;
				const Int128State *p = pstate;

				if (!p->called)
					return;
				s->called = true;
				s->n += p->n;
				s->sum += p->sum;
			}
			break;
		case VEXEC_AGG_SUM_OFFSET:
			{
				OffsetState *s = state;
				const OffsetState *p = pstate;

				s->sum = wrap_add64(s->sum, p->sum);
				s->count += p->count;
			}
			break;
		case VEXEC_AGG_SUM_NUMERIC:
			{
				/*
				 * as numeric_avg_combine() adds two states (numeric.c): the
				 * counts, the larger display scale and its count, the sums --
				 * at the larger of their scales, into the int128 or its
				 * overflow numeric -- the packed group's overflow numeric at
				 * the offset from its state its Datum holds (F5).  TPC-H's
				 * Q18 at SF10 spilled the device's groups of numeric sums,
				 * which no merge took (§3.36, "Universal?")
				 */
				NumericState *s = state;
				const NumericState *p = pstate;

				if (!p->called)
					return;
				s->called = true;
				s->nan += p->nan;
				s->pinf += p->pinf;
				s->ninf += p->ninf;
				if (p->maxscale > s->maxscale)
				{
					s->maxscale = p->maxscale;
					s->maxscalecount = p->maxscalecount;
				}
				else if (p->maxscale == s->maxscale)
					s->maxscalecount += p->maxscalecount;
				s->n += p->n;
				if (p->sum != 0)
					numeric_add_scaled(aggstate, s, p->sum, p->accscale);
				if (p->overflow != (Datum) 0)
					numeric_overflow_add(aggstate, s,
										 PointerGetDatum((const char *) pstate + DatumGetUInt32(p->overflow)));
			}
			break;
		case VEXEC_AGG_COMBINE_COUNT:
			count_add((CountState *) state, ((const CountState *) pstate)->n);
			break;
		case VEXEC_AGG_COMBINE_SUM_INT:
			{
				SumIntState *s = state;
				int64		v;

				if (producer->kind == VEXEC_AGG_SUM_OFFSET)
				{
					const OffsetState *p = pstate;

					if (p->count == 0)
						return;
					v = wrap_add64(p->sum, (int64) ((uint64) producer->offset * (uint64) p->count));
				}
				else
				{
					const SumIntState *p = pstate;

					if (!p->any)
						return;
					v = p->sum;
				}
				s->sum = s->any ? add_states(s->sum, v) : v;
				s->any = true;
			}
			break;
		case VEXEC_AGG_COMBINE_AVG_INT:
			{
				AvgIntState *s = state;
				const AvgIntState *p = pstate;

				/* int4_avg_combine() adds them unchecked */
				s->count = wrap_add64(s->count, p->count);
				s->sum = wrap_add64(s->sum, p->sum);
			}
			break;
		case VEXEC_AGG_COMBINE_INT128:
			{
				Int128State *s = state;
				const Int128State *p = pstate;

				if (!p->called)
					return;
				s->called = true;
				if (p->n > 0)
				{
					s->n += p->n;
					s->sum += p->sum;
				}
			}
			break;
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_BOOL:
			{
				const MinMaxState *mp = pstate;
				const BoolState *bp = pstate;
				Datum		v;
				bool		isnull = false;

				if (t->kind == VEXEC_AGG_MINMAX)
				{
					if (!mp->any)
						return;
					v = mp->value;
				}
				else
				{
					if (!bp->any)
						return;
					v = BoolGetDatum(bp->value);
				}
				vexec_aggtrans_advance(t, aggstate, state, &v, &isnull);
			}
			break;
		case VEXEC_AGG_MINMAX_TEXT:
			{
				const MinMaxState *mp = pstate;
				const varlena *vl;

				/* F5: the packed group's text, at the offset from its state that its Datum holds */
				if (!mp->any)
					return;
				vl = (const varlena *) ((const char *) pstate + DatumGetUInt32(mp->value));
				minmax_text(t, aggstate, (MinMaxState *) state, VARDATA_ANY(vl), (int) VARSIZE_ANY_EXHDR(vl));
			}
			break;
		default:
			elog(ERROR, "vexec: a %s state merged into a %s one", producer->kindname, t->kindname);
	}
}

/* ---------------------------------------------------------------------
 * The device strategy (§3.11, "The operators on the device", V8b)
 * ---------------------------------------------------------------------
 */

/*
 * The device's aggregates for a transition over an argument of the device
 * type argtype (VEXEC_DEV_NONE for count(*)): how many, their kinds and
 * result types into aggs -- the argument's and the filter's chunk columns
 * are the node's to set -- or -1 where the device keeps none of this kind's
 * state.  A state with no pointer in it alone, D2's packable kinds, so that
 * a group the table cannot take spills as it lies.
 *
 *	count(*)			COUNT_ALL
 *	count(x)			COUNT
 *	sum(int2, int4)		SUM into INT64, wrapping as int4_sum() does
 *	avg(int2, int4)		COUNT, and SUM into INT64
 *	sum, avg(int8)		COUNT_ALL -- int8_avg_accum()'s state is made by the
 *						first row the transition is called for -- COUNT,
 *						and SUM into DECIMAL128, exact as its int128 is
 *	min, max			MIN, MAX of the by-value type; a float's only with
 *						fast: float8larger() keeps the newer of two values
 *						that compare equal, a -0 and a 0, so the row order
 *						shows in the result's bits, and the device's is not
 *						the rows'
 *	bool_and, bool_or	ALL, ANY over BOOL8
 *	SUM(x + k), H8's	SUM into INT64, and COUNT
 *	min, max of text	MIN, MAX of the STRING under C's collation, its
 *						bytes compared (W12, §3.27): the device's answer
 *						carries the value, made the group's state as the
 *						group is handed up
 *
 * A float's sum and average stay on the CPU in both modes: float8pl()'s
 * overflow error depends on the order the values are added in.
 */
int
vexec_aggtrans_device_aggs(const VexecAggTrans *t, int argtype, bool fast, VexecDevAgg *aggs)
{
	memset(aggs, 0, sizeof(VexecDevAgg) * VEXEC_AGGTRANS_DEVICE_MAX);
	for (int i = 0; i < VEXEC_AGGTRANS_DEVICE_MAX; i++)
	{
		aggs[i].arg = -1;
		aggs[i].filter = -1;
	}
	/*
	 * W9: an aggregate whose combine function is a user's: the device merges
	 * its chunks' groups by its kind, where PostgreSQL's parallel plan would
	 * call that function -- the regression suite's balk(), its combine
	 * function's NULL -- and a whole aggregation on the device would stand in
	 * for its parallel plan
	 */
	if (t->user_combine)
		return -1;
	switch (t->kind)
	{
		case VEXEC_AGG_COUNT_STAR:
			aggs[0].kind = VEXEC_DEV_AGG_COUNT_ALL;
			aggs[0].result = VEXEC_DEV_INT64;
			return 1;
		case VEXEC_AGG_COUNT:
			if (argtype == VEXEC_DEV_NONE)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_COUNT;
			aggs[0].result = VEXEC_DEV_INT64;
			return 1;
		case VEXEC_AGG_SUM_INT:
			if (argtype != VEXEC_DEV_INT16 && argtype != VEXEC_DEV_INT32)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_SUM;
			aggs[0].result = VEXEC_DEV_INT64;
			return 1;
		case VEXEC_AGG_AVG_INT:
			if (argtype != VEXEC_DEV_INT16 && argtype != VEXEC_DEV_INT32)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_COUNT;
			aggs[0].result = VEXEC_DEV_INT64;
			aggs[1].kind = VEXEC_DEV_AGG_SUM;
			aggs[1].result = VEXEC_DEV_INT64;
			return 2;
		case VEXEC_AGG_SUM_INT128:
			if (argtype != VEXEC_DEV_INT64)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_COUNT_ALL;
			aggs[0].result = VEXEC_DEV_INT64;
			aggs[1].kind = VEXEC_DEV_AGG_COUNT;
			aggs[1].result = VEXEC_DEV_INT64;
			aggs[2].kind = VEXEC_DEV_AGG_SUM;
			aggs[2].result = VEXEC_DEV_DECIMAL128;
			return 3;
		case VEXEC_AGG_MINMAX:
			if ((t->cmp == VEXEC_CMP_FLOAT4 || t->cmp == VEXEC_CMP_FLOAT8) && !fast)
				return -1;
			if (argtype == VEXEC_DEV_NONE || argtype == VEXEC_DEV_STRING ||
				argtype == VEXEC_DEV_BOOL8 || argtype == VEXEC_DEV_DECIMAL64 ||
				argtype == VEXEC_DEV_DECIMAL128)
				return -1;
			aggs[0].kind = t->larger ? VEXEC_DEV_AGG_MAX : VEXEC_DEV_AGG_MIN;
			aggs[0].result = argtype;
			return 1;
		case VEXEC_AGG_BOOL:
			if (argtype != VEXEC_DEV_BOOL8)
				return -1;
			aggs[0].kind = t->is_and ? VEXEC_DEV_AGG_ALL : VEXEC_DEV_AGG_ANY;
			aggs[0].result = VEXEC_DEV_BOOL8;
			return 1;
		case VEXEC_AGG_MINMAX_TEXT:
			if (argtype != VEXEC_DEV_STRING || !t->c_collation)
				return -1;
			aggs[0].kind = t->larger ? VEXEC_DEV_AGG_MAX : VEXEC_DEV_AGG_MIN;
			aggs[0].result = VEXEC_DEV_STRING;
			return 1;
		case VEXEC_AGG_SUM_NUMERIC:
			/*
			 * a scaled numeric of 18 digits or fewer: its sum, at its scale,
			 * a DECIMAL128 no chunk's rows overflow; the state's own adds
			 * take it, as a batch's sum
			 */
			if (argtype != VEXEC_DEV_DECIMAL64)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_COUNT_ALL;
			aggs[0].result = VEXEC_DEV_INT64;
			aggs[1].kind = VEXEC_DEV_AGG_COUNT;
			aggs[1].result = VEXEC_DEV_INT64;
			aggs[2].kind = VEXEC_DEV_AGG_SUM;
			aggs[2].result = VEXEC_DEV_DECIMAL128;
			return 3;
		case VEXEC_AGG_SUM_OFFSET:
			if (t->share >= 0)
				return 0;		/* it reads another transition's state */
			if (argtype != VEXEC_DEV_INT16)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_SUM;
			aggs[0].result = VEXEC_DEV_INT64;
			aggs[1].kind = VEXEC_DEV_AGG_COUNT;
			aggs[1].result = VEXEC_DEV_INT64;
			return 2;
			/*
			 * W19 (§3.28): a combining transition of the X1 stages' upper one, where
			 * the device's whole grouping takes both stages with the other
			 * aggregates beside the distinct count: the first stage's aggregates
			 * over the scan's column, whose results merge into the combining
			 * state as the partial states would (vexec_aggtrans_device_merge())
			 */
		case VEXEC_AGG_COMBINE_COUNT:
			if (aggregate_transfn(t->aggref->aggfnoid) == F_INT8INC)
			{
				aggs[0].kind = VEXEC_DEV_AGG_COUNT_ALL;
				aggs[0].result = VEXEC_DEV_INT64;
				return 1;
			}
			if (argtype == VEXEC_DEV_NONE)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_COUNT;
			aggs[0].result = VEXEC_DEV_INT64;
			return 1;
		case VEXEC_AGG_COMBINE_SUM_INT:
			if (argtype != VEXEC_DEV_INT16 && argtype != VEXEC_DEV_INT32)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_SUM;
			aggs[0].result = VEXEC_DEV_INT64;
			return 1;
		case VEXEC_AGG_COMBINE_AVG_INT:
			if (argtype != VEXEC_DEV_INT16 && argtype != VEXEC_DEV_INT32)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_COUNT;
			aggs[0].result = VEXEC_DEV_INT64;
			aggs[1].kind = VEXEC_DEV_AGG_SUM;
			aggs[1].result = VEXEC_DEV_INT64;
			return 2;
		case VEXEC_AGG_COMBINE_INT128:
			if (argtype != VEXEC_DEV_INT64)
				return -1;
			aggs[0].kind = VEXEC_DEV_AGG_COUNT_ALL;
			aggs[0].result = VEXEC_DEV_INT64;
			aggs[1].kind = VEXEC_DEV_AGG_COUNT;
			aggs[1].result = VEXEC_DEV_INT64;
			aggs[2].kind = VEXEC_DEV_AGG_SUM;
			aggs[2].result = VEXEC_DEV_DECIMAL128;
			return 3;
		default:
			return -1;
	}
}

/*
 * A group's device results, v[] in vexec_aggtrans_device_aggs()'s order,
 * merged into its state as the transition would have advanced it over the
 * group's rows: a count added, a sum wrapping as the first stage's does,
 * a minimum compared.
 */
void
vexec_aggtrans_device_merge(VexecAggTrans *t, AggState *aggstate, void *state,
							const VexecAggDevValue *v)
{
	switch (t->kind)
	{
		case VEXEC_AGG_COUNT_STAR:
		case VEXEC_AGG_COUNT:
		case VEXEC_AGG_COMBINE_COUNT:	/* W19: the combining kinds' states the first stage's */
			count_add((CountState *) state, v[0].i64);
			break;
		case VEXEC_AGG_SUM_INT:
		case VEXEC_AGG_COMBINE_SUM_INT:
			if (!v[0].isnull)
			{
				SumIntState *s = state;

				s->sum = s->any ? wrap_add64(s->sum, v[0].i64) : v[0].i64;
				s->any = true;
			}
			break;
		case VEXEC_AGG_AVG_INT:
		case VEXEC_AGG_COMBINE_AVG_INT:
			{
				AvgIntState *s = state;

				s->count = wrap_add64(s->count, v[0].i64);
				if (!v[1].isnull)
					s->sum = wrap_add64(s->sum, v[1].i64);
			}
			break;
		case VEXEC_AGG_SUM_INT128:
		case VEXEC_AGG_COMBINE_INT128:
			{
				Int128State *s = state;

				if (v[0].i64 > 0)
					s->called = true;
				if (v[1].i64 > 0 && !v[2].isnull)
				{
					s->n += v[1].i64;
					s->sum += v[2].i128;
				}
			}
			break;
		case VEXEC_AGG_SUM_NUMERIC:
			{
				NumericState *s = state;

				if (v[0].i64 > 0)
					s->called = true;
				if (v[1].i64 > 0 && !v[2].isnull)
				{
					numeric_count(s, v[2].scale, v[1].i64);
					numeric_add_scaled(aggstate, s, v[2].i128, v[2].scale);
				}
			}
			break;
		case VEXEC_AGG_MINMAX:
		case VEXEC_AGG_BOOL:
			if (!v[0].isnull)
			{
				bool		isnull = false;

				vexec_aggtrans_advance(t, aggstate, state, &v[0].d, &isnull);
			}
			break;
		case VEXEC_AGG_MINMAX_TEXT:
			/* W12: the device's value's bytes, compared and kept as the CPU's are */
			if (!v[0].isnull)
				minmax_text(t, aggstate, (MinMaxState *) state, v[0].bytes, v[0].len);
			break;
		case VEXEC_AGG_SUM_OFFSET:
			if (t->share < 0)
			{
				OffsetState *s = state;

				if (!v[0].isnull)
					s->sum = wrap_add64(s->sum, v[0].i64);
				s->count += v[1].i64;
			}
			break;
		default:
			elog(ERROR, "vexec: a device's %s state", t->kindname);
	}
}
