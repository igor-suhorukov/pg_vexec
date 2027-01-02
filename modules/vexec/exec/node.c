/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * node.c
 *	  What every vector node shares (pg_vector_executor.md §3.6, §3.7,
 *	  §3.9; exec.h).
 *
 * A batch, in three parts:
 *
 *	1. its input: the node's fetch() fills `in` -- from a source, or from
 *	   a vector child's output batch;
 *	2. the eager parts, a batch at a time: the quals up to the first lazy
 *	   one, in order, each over the rows the ones before it passed; the
 *	   eager quals after it, over the same rows, kept per qual; the eager
 *	   targets, over the rows past the eager quals.  A row a kernel could
 *	   not compute joins the batch's redo rows (expr/expr.h);
 *	3. the rows, one a call, in row order, as the consumer asks: a redo
 *	   row is evaluated whole by PostgreSQL's evaluator -- every qual, then
 *	   the projection, from the node's own ExprStates -- which raises where
 *	   PostgreSQL raises; any other row runs the quals from the first lazy
 *	   one on, in order, the eager ones' results read and the lazy ones
 *	   evaluated, and then the target list, the eager entries read from
 *	   their columns and the lazy ones evaluated.
 *
 * So everything PostgreSQL would evaluate for a row, in its order, is
 * either a pure step evaluated ahead or evaluated by PostgreSQL itself when
 * the row is reached; and nothing that can raise or has a side effect runs
 * for a row the consumer never asks for.
 *
 * A row is valid until the next call, the usual rule (§3.6): the result
 * slot's values point into the node's batches, which the next input batch
 * resets.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <sys/resource.h>

#include "access/sysattr.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_proc_d.h"
#include "catalog/pg_type_d.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "common/hashfn.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/optimizer.h"
#include "utils/acl.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/regproc.h"
#include "utils/sortsupport.h"
#include "varatt.h"

#include "cb_explain.h"
#include "vexec_kernels.h"
#include "vexec_vector.h"

#include "vexec.h"
#include "pg_otel_probe_api.h"
#include "batch/batch.h"
#include "exec/exec.h"
#include "exec/keyhash.h"
#include "expr/expr.h"
#include "expr/kernel.h"
#include "motion/motion.h"
#include "source/source.h"

VexecWorkProfile *vexec_active_profile;

static VexecBatch *next_made_batch(PlanState *ps);

void
vexec_check_execute(Oid funcid, Oid roleid)
{
	AclResult	aclresult;

	if (!OidIsValid(funcid))
		return;
	aclresult = object_aclcheck(ProcedureRelationId, funcid, roleid, ACL_EXECUTE);
	if (aclresult != ACLCHECK_OK)
		aclcheck_error(aclresult, OBJECT_FUNCTION, get_func_name(funcid));
	InvokeFunctionExecuteHook(funcid);
}

/*
 * A lazy target's results, kept by the value of the one input column it
 * reads (vexec.enable_row_memo).  The target is computed at a value's first
 * row, in row order as ever, and a later row of the same value takes that
 * result: it is the same, since the target holds no volatile function, no
 * SubPlan and no parameter, and so is a function of that column alone for
 * the statement; and the first row raised whatever a later one would have.
 * Values match by their bytes, never by a collation's equality.  The
 * entries -- their inputs and results copied into the memo's memory -- are
 * dropped together once MEMO_ENTRIES are kept: repeats come near one
 * another in a table's order (in ClickBench's hits, by its sort key, 54% of
 * Referer's values are within 16,384 rows of their last, 40% within its
 * batch of 1,024).  A memo that found fewer than one value in ten again
 * over its first MEMO_PROBATION rows stops.
 */
#define MEMO_SLOTS		32768
#define MEMO_ENTRIES	16384
#define MEMO_PROBATION	8192

typedef struct VexecRowMemoSlot
{
	uint32		hash;
	bool		used;
	bool		in_null;
	bool		out_null;
	Datum		in;
	Datum		out;
} VexecRowMemoSlot;

typedef struct VexecRowMemo
{
	int			col;			/* the input column */
	int16		in_len;
	bool		in_byval;
	int16		out_len;
	bool		out_byval;
	bool		off;			/* stopped: too few repeats */
	int			nentries;
	int64		lookups;
	int64		hits;
	MemoryContext cxt;			/* the entries' inputs and results */
	VexecRowMemoSlot *slots;	/* MEMO_SLOTS of them */
} VexecRowMemo;

void
vexec_node_begin(VexecNode *node, EState *estate)
{
	/*
	 * The planner offers no vector node to EvalPlanQual's plans (§3.3.7);
	 * one that met it anyway raises rather than return a wrong row (§3.9).
	 */
	if (estate->es_epq_active != NULL)
		elog(ERROR, "vexec: a vector node in EvalPlanQual's plan");

	node->mcxt = CurrentMemoryContext;
	if (vexec_profile_work)
		node->profile = palloc0(sizeof(VexecWorkProfile));
	node->layout = vexec_layout_config();
	node->eager_econtext = CreateExprContext(estate);
	node->work = vexec_batch_create(node->mcxt, 0, NULL);
	node->loaded_row = -1;

	/* on a cluster, the segments' figures of vector nodes for EXPLAIN ANALYZE */
	vexec_gp_core_explain_register();
}

/*
 * X10: whether a subtree is kernels' alone, over columns and constants,
 * which compute every row they are asked for and raise nothing.
 */
static bool
kernels_only(const VexecExpr *e)
{
	if (e->kind == VE_VAR || e->kind == VE_CONST)
		return true;
	if (e->kind != VE_CALL && e->kind != VE_RELABEL)
		return false;
	for (int i = 0; i < e->nargs; i++)
		if (!kernels_only(e->args[i]))
			return false;
	return true;
}

static VexecExpr *
share_walk(VexecNode *node, VexecExpr *e, List **seen)
{
	bool		candidate = e->kind == VE_CALL && kernels_only(e);

	if (candidate)
	{
		foreach_ptr(VexecExpr, s, *seen)
		{
			if (s->type->typid == e->type->typid && s->type->typmod == e->type->typmod &&
				s->type->collation == e->type->collation && equal(s->expr, e->expr))
			{
				if (!s->shared)
					node->nshared++;
				s->shared = true;
				return s;
			}
		}
	}
	for (int i = 0; i < e->nargs; i++)
		e->args[i] = share_walk(node, e->args[i], seen);
	if (candidate)
		*seen = lappend(*seen, e);
	return e;
}

/*
 * X10 (§3.18): equal subtrees of the node's eager targets, kernels' alone,
 * made one, computed once a batch for each that asks over the same rows,
 * as Velox computes an expression several of an operator's share once
 * (velox/expression/Expr.h) -- TPC-H Q1's l_extendedprice * (1 - l_discount)
 * in two of its sums.
 */
static void
share_subtrees(VexecNode *node)
{
	List	   *seen = NIL;

	for (int i = 0; i < node->ntargets; i++)
		if (node->targets[i].eager != NULL)
			node->targets[i].eager = share_walk(node, node->targets[i].eager, &seen);
	list_free(seen);
}

static bool
has_param_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, Param))
		return true;
	return expression_tree_walker(node, has_param_walker, context);
}

/*
 * The input column a lazy target is a function of alone, for its memo, and
 * that column's type: one column of the input, no volatile function,
 * SubPlan or parameter; -1 for none.  A cstring has no length to compare
 * by.
 */
static int
memo_column(VexecNode *node, Expr *expr, Oid *type)
{
	List	   *vars;
	Var		   *var = NULL;
	ListCell   *lc;

	if (contain_volatile_functions((Node *) expr) || contain_subplans((Node *) expr) ||
		has_param_walker((Node *) expr, NULL))
		return -1;
	vars = pull_var_clause((Node *) expr, PVC_RECURSE_AGGREGATES | PVC_RECURSE_WINDOWFUNCS |
						   PVC_RECURSE_PLACEHOLDERS);
	foreach(lc, vars)
	{
		Var		   *v = lfirst(lc);

		if (v->varno != node->input_varno || v->varlevelsup != 0 || v->varattno <= 0 ||
			(var != NULL && v->varattno != var->varattno))
			return -1;
		var = v;
	}
	if (var == NULL || get_typlen(var->vartype) == -2)
		return -1;
	*type = var->vartype;
	for (int i = 0; i < node->ninput; i++)
		if (node->input_attnos[i] == var->varattno)
			return i;
	return -1;
}

static VexecRowMemo *
memo_create(VexecNode *node, int col, Oid in_type, Oid out_type)
{
	VexecRowMemo *m = MemoryContextAllocZero(node->mcxt, sizeof(VexecRowMemo));

	m->col = col;
	get_typlenbyval(in_type, &m->in_len, &m->in_byval);
	get_typlenbyval(out_type, &m->out_len, &m->out_byval);
	m->cxt = AllocSetContextCreate(node->mcxt, "vexec row memo", ALLOCSET_DEFAULT_SIZES);
	m->slots = MemoryContextAllocZero(node->mcxt, sizeof(VexecRowMemoSlot) * MEMO_SLOTS);
	return m;
}

/* Only reorder built-in leakproof integer comparisons of input values.
 * Their kernels have comparable cost and cannot raise on a rejected row. */
static bool
adaptive_comparison(VexecExpr *e)
{
	if (!e || e->kind != VE_CALL || e->pack || !e->kernel || e->nargs != 2 ||
		e->funcid >= FirstNormalObjectId || !IsA(e->expr, OpExpr) ||
		exprType((Node *) e->expr) != BOOLOID || !get_func_leakproof(e->funcid))
		return false;
	for (int i = 0; i < 2; i++)
	{
		VexecExpr  *a = e->args[i];
		Oid			type = exprType((Node *) a->expr);

		if ((a->kind != VE_VAR && a->kind != VE_CONST) ||
			(type != INT2OID && type != INT4OID && type != INT8OID))
			return false;
	}
	return true;
}

/* A volatile foreign expression stays a single PostgreSQL expression.
 * In particular, never extract an eager subexpression from a conditional
 * arm or use a registered batch implementation for a volatile function.
 * Lazy evaluation and redo are mutually exclusive for a given lane. */
static void
compile_node_expression(VexecNode *node, VexecCompileContext *cc, Expr *expr,
						bool qual, VexecTop *top)
{
	if (node->css.methods == vexec_foreign_exec_methods() &&
		contain_volatile_functions((Node *) expr))
	{
		MemoryContext old = MemoryContextSwitchTo(cc->mcxt);

		top->expr = expr;
		top->type = vexec_type_make(exprType((Node *) expr), exprTypmod((Node *) expr),
									exprCollation((Node *) expr));
		top->state = qual ? ExecInitQual(list_make1(expr), cc->parent) : ExecInitExpr(expr, cc->parent);
		top->why_lazy = "volatile expression in row order";
		MemoryContextSwitchTo(old);
	}
	else
		vexec_compile_top(cc, expr, qual, top);
}

/*
 * Compile the node's quals and target list against its input: a Var of
 * input_varno reads the input column whose attno it is.
 */
void
vexec_node_compile(VexecNode *node, List *quals, List *tlist)
{
	VexecCompileContext cc;
	int			base = -FirstLowInvalidHeapAttributeNumber;
	int			maxattno = 0;
	ListCell   *lc;
	int			i;

	for (i = 0; i < node->ninput; i++)
		maxattno = Max(maxattno, node->input_attnos[i]);

	memset(&cc, 0, sizeof(cc));
	cc.parent = &node->css.ss.ps;
	cc.input_varno = node->input_varno;
	cc.attno_base = base;
	cc.attno_max = maxattno;
	cc.mcxt = node->mcxt;
	cc.attno_col = palloc(sizeof(int) * (base + maxattno + 1));
	for (i = 0; i < base + maxattno + 1; i++)
		cc.attno_col[i] = -1;
	for (i = 0; i < node->ninput; i++)
		cc.attno_col[node->input_attnos[i] + base] = i;

	node->nquals = list_length(quals);
	node->quals = palloc0(sizeof(VexecTop) * Max(node->nquals, 1));
	node->first_lazy = node->nquals;
	i = 0;
	foreach(lc, quals)
	{
		compile_node_expression(node, &cc, lfirst(lc), true, &node->quals[i]);
		if (node->quals[i].eager == NULL && node->first_lazy == node->nquals)
			node->first_lazy = i;
		i++;
	}
	if (node->nquals >= 2 && node->nquals <= 8 && node->first_lazy == node->nquals)
	{
		node->adaptive = true;
		for (i = 0; i < node->nquals; i++)
		{
			node->qual_order[i] = i;
			node->adaptive &= adaptive_comparison(node->quals[i].eager);
		}
	}
	node->qual_pass = palloc0(sizeof(uint64 *) * Max(node->nquals, 1));

	node->ntargets = list_length(tlist);
	node->targets = palloc0(sizeof(VexecTop) * Max(node->ntargets, 1));
	node->outputs = palloc0(sizeof(VexecVec *) * Max(node->ntargets, 1));
	i = 0;
	foreach(lc, tlist)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, lc);

		compile_node_expression(node, &cc, tle->expr, false, &node->targets[i]);
		if (node->targets[i].eager == NULL)
			node->any_lazy_target = true;
		i++;
	}

	/* a lazy target of one input column: its results kept by that column's value */
	node->row_memo = palloc0(sizeof(VexecRowMemo *) * Max(node->ntargets, 1));
	if (vexec_enable_row_memo && node->any_lazy_target)
	{
		i = 0;
		foreach(lc, tlist)
		{
			TargetEntry *tle = lfirst_node(TargetEntry, lc);
			Oid			type;
			int			col;

			if (node->targets[i].eager == NULL && (col = memo_column(node, tle->expr, &type)) >= 0)
				node->row_memo[i] = memo_create(node, col, type, exprType((Node *) tle->expr));
			i++;
		}
	}
	node->nkernels = cc.nkernels;
	node->nfallbacks = cc.nfallbacks;
	node->nhashed = cc.nhashed;
	node->declared = list_concat(node->declared, cc.declared);
	if (vexec_enable_shared_exprs)
		share_subtrees(node);

	/*
	 * VC14: PostgreSQL's evaluator reads the input's rows -- every column of
	 * each, vexec_node_load_input() -- for a lazy qual or target, its memo
	 * included, and for a fallback step
	 */
	node->needs_input_datums = node->first_lazy < node->nquals || node->any_lazy_target ||
		node->nfallbacks > 0;

	/* the output batch, its columns the targets' */
	{
		VexecType **types = palloc(sizeof(VexecType *) * Max(node->ntargets, 1));

		for (i = 0; i < node->ntargets; i++)
			types[i] = node->targets[i].type;
		node->out = vexec_batch_create(node->mcxt, node->ntargets, types);
	}
}

void
vexec_node_count_fallback(VexecNode *node, int rows)
{
	node->stats.fallback_rows += rows;
}

void
vexec_node_count_kernel(VexecNode *node)
{
	node->stats.kernel_steps++;
}

void
vexec_node_count_declared(VexecNode *node, int rows)
{
	node->stats.declared_rows += rows;
}

/* Point both expression contexts at the input slot. */
static void
set_input_slot(VexecNode *node, ExprContext *econtext, TupleTableSlot *slot)
{
	if (node->input_varno == OUTER_VAR)
		econtext->ecxt_outertuple = slot;
	else
		econtext->ecxt_scantuple = slot;
}

/*
 * Load input row `row` into the input slot, for PostgreSQL's evaluator:
 * every column the node reads, the others NULL.
 */
void
vexec_node_load_input(VexecNode *node, int row)
{
	TupleTableSlot *slot = node->input_slot;
	int			natts = slot->tts_tupleDescriptor->natts;
	int			i;

	if (node->loaded_row == row)
		return;
	ExecClearTuple(slot);
	for (i = 0; i < natts; i++)
	{
		slot->tts_values[i] = (Datum) 0;
		slot->tts_isnull[i] = true;
	}
	for (i = 0; i < node->ninput; i++)
	{
		AttrNumber	attno = node->input_attnos[i];
		bool		isnull;
		Datum		d = vexec_vec_datum(node->work, &node->in->cols[i], row, &isnull);

		if (attno > 0 && attno <= natts)
		{
			slot->tts_values[attno - 1] = d;
			slot->tts_isnull[attno - 1] = isnull;
		}
		else if (attno == SelfItemPointerAttributeNumber && !isnull)
			slot->tts_tid = *(ItemPointer) DatumGetPointer(d);
	}
	ExecStoreVirtualTuple(slot);
	node->loaded_row = row;
}

/*
 * F18 (§3.38): whether the bound's key is one apply_typed_bound() compares
 * as the integers it holds -- a flat column of 8 bytes ordered by
 * PostgreSQL's ssup_datum_signed_cmp(), bigint's, timestamp's and
 * timestamptz's, or of 4 by ssup_datum_int32_cmp(), integer's and date's,
 * in PostgreSQL's own representation -- the bound itself not NULL.
 */
static bool
typed_bound(const VexecSortBound *b, const VexecVec *v)
{
	if (!vexec_enable_typed_bound || b->isnull || v->encoding != VEXEC_FLAT ||
		v->shape.layout != VEXEC_FIXED || v->shape.arrow_values ||
		v->shape.stride != v->shape.width)
		return false;
	return (v->shape.width == 8 && b->ssup.comparator == ssup_datum_signed_cmp) ||
		(v->shape.width == 4 && b->ssup.comparator == ssup_datum_int32_cmp);
}

static inline bool
past_second_bound(VexecSortBound *b, VexecBatch *batch, int row)
{
	bool isnull;
	Datum value = vexec_vec_datum(batch, &batch->cols[b->second_col], row, &isnull);

	return ApplySortComparator(value, isnull, b->second.value, b->second.isnull,
							   &b->second_ssup) > 0;
}

static inline bool
past_batch_bound(VexecSortBound *b, VexecBatch *batch, const VexecVec *v, int row)
{
	bool isnull;
	Datum value = vexec_vec_datum(batch, v, row, &isnull);
	int cmp = ApplySortComparator(value, isnull, b->value, b->isnull, &b->ssup);

	return cmp > 0 || (cmp == 0 && b->pair_active && past_second_bound(b, batch, row));
}

/*
 * F18: apply_bound() over a key typed_bound() takes, a word of rows at a
 * time: each value compared with the bound as the comparator compares them,
 * the order reversed where the sort's is descending, a NULL key past the
 * bound where the order puts NULLs last -- ApplySortComparator()'s rules
 * -- with no Datum made and no comparator called a row.
 */
static int
apply_typed_bound(VexecSortBound *b, VexecBatch *batch, const VexecVec *v, uint64 *active, const uint64 *redo, int n)
{
	bool		reverse = b->ssup.ssup_reverse;
	int			removed = 0;

	for (int w = 0; w < VEXEC_WORDS(n); w++)
	{
		int			base = w * 64;
		int			rows = Min(64, n - base);
		uint64		live = active[w] & (redo != NULL ? ~redo[w] : ~UINT64CONST(0));
		uint64		past = 0;

		if (rows < 64)
			live &= (UINT64CONST(1) << rows) - 1;
		if (live == 0)
			continue;
		b->typed += pg_popcount64(live);
		if (v->shape.width == 8)
		{
			const int64 *x = (const int64 *) v->values + base;
			int64		bound = DatumGetInt64(b->value);

			if (reverse)
				for (int i = 0; i < rows; i++)
					past |= (uint64) (x[i] < bound) << i;
			else
				for (int i = 0; i < rows; i++)
					past |= (uint64) (x[i] > bound) << i;
		}
		else
		{
			const int32 *x = (const int32 *) v->values + base;
			int32		bound = DatumGetInt32(b->value);

			if (reverse)
				for (int i = 0; i < rows; i++)
					past |= (uint64) (x[i] < bound) << i;
			else
				for (int i = 0; i < rows; i++)
					past |= (uint64) (x[i] > bound) << i;
		}
		if (v->validity != NULL)
		{
			uint64		nulls = ~v->validity[w];

			past &= ~nulls;
			if (!b->ssup.ssup_nulls_first)
				past |= nulls;
		}
		if (b->pair_active)
		{
			/* The typed first-key bound is non-NULL. Read the second
			 * column only on non-NULL first keys equal to it. */
			uint64 candidates = live & ~past;

			if (v->validity != NULL)
				candidates &= v->validity[w];
			while (candidates != 0)
			{
				int bit = pg_rightmost_one_pos64(candidates);
				int row = base + bit;
				bool tied = v->shape.width == 8 ?
					((const int64 *) v->values)[row] == DatumGetInt64(b->value) :
					((const int32 *) v->values)[row] == DatumGetInt32(b->value);

				if (tied && past_second_bound(b, batch, row))
					past |= UINT64CONST(1) << bit;
				candidates &= candidates - 1;
			}
		}
		past &= live;
		active[w] &= ~past;
		removed += pg_popcount64(past);
	}
	b->removed += removed;
	return removed;
}

/*
 * A VecSort's running bound over the rows of `active` (H6, vecsort.c): a
 * row whose bound key is strictly past the bound is one the sort would
 * discard, and leaves `active`; a row PostgreSQL's evaluator is to decide,
 * in `redo`, stays.  How many left.
 */
static int
apply_bound(VexecNode *node, uint64 *active, const uint64 *redo, int n)
{
	VexecSortBound *b = node->bound;
	const VexecVec *v = &node->in->cols[node->bound_col];
	MemoryContext old;
	int			removed = 0;
	int			row;

	if (!b->active)
		return 0;
	if (typed_bound(b, v))
		return apply_typed_bound(b, node->in, v, active, redo, n);
	old = MemoryContextSwitchTo(b->tmpcxt);
	for (row = 0; row < n; row++)
	{
		if (!vexec_bit(active, row) || (redo != NULL && vexec_bit(redo, row)))
			continue;
		if (past_batch_bound(b, node->in, v, row))
		{
			vexec_bit_clear(active, row);
			removed++;
		}
	}
	MemoryContextSwitchTo(old);
	MemoryContextReset(b->tmpcxt);
	b->removed += removed;
	return removed;
}

/*
 * X6: a VecHashJoin's inner keys over the rows of `active` (exec.h): a row
 * whose key no inner row has, or NULL, leaves `active`; a row PostgreSQL's
 * evaluator is to decide, in `redo`, stays.  How many left.  Where it keeps
 * more than 70% of the rows it checks, it is off for the next
 * VEXEC_JOIN_FILTER_OFF batches, as ClickHouse's runtime filter is.
 */
static int
apply_join_filter(VexecNode *node, uint64 *active, const uint64 *redo, int n)
{
	VexecJoinFilter *f = node->jfilter;
	const VexecVec *v = &node->in->cols[node->jfilter_col];
	int			width = v->encoding == VEXEC_FLAT && v->shape.layout == VEXEC_FIXED &&
		!v->shape.arrow_values && v->shape.stride == v->shape.width ? v->shape.width : 0;
	int16		typlen = v->type->typlen;
	int			checked = 0;
	int			removed = 0;

	if (!f->active)
		return 0;
	if (f->off > 0)
	{
		f->off--;
		f->off_batches++;
		return 0;
	}
	VEXEC_FOREACH_ROW(active, n, row)
	{
		int64		key;
		bool		isnull;

		if (redo != NULL && vexec_bit(redo, row))
			continue;
		checked++;
		if (width == 8 || width == 4 || width == 2)
		{
			isnull = v->validity != NULL && !vexec_bit(v->validity, row);
			key = width == 8 ? ((const int64 *) v->values)[row] :
				width == 4 ? ((const int32 *) v->values)[row] :
				((const int16 *) v->values)[row];
		}
		else
		{
			Datum		d = vexec_vec_datum(node->in, v, row, &isnull);

			key = typlen == 8 ? DatumGetInt64(d) :
				typlen == 4 ? DatumGetInt32(d) : DatumGetInt16(d);
		}
		if (isnull || !vexec_join_filter_has(f, key))
		{
			vexec_bit_clear(active, row);
			removed++;
		}
	}
	f->removed += removed;
	if (checked > 0 && (int64) (checked - removed) * 10 > (int64) checked * 7)
		f->off = VEXEC_JOIN_FILTER_OFF;
	return removed;
}

/* Whether one row is past the running bound, after the lazy quals (H6). */
static bool
row_past_bound(VexecNode *node, int row)
{
	VexecSortBound *b = node->bound;
	MemoryContext old;
	bool		past;

	if (!b->active)
		return false;
	old = MemoryContextSwitchTo(b->tmpcxt);
	past = past_batch_bound(b, node->in, &node->in->cols[node->bound_col], row);
	MemoryContextSwitchTo(old);
	MemoryContextReset(b->tmpcxt);
	if (past)
		b->removed++;
	return past;
}

/*
 * PQ21 (pg_vector_executor.md §3.40): how a node's eager programs read its
 * input column `col` -- *use the nested layout its kernels read it in (a
 * kernel's nested_arg of nested_layout), -1 where anything reads it another
 * way, 0 where nothing reads it but as an output or a NULL test, which take
 * its Datums and its validity whatever its layout
 */
static void
nested_use_walk(const VexecExpr *e, const VexecExpr *parent, int argno, int col, int *use)
{
	if (e == NULL || *use < 0)
		return;
	if (e->kind == VE_VAR)
	{
		int			want = 0;

		if (e->col != col || parent == NULL || parent->kind == VE_NULLTEST)
			return;
		if (parent->kind == VE_CALL && parent->kernel != NULL && parent->kernel->nested_layout != 0 &&
			parent->kernel->nested_arg == argno)
			want = parent->kernel->nested_layout;
		if (parent->kind == VE_VECTOR_UDF)
		{
			uint32 flags = parent->vector->flags;

			if ((flags & VEXEC_VECTOR_INPUT_LIST) && OidIsValid(get_element_type(e->type->basetype)))
				want = VEXEC_LIST;
			else if ((flags & VEXEC_VECTOR_INPUT_STRUCT) && type_is_rowtype(e->type->basetype))
				want = VEXEC_STRUCT;
			else if ((flags & VEXEC_VECTOR_INPUT_MAP) &&
					 (e->type->basetype == JSONBOID || strcmp(e->type->name, "hstore") == 0))
				want = VEXEC_MAP;
		}
		*use = want == 0 || (*use > 0 && *use != want) ? -1 : want;
		return;
	}
	for (int a = 0; a < e->nargs; a++)
		nested_use_walk(e->args[a], e, a, col, use);
}

int
vexec_node_nested_use(VexecNode *node, int col)
{
	int			use = 0;

	for (int q = 0; q < node->nquals && use >= 0; q++)
		nested_use_walk(node->quals[q].eager, NULL, 0, col, &use);
	for (int q = 0; q < node->ntargets && use >= 0; q++)
		nested_use_walk(node->targets[q].eager, NULL, 0, col, &use);
	for (int q = 0; node->out_nested && q < node->ntargets && use >= 0; q++)
	{
		const VexecExpr *e = node->targets[q].eager;
		int requested = node->out_nested[q];

		if (requested && e && e->kind == VE_VAR && e->col == col)
			use = use && use != requested ? -1 : requested;
	}
	return use;
}

/*
 * PQ21: a vector parent's input columns its kernels alone read in a nested
 * layout -- none of `excluded`, which it reads otherwise -- handed up by the
 * child as they are, which a scan then asks its source for (vecscan.c)
 */
void
vexec_node_parent_nested(VexecNode *parent, VexecNode *child, const bool *excluded)
{
	for (int c = 0; c < parent->ninput && c < child->ntargets; c++)
	{
		int			use;

		if (excluded != NULL && excluded[c])
			continue;
		use = vexec_node_nested_use(parent, c);
		if (use <= 0)
			continue;
		if (child->out_nested == NULL)
			child->out_nested = MemoryContextAllocZero(child->mcxt, Max(child->ntargets, 1));
		child->out_nested[c] = (uint8) use;
	}
	if (child->css.methods == vexec_result_exec_methods() && child->out_nested)
		vexec_result_request_nested(child);
}

/* The layouts that hold a value's bytes, which a scan may keep (VC14). */
#define BYTES_LAYOUT(l) ((l) == VEXEC_DATUM || (l) == VEXEC_VIEW || (l) == VEXEC_OFFSETS)

/*
 * VC14: the input's columns a scan kept in its source's layout, in the
 * format's at the rows `active` and `redo` alone (convert.c,
 * vexec_vec_convert_rows()), in the input batch's memory: the rows past the
 * eager quals, and those PostgreSQL's evaluator redoes, are the only ones
 * it reads.  A column whose values the format's layout cannot hold stays
 * as it is, read a value at a time (vexec_vec_datum()).
 */
static void
convert_kept(VexecNode *node, const uint64 *active, const uint64 *redo)
{
	VexecBatch *in = node->in;
	int			n = in->nrows;
	uint64	   *rows = vexec_bits_copy(node->work, active, n);
	int			i;

	vexec_bits_or_into(rows, redo, n);
	for (i = 0; i < in->ncols; i++)
	{
		VexecVec   *v = &in->cols[i];
		VexecShape	target;

		vexec_type_shape(v->type, &node->layout, &target);
		/* PQ21 (§3.40): a nested column, its source's Datums at those rows */
		if (VEXEC_NESTED_LAYOUT(v->shape.layout))
		{
			VexecShape	datum = {VEXEC_DATUM, false, 0, 0, 0};

			(void) vexec_vec_convert_rows(in, v, &datum, rows);
		}
		else if (BYTES_LAYOUT(target.layout) && BYTES_LAYOUT(v->shape.layout) &&
				 !vexec_shape_equal(&v->shape, &target))
			(void) vexec_vec_convert_rows(in, v, &target, rows);
	}
	node->stats.text_converted += vexec_bits_count(rows, n);
}

/* The rows past the quals so far: those they passed, and those to redo. */
static int
rows_kept(VexecNode *node, uint64 *active, uint64 *redo, int n)
{
	return vexec_bits_count(vexec_bits_andnot(node->work, active, redo, n), n) +
		vexec_bits_count(redo, n);
}

/*
 * VC2: the input's steps up to `upto` read from the scan's source, for the
 * rows of `active` and `redo` (NULL: none) -- those PostgreSQL's evaluator
 * redoes read every column.  False, nothing read, where there is no such
 * row: nothing reads a later step's columns of a batch none of whose rows
 * is left.
 */
static bool
load_steps(VexecNode *node, int upto, const uint64 *active, const uint64 *redo, int n)
{
	uint64	   *rows;

	if (node->steps_loaded > upto)
		return true;
	rows = vexec_bits_copy(node->work, active, n);
	if (redo != NULL)
		vexec_bits_or_into(rows, redo, n);
	if (!vexec_bits_any(rows, n))
		return false;
	while (node->steps_loaded <= upto)
		node->load_step(node, node->steps_loaded++, rows);
	/*
	 * a row a fallback step loaded holds the steps' placeholders, NULLs: the
	 * next read of it loads it again
	 */
	node->loaded_row = -1;
	return true;
}

/* Periodically evaluate each comparison on the same population, using its
 * mask in this batch's answer as well as ranking it for subsequent batches. */
static uint64 *
sample_comparisons(VexecNode *node, VexecEval *ev, uint64 *active)
{
	int			counts[8];
	uint64	   *result = active;

	for (int i = 0; i < node->nquals; i++)
	{
		uint64	   *pass = vexec_eval_qual(ev, node->quals[i].eager, active);
		int			j = i;

		result = vexec_bits_and(ev->work, result, pass, ev->nrows);
		counts[i] = vexec_bits_count(pass, ev->nrows);
		while (j > 0 && counts[node->qual_order[j - 1]] > counts[i])
		{
			node->qual_order[j] = node->qual_order[j - 1];
			j--;
		}
		node->qual_order[j] = i;
	}
	return result;
}

/* The eager parts of the batch now in `in` (above, part 2). */
static void
eval_batch(VexecNode *node)
{
	VexecEval	ev;
	int			n = node->in->nrows;
	uint64	   *active;
	int			i;
	int			selected;
	int			rechecked;
	int			nrecheck = Min(node->nrecheck, node->first_lazy);
	int			bounded = 0;
	bool		targets_consumed;

	memset(&ev, 0, sizeof(ev));
	ev.node = node;
	ev.in = node->in;
	ev.work = node->work;
	ev.nrows = n;
	ev.redo = vexec_bitmap_alloc(node->work, n, false);
	ev.exact = true;
	ev.econtext = node->eager_econtext;
	set_input_slot(node, node->eager_econtext, node->input_slot);

	/* the input's rows, less a vector child's rows still to be resolved */
	active = vexec_bits_copy(node->work, node->in->selection, n);
	if (node->child_redo != NULL)
		active = vexec_bits_andnot(node->work, active, node->child_redo, n);
	/*
	 * a VecSort's running bound before the quals, where no source checked it;
	 * its column read first where it comes in a later step (VC2)
	 */
	node->bound_waited = false;
	if (node->bound != NULL && node->bound->before_quals && !node->bound_in_source)
	{
		/* F19: after them, where the condition cache has yet to see the batch's granule whole */
		if (node->bound_waits != NULL && node->bound_waits(node))
			node->bound_waited = true;
		else
		{
			int step = node->nsteps ? node->in_step[node->bound_col] : 0;

			if (node->nsteps && node->bound->second_attno)
				step = Max(step, node->in_step[node->bound->second_col]);
			if (node->nsteps == 0 || load_steps(node, step, active, NULL, n))
				(void) apply_bound(node, active, NULL, n);
		}
	}
	/* a VecHashJoin's inner keys before the quals, where none may raise (X6) */
	if (node->jfilter != NULL && node->jfilter->before_quals && !node->jfilter_in_source &&
		(node->nsteps == 0 || load_steps(node, node->in_step[node->jfilter_col], active, NULL, n)))
		(void) apply_join_filter(node, active, NULL, n);
	selected = vexec_bits_count(active, n);

	/*
	 * the eager prefix of the quals: each over the rows the ones before
	 * passed; the rows a bitmap's conditions keep, counted.  VC2: a qual's
	 * columns read from the source's later steps first, for those rows --
	 * where none is left, the quals after it decide none, and no later step
	 * is read.
	 */
	rechecked = selected;
	if (node->adaptive && node->nsteps == 0 && node->nrecheck == 0 && selected >= 64 &&
		(node->qual_batches++ % 64) == 0)
		active = sample_comparisons(node, &ev, active);
	else
	{
		for (i = 0; i < node->first_lazy; i++)
		{
			int			q = node->adaptive && node->nsteps == 0 && node->nrecheck == 0
				? node->qual_order[i] : i;

			if (node->nsteps > 0 && !load_steps(node, node->qual_step[i], active, ev.redo, n))
				break;
			active = vexec_eval_qual(&ev, node->quals[q].eager, active);
			if (i + 1 == nrecheck && node->css.ss.ps.instrument)
				rechecked = rows_kept(node, active, ev.redo, n);
		}
	}
	/* VC2: every column the source has left, for the rows past the prefix */
	if (node->nsteps > 0)
		(void) load_steps(node, node->nsteps - 1, active, ev.redo, n);

	/*
	 * or after them, where every qual is eager; with a lazy one, a row is
	 * checked once the lazy quals have passed it (vexec_node_exec())
	 */
	node->quals_left = vexec_bits_any(active, n);
	if (node->bound != NULL && (!node->bound->before_quals || node->bound_waited) &&
		node->first_lazy == node->nquals)
		bounded = apply_bound(node, active, ev.redo, n);
	/* or after them (X6; vexec_scan_set_join_filter() asks every one eager) */
	if (node->jfilter != NULL && !node->jfilter->before_quals)
		bounded += apply_join_filter(node, active, ev.redo, n);

	/*
	 * VC14: text the scan kept as its source handed it, made the format's
	 * where PostgreSQL's evaluator is to read it: at the rows past the eager
	 * prefix and those it redoes, the only ones it reads from here on
	 */
	if (node->in_kept > 0 && node->needs_input_datums && node->steps_loaded == node->nsteps)
		convert_kept(node, active, ev.redo);

	/*
	 * the eager quals after the first lazy one, over the same rows; none
	 * where a step of the source's was left unread, no row being left (VC2)
	 */
	ev.exact = false;
	for (i = node->first_lazy; i < node->nquals; i++)
		node->qual_pass[i] = node->quals[i].eager == NULL ? NULL :
			node->steps_loaded < node->nsteps ? vexec_bitmap_alloc(node->work, n, false) :
			vexec_eval_qual(&ev, node->quals[i].eager, active);

	/*
	 * The eager targets, over the rows past the eager quals; none where no
	 * row is, so that nothing of them is evaluated for none.
	 */
	targets_consumed = node->consume_targets && node->consume_targets(node, active, ev.redo);
	for (i = 0; i < node->ntargets; i++)
	{
		ev.exact = node->first_lazy == node->nquals &&
			!(node->target_inexact != NULL && node->target_inexact[i]);
		node->outputs[i] = !targets_consumed && node->targets[i].eager && vexec_bits_any(active, n) ?
			vexec_eval(&ev, node->targets[i].eager, active) : NULL;
	}

	node->redo = ev.redo;
	node->candidates = vexec_bits_andnot(node->work, active, ev.redo, n);
	/* F7: a scan's condition cache learns the batch's granule's rows (vecscan.c) */
	if (node->after_eval != NULL)
		node->after_eval(node);

	/* what the eager quals removed, for EXPLAIN ANALYZE */
	if (node->css.ss.ps.instrument)
	{
		int			kept = vexec_bits_count(node->candidates, n) + vexec_bits_count(ev.redo, n);

		InstrCountFiltered2(node, Max(selected - rechecked, 0));
		InstrCountFiltered1(node, Max(rechecked - kept - bounded, 0));
	}
	node->stats.redo_rows += vexec_bits_count(ev.redo, n);
}

/* The next input batch with rows in it, and its eager parts; false at the end. */
static bool
next_input_batch(VexecNode *node)
{
	vexec_pool_kick();		/* F3: the leader's pool workers started, as its fragment first runs */
	for (;;)
	{
		vexec_batch_reset(node->work);
		node->candidates = NULL;
		node->redo = NULL;
		node->child_redo = NULL;
		node->loaded_row = -1;
		node->ran = true;
		node->in_kept = 0;
		node->steps_loaded = 0;
		if (!node->fetch(node))
			return false;
		if (node->in->nrows == 0)
			continue;
		/* VC2: the first step comes with the batch */
		if (node->nsteps > 0)
			node->steps_loaded = 1;
		node->stats.batches++;
		node->stats.rows_in += node->in->nrows;
		eval_batch(node);
		node->have_batch = true;
		node->next_row = 0;
		return true;
	}
}

/*
 * Only profiled batches enter this scope. Exclude nested profiled batches
 * from the parent's backend CPU. Native children are included. Always
 * restore the caller, including on cancellation or a caught SQL error.
 */
static int64
backend_cpu_us(void)
{
	struct rusage u;

	if (getrusage(RUSAGE_SELF, &u) != 0)
		return -1;
	return ((int64) u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000 +
		u.ru_utime.tv_usec + u.ru_stime.tv_usec;
}

static bool
profile_batch(VexecNode *node, VexecBatch **made)
{
	VexecWorkProfile *previous = vexec_active_profile;
	VexecWorkProfile *current = node->profile;
	int64		start = backend_cpu_us();
	bool		ok;

	PG_TRY();
	{
		vexec_active_profile = current;
		if (made)
		{
			*made = next_made_batch(&node->css.ss.ps);
			ok = *made != NULL;
		}
		else
			ok = next_input_batch(node);
	}
	PG_FINALLY();
	{
		int64		end = backend_cpu_us();

		vexec_active_profile = previous;
		if (start >= 0 && end >= start)
		{
			current->cpu_us += end - start;
			if (previous)
				previous->cpu_us -= end - start;
			current->sampled = true;
		}
	}
	PG_END_TRY();
	return ok;
}

static inline bool
next_batch(VexecNode *node)
{
	if (unlikely(node->profile != NULL))
		return profile_batch(node, NULL);
	return next_input_batch(node);
}

/*
 * The next input batch and its eager parts, for a node that consumes its
 * input itself, as VecAgg does: false at the end.
 */
bool
vexec_node_next_input(VexecNode *node)
{
	return next_batch(node);
}

/*
 * A row without a projection: the node's target list is its input row as
 * it is -- or empty, as a Result's under ORCA's count(*) is, whose input
 * still has the columns the quals read.
 */
TupleTableSlot *
vexec_node_unprojected(VexecNode *node, TupleTableSlot *input)
{
	TupleTableSlot *result = node->css.ss.ps.ps_ResultTupleSlot;

	if (result->tts_tupleDescriptor->natts == 0)
	{
		ExecClearTuple(result);
		return ExecStoreVirtualTuple(result);
	}
	return ExecCopySlot(result, input);
}

/* Why row_by_postgres() gave no row. */
typedef enum RowGone
{
	ROW_BY_QUAL,				/* the plan's quals rejected it */
	ROW_BY_RECHECK,				/* a bitmap's conditions did */
	ROW_BY_INPUT				/* resolving its input gave none */
} RowGone;

/*
 * A row through PostgreSQL's evaluator alone: every qual, then the
 * projection, from the node's own ExprStates.  NULL when a qual rejects
 * it.  A row of child_redo is resolved first -- by the vector child, or by
 * the node's resolve_input.  *gone says why it gave no row.
 */
static TupleTableSlot *
row_by_postgres(VexecNode *node, int row, RowGone *gone)
{
	ExprContext *econtext = node->css.ss.ps.ps_ExprContext;
	ProjectionInfo *proj = node->css.ss.ps.ps_ProjInfo;
	TupleTableSlot *input;

	*gone = ROW_BY_INPUT;
	if (node->child_redo != NULL && vexec_bit(node->child_redo, row))
	{
		if (node->resolve_input != NULL)
		{
			/* the node's own: its input row, loaded, or none */
			input = node->resolve_input(node, row);
			if (input == NULL)
				return NULL;
		}
		else
		{
			input = vexec_resolve_row(node->vec_child, row);
			if (input == NULL)
				return NULL;
			node->loaded_row = -1;
		}
	}
	else
	{
		vexec_node_load_input(node, row);
		input = node->input_slot;
	}
	set_input_slot(node, econtext, input);
	*gone = ROW_BY_RECHECK;
	if (node->recheck_qual != NULL && !ExecQual(node->recheck_qual, econtext))
		return NULL;
	*gone = ROW_BY_QUAL;
	if (node->css.ss.ps.qual != NULL && !ExecQual(node->css.ss.ps.qual, econtext))
		return NULL;
	if (proj != NULL)
		return ExecProject(proj);
	return vexec_node_unprojected(node, input);
}

/*
 * The quals from the first lazy one on, in order, for one row: the eager
 * ones' results read, the lazy ones evaluated by PostgreSQL.  The first
 * that rejects the row, or -1.
 */
static int
lazy_qual_rejecting(VexecNode *node, int row)
{
	ExprContext *econtext = node->css.ss.ps.ps_ExprContext;
	int			i;

	for (i = node->first_lazy; i < node->nquals; i++)
	{
		if (node->quals[i].eager != NULL)
		{
			if (!vexec_bit(node->qual_pass[i], row))
				return i;
			continue;
		}
		vexec_node_load_input(node, row);
		set_input_slot(node, econtext, node->input_slot);
		node->stats.lazy_rows++;
		if (!ExecQual(node->quals[i].state, econtext))
			return i;
	}
	return -1;
}

/*
 * A memo's input value, as the row holds it.  A varlena is compared by its
 * bytes as stored -- its header, a compressed value's compressed bytes, a
 * TOAST pointer -- never detoasted: what a function returns may depend on
 * how a value is stored, as pg_column_compression(), pg_column_size() and
 * pg_column_toast_chunk_id() do, so only a value stored alike is the same.
 */
static Datum
memo_input(VexecNode *node, VexecRowMemo *m, int row, bool *isnull)
{
	return vexec_vec_datum(node->work, &node->in->cols[m->col], row, isnull);
}

static uint32
memo_hash(VexecRowMemo *m, Datum d, bool isnull)
{
	if (isnull)
		return 0x9e3779b9;
	if (m->in_len == -1)
		return vexec_hash_bytes(DatumGetPointer(d), VARSIZE_ANY(DatumGetPointer(d)));
	if (m->in_byval)
		return murmurhash32((uint32) DatumGetUInt64(d) ^ (uint32) (DatumGetUInt64(d) >> 32));
	return vexec_hash_bytes(DatumGetPointer(d), m->in_len);
}

static bool
memo_equal(VexecRowMemo *m, const VexecRowMemoSlot *s, Datum d, bool isnull)
{
	if (s->in_null || isnull)
		return s->in_null && isnull;
	if (m->in_len == -1)
	{
		const char *a = DatumGetPointer(s->in);
		const char *b = DatumGetPointer(d);

		return VARSIZE_ANY(a) == VARSIZE_ANY(b) && memcmp(a, b, VARSIZE_ANY(a)) == 0;
	}
	if (m->in_byval)
		return s->in == d;
	return memcmp(DatumGetPointer(s->in), DatumGetPointer(d), m->in_len) == 0;
}

/*
 * Lazy target i for one row through its memo: a value met before takes its
 * result; another is computed, at this row, by PostgreSQL's evaluator, and
 * kept.
 */
static Datum
memo_eval(VexecNode *node, int i, int row, bool *isnull)
{
	VexecRowMemo *m = node->row_memo[i];
	ExprContext *econtext = node->css.ss.ps.ps_ExprContext;
	bool		in_null;
	Datum		in = memo_input(node, m, row, &in_null);
	uint32		hash = memo_hash(m, in, in_null);
	uint32		k;
	VexecRowMemoSlot *s;
	Datum		out;
	MemoryContext old;

	m->lookups++;
	for (k = hash & (MEMO_SLOTS - 1);; k = (k + 1) & (MEMO_SLOTS - 1))
	{
		s = &m->slots[k];
		if (!s->used)
			break;
		if (s->hash == hash && memo_equal(m, s, in, in_null))
		{
			m->hits++;
			node->stats.memo_rows++;
			*isnull = s->out_null;
			return s->out;
		}
	}

	vexec_node_load_input(node, row);
	set_input_slot(node, econtext, node->input_slot);
	out = ExecEvalExprSwitchContext(node->targets[i].state, econtext, isnull);

	if (m->lookups == MEMO_PROBATION && m->hits * 10 < m->lookups)
	{
		/* too few repeats to pay for the lookups: the memo stops */
		m->off = true;
		MemoryContextReset(m->cxt);
		return out;
	}
	if (m->nentries >= MEMO_ENTRIES)
	{
		MemoryContextReset(m->cxt);
		memset(m->slots, 0, sizeof(VexecRowMemoSlot) * MEMO_SLOTS);
		m->nentries = 0;
		s = &m->slots[hash & (MEMO_SLOTS - 1)];
	}
	old = MemoryContextSwitchTo(m->cxt);
	s->used = true;
	s->hash = hash;
	s->in_null = in_null;
	s->in = in_null ? (Datum) 0 : datumCopy(in, m->in_byval, m->in_len);
	s->out_null = *isnull;
	s->out = *isnull ? (Datum) 0 : datumCopy(out, m->out_byval, m->out_len);
	MemoryContextSwitchTo(old);
	m->nentries++;
	return out;
}

/*
 * The target list for one row: the eager entries read, the lazy evaluated
 * in the row's memory, as ExecProject evaluates a target.  Never in the
 * query's: a function's fn_mcxt is the query's memory, and a function that
 * keeps state in fn_extra may take what is allocated there for its own --
 * PostGIS's caches keep a geometry allocated there by reference, and free
 * it later.
 */
static TupleTableSlot *
project_row(VexecNode *node, int row)
{
	TupleTableSlot *slot = node->css.ss.ps.ps_ResultTupleSlot;
	ExprContext *econtext = node->css.ss.ps.ps_ExprContext;
	int			i;

	ExecClearTuple(slot);
	for (i = 0; i < node->ntargets; i++)
	{
		if (node->outputs[i] != NULL)
			slot->tts_values[i] = vexec_vec_datum(node->work, node->outputs[i], row,
												  &slot->tts_isnull[i]);
		else if (node->row_memo != NULL && node->row_memo[i] != NULL && !node->row_memo[i]->off)
			slot->tts_values[i] = memo_eval(node, i, row, &slot->tts_isnull[i]);
		else
		{
			vexec_node_load_input(node, row);
			set_input_slot(node, econtext, node->input_slot);
			slot->tts_values[i] = ExecEvalExprSwitchContext(node->targets[i].state, econtext,
															&slot->tts_isnull[i]);
		}
	}
	return ExecStoreVirtualTuple(slot);
}

/*
 * Visit candidates and both kinds of redo row in input order. Search their
 * union a word at a time: searching each bitmap to the end separately would
 * rescan the entire empty redo suffix for every passing row.
 */
static int
next_row(VexecNode *node)
{
	int			n = node->in->nrows;
	int			from = node->next_row;
	uint64		mask = ~UINT64CONST(0) << (from & 63);

	for (int w = from >> 6; w < VEXEC_WORDS(n); w++)
	{
		uint64		rows = node->candidates[w] | node->redo[w];

		if (node->child_redo != NULL)
			rows |= node->child_redo[w];
		rows &= mask;
		if (rows)
		{
			int			row = w * 64 + pg_rightmost_one_pos64(rows);

			return row < n ? row : -1;
		}
		mask = ~UINT64CONST(0);
	}
	return -1;
}

/* The row interface: the node's next row, or an empty slot at the end. */
TupleTableSlot *
vexec_node_exec(VexecNode *node)
{
	ExprContext *econtext = node->css.ss.ps.ps_ExprContext;
	TupleTableSlot *slot;

	for (;;)
	{
		int			row;

		ResetExprContext(econtext);
		if (!node->have_batch)
		{
			if (node->finished || !next_batch(node))
			{
				node->finished = true;
				return ExecClearTuple(node->css.ss.ps.ps_ResultTupleSlot);
			}
		}
		row = next_row(node);
		if (row < 0)
		{
			node->have_batch = false;
			continue;
		}
		node->next_row = row + 1;

		if ((node->redo != NULL && vexec_bit(node->redo, row)) ||
			(node->child_redo != NULL && vexec_bit(node->child_redo, row)))
		{
			RowGone		gone;

			slot = row_by_postgres(node, row, &gone);
			if (slot == NULL)
			{
				/*
				 * A row its input gave none for is no filter's here: the
				 * vector child counted it (vexec_resolve_row()), and a join
				 * row its join quals decided against is no filter's.
				 */
				if (gone == ROW_BY_RECHECK)
					InstrCountFiltered2(node, 1);
				else if (gone == ROW_BY_QUAL)
					InstrCountFiltered1(node, 1);
				continue;
			}
			return slot;
		}
		if (node->first_lazy < node->nquals)
		{
			int			rejecting = lazy_qual_rejecting(node, row);

			if (rejecting >= 0)
			{
				if (rejecting < node->nrecheck)
					InstrCountFiltered2(node, 1);
				else
					InstrCountFiltered1(node, 1);
				continue;
			}
			if (node->bound != NULL && !node->bound->before_quals && row_past_bound(node, row))
				continue;
		}
		return project_row(node, row);
	}
}

/*
 * Whether the node can hand batches to a vector parent: every qual and
 * target of it eager, and its input batches -- a VecResult's child hands
 * them up too.  A VecAgg's targets are its aggregates' inputs, not its
 * output: it hands up batches it makes itself (next_out), where it can.
 */
bool
vexec_node_batchable(VexecNode *node)
{
	if (node->next_out != NULL)
		return true;
	return node->kind != VEXEC_NODE_AGG && node->kind != VEXEC_NODE_WINDOW &&
		node->kind != VEXEC_NODE_STREAM_WINDOW && node->kind != VEXEC_NODE_MOTION_SEND &&
		node->first_lazy == node->nquals && !node->any_lazy_target &&
		!node->row_input;
}

/* X9: the batch the node made itself, as vexec_next_batch() hands it up. */
static VexecBatch *
next_made_batch(PlanState *ps)
{
	VexecNode  *node = (VexecNode *) ps;
	VexecBatch *out;

	node->ran = true;
	out = node->finished ? NULL : node->next_out(node);
	node->candidates = NULL;
	node->child_redo = NULL;
	if (out == NULL)
	{
		node->finished = true;
		node->redo = NULL;
		if (ps->instrument)
			InstrStopNode(ps->instrument, 0);
		return NULL;
	}
	out->selection = vexec_bitmap_alloc(out, out->nrows, true);
	/* none to redo: a NULL bitmap would be every row */
	node->redo = vexec_bitmap_alloc(out, out->nrows, false);
	node->stats.batches_out++;
	if (ps->instrument)
		InstrStopNode(ps->instrument, out->nrows);
	return out;
}

/*
 * The batch interface: the node's next batch of output columns, its
 * selection the rows past its quals, and its redo rows -- with a vector
 * child's still to be resolved -- in node->redo and node->child_redo, for
 * the parent to resolve with vexec_resolve_row() in row order.  NULL at
 * the end.  It does by hand what ExecProcNode does (§3.6).
 */
VexecBatch *
vexec_next_batch(PlanState *ps)
{
	VexecNode  *node = (VexecNode *) ps;
	VexecBatch *out = node->out;
	bool		ok;
	int			i;

	Assert(vexec_node_batchable(node));
	if (ps->chgParam != NULL)
		ExecReScan(ps);
	CHECK_FOR_INTERRUPTS();
	if (ps->instrument)
		InstrStartNode(ps->instrument);
	if (node->next_out != NULL)
	{
		if (unlikely(node->profile != NULL))
		{
			profile_batch(node, &out);
			return out;
		}
		return next_made_batch(ps);
	}

	ok = !node->finished && next_batch(node);
	node->have_batch = false;
	if (!ok)
	{
		node->finished = true;
		if (ps->instrument)
			InstrStopNode(ps->instrument, 0);
		return NULL;
	}

	vexec_batch_reset(out);
	out->nrows = node->in->nrows;
	for (i = 0; i < node->ntargets; i++)
	{
		if (node->outputs[i] != NULL)
		{
			out->cols[i] = *node->outputs[i];
			/*
			 * PQ21 (§3.40): a scan's nested column leaves it as Datums, at the
			 * rows past its quals and those to redo -- no parent reads its layout
			 */
			if (VEXEC_NESTED_LAYOUT(out->cols[i].shape.layout) &&
				!(node->out_nested != NULL && node->out_nested[i] == out->cols[i].shape.layout))
			{
				VexecShape	datum = {VEXEC_DATUM, false, 0, 0, 0};
				uint64	   *rows = vexec_bits_copy(out, node->candidates, out->nrows);

				if (node->redo != NULL)
					vexec_bits_or_into(rows, node->redo, out->nrows);
				(void) vexec_vec_convert_rows(out, &out->cols[i], &datum, rows);
			}
		}
		else
		{
			/* no row past the quals: an empty column, every row NULL */
			VexecShape	shape;

			vexec_type_build_shape(out->cols[i].type, &shape);
			vexec_vec_init(out, &out->cols[i], &shape, out->nrows);
			out->cols[i].validity = vexec_bitmap_alloc(out, out->nrows, false);
		}
	}
	out->selection = node->candidates;
	node->stats.batches_out++;

	if (ps->instrument)
		InstrStopNode(ps->instrument, vexec_bits_count(node->candidates, out->nrows));
	return out;
}

/*
 * A row of the batch the node last handed up, through PostgreSQL's
 * evaluator: its output row, or NULL when its quals reject it, which the
 * node counts as its own.  For a parent that reached one of the node's
 * redo rows.
 */
TupleTableSlot *
vexec_resolve_row(VexecNode *node, int row)
{
	TupleTableSlot *slot;
	RowGone		gone;

	ResetExprContext(node->css.ss.ps.ps_ExprContext);
	slot = row_by_postgres(node, row, &gone);
	if (slot != NULL)
	{
		if (node->css.ss.ps.instrument)
			InstrUpdateTupleCount(node->css.ss.ps.instrument, 1);
	}
	else if (gone == ROW_BY_RECHECK)
		InstrCountFiltered2(node, 1);
	else if (gone == ROW_BY_QUAL)
		InstrCountFiltered1(node, 1);
	return slot;
}

void
vexec_node_rescan(VexecNode *node)
{
	node->have_batch = false;
	node->finished = false;
	node->next_row = 0;
	node->loaded_row = -1;
	node->candidates = NULL;
	node->redo = NULL;
	node->child_redo = NULL;
	vexec_batch_reset(node->work);
}

void
vexec_node_end(VexecNode *node)
{
	if (node->eager_econtext)
		FreeExprContext(node->eager_econtext, true);
	node->eager_econtext = NULL;
}

/* EXPLAIN's name for a vector node, in text (§3.6). */
void
vexec_node_relabel(VexecNode *node, ExplainState *es)
{
	CbExplainRelabel(&node->css, es,
					 node->label != NULL ? node->label :
					 node->kind == VEXEC_NODE_SCAN ? "Vec Seq Scan" : "Vec Result", NULL);
}

/* EXPLAIN's lines for a vector node (§3.6, "Properties"). */
void
vexec_node_explain(VexecNode *node, List *ancestors, ExplainState *es)
{
	vexec_node_relabel(node, es);
	vexec_node_explain_properties(node, ancestors, es);
}

/* The lines without the name, for a node that puts its own first. */
void
vexec_node_explain_properties(VexecNode *node, List *ancestors, ExplainState *es)
{
	int			eager = 0;
	int			lazy_targets = 0;
	int			i;

	(void) ancestors;

	for (i = 0; i < node->nquals; i++)
		if (node->quals[i].eager)
			eager++;
	for (i = 0; i < node->ntargets; i++)
		if (!node->targets[i].eager)
			lazy_targets++;

	if (es->verbose)
	{
		ExplainPropertyText("Batch Format",
							node->layout.format == VEXEC_FORMAT_ARROW ? "arrow" : "postgres", es);
		if (node->nquals > 0)
			ExplainPropertyText("Vector Quals",
								psprintf("%d of %d", eager, node->nquals), es);
		ExplainPropertyInteger("Kernel Steps", NULL, node->nkernels, es);
		ExplainPropertyInteger("Fallback Steps", NULL, node->nfallbacks, es);
		if (node->nhashed > 0)
			ExplainPropertyInteger("Hashed IN Lists", NULL, node->nhashed, es);
		if (node->nshared > 0)
			ExplainPropertyInteger("Shared Steps", NULL, node->nshared, es);
		vexec_node_explain_declared(node, es);
		if (lazy_targets > 0)
			ExplainPropertyInteger("Row-by-Row Targets", NULL, lazy_targets, es);
		for (i = 0; i < node->nquals; i++)
			if (!node->quals[i].eager)
			{
				ExplainPropertyText("Row-by-Row Qual", node->quals[i].why_lazy, es);
				break;
			}
	}
	if (es->analyze && es->verbose && (node->ran || node->segments_seen > 0))
	{
		/*
		 * Where the segments ran it and the coordinator did not, their sums,
		 * as they reported them (motion/gpcore.c)
		 */
		const VexecNodeStats *st = node->ran ? &node->stats : &node->segment_stats;

		ExplainPropertyInteger("Batches", NULL, st->batches, es);
		if (st->lazy_rows > 0)
			ExplainPropertyInteger("Rows Evaluated Row by Row", NULL, st->lazy_rows, es);
		if (st->memo_rows > 0)
			ExplainPropertyInteger("Row-by-Row Results Reused", NULL, st->memo_rows, es);
		if (st->redo_rows > 0)
			ExplainPropertyInteger("Rows Sent to PostgreSQL", NULL, st->redo_rows, es);
		if (st->declared_rows > 0)
			ExplainPropertyInteger("Rows Through Declared Calls", NULL,
								   st->declared_rows, es);
		if (st->vector_calls > 0)
		{
			ExplainPropertyInteger("Vector UDF Calls", NULL, st->vector_calls, es);
			ExplainPropertyInteger("Vector UDF Rows", NULL, st->vector_rows, es);
		}
		if (st->udf_calls > 0)
		{
			ExplainPropertyInteger("Batch UDF Calls", NULL, st->udf_calls, es);
			ExplainPropertyInteger("Batch UDF Rows", NULL, st->udf_rows, es);
		}
		if (st->decoded_rows > 0)
		{
			ExplainPropertyInteger("Values Decoded", NULL, st->decoded_rows, es);
			ExplainPropertyInteger("Decoded Values Reused", NULL, st->decoded_reuses, es);
		}
		if (st->text_converted > 0)
			ExplainPropertyInteger("Text Rows Converted", NULL, st->text_converted, es);
		if (st->dict_rows > 0)
		{
			ExplainPropertyInteger("Dictionary Values Evaluated", NULL, st->dict_values, es);
			ExplainPropertyInteger("Rows Answered by Dictionary", NULL, st->dict_rows, es);
		}
		if (!node->ran)
			ExplainPropertyInteger("Segments Reporting", NULL, node->segments_seen, es);
	}
}

/*
 * EXPLAIN VERBOSE's names of the calls bound to kernel packs' declarations
 * (§3.17): each function once, with its pack and its declaration, in the
 * order the node's programs call them.
 */
void
vexec_node_explain_declared(VexecNode *node, ExplainState *es)
{
	List	   *names = NIL;
	List	   *seen = NIL;
	ListCell   *lc;

	if (!es->verbose || node->declared == NIL)
		return;
	foreach(lc, node->declared)
	{
		VexecExpr  *e = lfirst(lc);

		if (list_member_oid(seen, e->funcid))
			continue;
		seen = lappend_oid(seen, e->funcid);
		names = lappend(names, psprintf("%s [%s: %s]", format_procedure(e->funcid),
										e->pack->name, vexec_decl_kind_name(e->decl->kind)));
	}
	ExplainPropertyList("Declared Calls", names, es);
}

/* ---------------------------------------------------------------------
 * pg_otel_probe's spans of vector nodes
 * ---------------------------------------------------------------------
 */

/* Keys are static, including on the abort-safe reporter path. */
static void
report_profile(VexecNode *node, PgOtelProbeAttrs *attrs, const VexecNodeFigures *f)
{
	static const char *const rejected[] = {
		[VEXEC_CHECK_INT] = "vexec.reject_int",
		[VEXEC_CHECK_BYTES] = "vexec.reject_bytes",
		[VEXEC_CHECK_PARAM_BYTES] = "vexec.reject_param_bytes",
		[VEXEC_CHECK_LIKE] = "vexec.reject_like",
		[VEXEC_CHECK_NULL] = "vexec.reject_null",
		[VEXEC_CHECK_INT_SET] = "vexec.reject_int_set",
		[VEXEC_CHECK_BYTES_SET] = "vexec.reject_bytes_set",
		[VEXEC_CHECK_INT_LIKE] = "vexec.reject_int_like",
		[VEXEC_CHECK_INT_MOD] = "vexec.reject_mod"
	};
	const VexecWorkProfile *d = node->profile;

	StaticAssertStmt(lengthof(rejected) == lengthof(d->rejected), "predicate profile mismatch");
#define REPORT(field) attrs->add_int(attrs, "vexec." #field, d->field)
	if (d->sampled)
	{
		REPORT(cpu_us);
		REPORT(allocated_bytes);
		REPORT(copy_bytes);
		REPORT(short_expanded);
		REPORT(toast_fetches);
		REPORT(toast_decompressions);
	}
	if (d->heap_read)
	{
		REPORT(heap_examined);
		REPORT(columns_deformed);
		REPORT(batch_reuses);
		REPORT(heap_rows_avoided);
		for (int i = 0; i < lengthof(rejected); i++)
			if (d->rejected[i] > 0)
				attrs->add_int(attrs, rejected[i], d->rejected[i]);
	}
	if (node->kind == VEXEC_NODE_HASHJOIN)
	{
		REPORT(hash_probes);
		REPORT(hash_collisions);
		attrs->add_int(attrs, "vexec.join_rejected", f->join_rejected);
		attrs->add_int(attrs, "vexec.outer_rows_one", f->outer_rows_one);
		if (f->read_ahead_blocked)
			attrs->add_string(attrs, "vexec.read_ahead_reason", "outer_plan_safety");
	}
	if (node->kind == VEXEC_NODE_WINDOW || node->kind == VEXEC_NODE_SORT ||
		node->kind == VEXEC_NODE_AGG)
	{
		REPORT(batch_to_slot_rows);
		REPORT(slot_to_batch_rows);
	}
	if (node->kind == VEXEC_NODE_WINDOW || node->kind == VEXEC_NODE_SORT)
		REPORT(sort_rows);
	if (node->kind == VEXEC_NODE_WINDOW)
	{
		REPORT(partition_probes);
		REPORT(partition_cache_hits);
	}
	if (node->kind == VEXEC_NODE_AGG)
	{
		REPORT(agg_scalar_calls);
		attrs->add_int(attrs, "vexec.input_columns", node->ninput);
		attrs->add_bool(attrs, "vexec.row_input", node->vec_child == NULL);
	}
#undef REPORT
}

/* A count where there is one: below 0, none */
static void
add_count(PgOtelProbeAttrs *attrs, const char *key, int64 value)
{
	if (value >= 0)
		attrs->add_int(attrs, key, value);
}

/*
 * What a vector node's span carries in pg_otel_probe's traces (its PLAN.md
 * §4.7.4, pg_otel_probe_api.h): the batches it read and the rows in them,
 * its kernels' steps against the rows the fallback evaluated -- and those
 * PostgreSQL's evaluator ran lazily, a kernel sent it, a kernel pack's
 * declared calls answered -- its batch format, and the share of its input
 * rows its quals passed.  A VecMotion's also its frames, their bytes and
 * the schema frames among them.  On the coordinator, a node the segments
 * ran carries their sums, as EXPLAIN ANALYZE prints them.  A node that ran
 * here carries its kind's own too (pg_vector_executor.md §3.41): its device
 * strategy's device, or why none, and what its tasks did (OT1); its memory
 * and spills (OT2); a vector scan's rows and granules passed over (OT3) and
 * its source's own figures (OT5).  It reads the node's fields alone, and so
 * is safe on a failed statement's error path.
 */
void
vexec_node_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	VexecNode  *node = (VexecNode *) ps;
	const VexecNodeStats *st = node->ran ? &node->stats : &node->segment_stats;

	attrs->add_string(attrs, "vexec.batch_format",
					  node->layout.format == VEXEC_FORMAT_ARROW ? "arrow" : "postgres");
	attrs->add_int(attrs, "vexec.kernels", node->nkernels);
	attrs->add_int(attrs, "vexec.fallbacks", node->nfallbacks);
	if (!node->ran && node->segments_seen == 0)
	{
		/* Gather can return worker spills without running the join here. */
		if (node->kind == VEXEC_NODE_HASHJOIN && ps->worker_instrument)
		{
			VexecNodeFigures f;

			vexec_node_figures(node, &f, when == PG_OTEL_PROBE_REPORT_ABORT);
			add_count(attrs, "vexec.spilled_rows", f.spilled_rows);
		}
		return;
	}
	attrs->add_int(attrs, "vexec.batches", st->batches);
	attrs->add_int(attrs, "vexec.rows_in", st->rows_in);
	if (st->batches > 0)
		attrs->add_double(attrs, "vexec.rows_per_batch", (double) st->rows_in / (double) st->batches);
	attrs->add_int(attrs, "vexec.kernel_steps", st->kernel_steps);
	attrs->add_int(attrs, "vexec.fallback_rows", st->fallback_rows);
	if (st->lazy_rows > 0)
		attrs->add_int(attrs, "vexec.lazy_rows", st->lazy_rows);
	if (st->memo_rows > 0)
		attrs->add_int(attrs, "vexec.memo_rows", st->memo_rows);
	if (st->redo_rows > 0)
		attrs->add_int(attrs, "vexec.redo_rows", st->redo_rows);
	if (st->declared_rows > 0)
		attrs->add_int(attrs, "vexec.declared_rows", st->declared_rows);
	if (st->decoded_rows > 0)
	{
		attrs->add_int(attrs, "vexec.decoded_rows", st->decoded_rows);
		attrs->add_int(attrs, "vexec.decoded_reuses", st->decoded_reuses);
	}
	if (st->batches_out > 0)
		attrs->add_int(attrs, "vexec.batches_out", st->batches_out);
	if (node->ran && node->nquals > 0 && ps->instrument != NULL && st->rows_in > 0)
		attrs->add_double(attrs, "vexec.selection_density",
						  ps->instrument->ntuples / (double) st->rows_in);
	if (!node->ran)
		attrs->add_int(attrs, "vexec.segments_reporting", node->segments_seen);
	if (node->kind == VEXEC_NODE_MOTION_SEND || node->kind == VEXEC_NODE_MOTION_RECV)
	{
		const VexecMotionStats *m = vexec_motion_stats(node);

		attrs->add_int(attrs, "vexec.motion.frames", m->frames);
		attrs->add_int(attrs, "vexec.motion.schema_frames", m->schema_frames);
		attrs->add_int(attrs, "vexec.motion.bytes", m->bytes);
		attrs->add_int(attrs, "vexec.motion.rows", m->rows);
		if (m->rows_by_postgres > 0)
			attrs->add_int(attrs, "vexec.motion.rows_by_postgres", m->rows_by_postgres);
	}
	if (node->ran)
	{
		VexecNodeFigures f;

		vexec_node_figures(node, &f, when == PG_OTEL_PROBE_REPORT_ABORT);
		if (f.device != NULL)
		{
			attrs->add_string(attrs, "vexec.device", f.device);
			if (f.device_why != NULL)
				attrs->add_string(attrs, "vexec.device.why", f.device_why);
			add_count(attrs, "vexec.device.requests", f.device_requests);
			add_count(attrs, "vexec.device.bytes_in", f.device_bytes_in);
			add_count(attrs, "vexec.device.bytes_out", f.device_bytes_out);
			if (f.device_ms >= 0)
				attrs->add_double(attrs, "vexec.device.ms", f.device_ms);
			if (f.device_gpu_ms >= 0)
				attrs->add_double(attrs, "vexec.device.gpu_ms", f.device_gpu_ms);
			if (f.device_wait_ms >= 0)
				attrs->add_double(attrs, "vexec.device.wait_ms", f.device_wait_ms);
			add_count(attrs, "vexec.device.rows_redone", f.device_rows_redone);
		}
		add_count(attrs, "vexec.memory_kb", f.memory_kb);
		add_count(attrs, "vexec.spilled_rows", f.spilled_rows);
		add_count(attrs, "vexec.spilled_partitions", f.spilled_partitions);
		add_count(attrs, "vexec.spill_depth", f.spill_depth);
		add_count(attrs, "vexec.buckets", f.buckets);
		if (f.sort_method != NULL)
			attrs->add_string(attrs, "vexec.sort_method", f.sort_method);
		add_count(attrs, "vexec.sort_space_kb", f.sort_space_kb);
		if (node->profile && node->profile->heap_read && f.rows_prefiltered < 0)
			f.rows_prefiltered = 0;
		add_count(attrs, "vexec.rows_prefiltered", f.rows_prefiltered);
		add_count(attrs, "vexec.granules_passed_over", f.granules_passed_over);
		add_count(attrs, "vexec.units_not_searched", f.units_not_searched);
		add_count(attrs, "vexec.units_from_statistics", f.units_from_statistics);
		if (node->profile)
			report_profile(node, attrs, &f);
		for (int i = 0; i < f.nsource; i++)
			if (f.source[i].key != NULL)
				attrs->add_int(attrs, f.source[i].key, f.source[i].value);
	}
}

/*
 * A node's figures of its kind's own (OT1 to OT3, OT5), every one absent
 * until its kind's function fills it.
 */
void
vexec_node_figures(VexecNode *node, VexecNodeFigures *f, bool on_error)
{
	memset(f, 0, sizeof(VexecNodeFigures));
	f->device_requests = f->device_bytes_in = f->device_bytes_out = -1;
	f->device_ms = f->device_gpu_ms = f->device_wait_ms = -1;
	f->device_rows_redone = -1;
	f->memory_kb = f->spilled_rows = f->spilled_partitions = f->spill_depth = -1;
	f->buckets = f->sort_space_kb = -1;
	f->rows_prefiltered = f->granules_passed_over = -1;
	f->units_not_searched = f->units_from_statistics = -1;
	switch (node->kind)
	{
		case VEXEC_NODE_SCAN:
			vexec_scan_figures(node, f, on_error);
			break;
		case VEXEC_NODE_AGG:
			vexec_agg_figures(node, f, on_error);
			break;
		case VEXEC_NODE_HASHJOIN:
			vexec_hashjoin_figures(node, f, on_error);
			break;
		case VEXEC_NODE_SORT:
			vexec_sort_figures(node, f, on_error);
			break;
		case VEXEC_NODE_WINDOW:
			vexec_window_figures(node, f, on_error);
			break;
		default:
			break;
	}
}

/*
 * VecAggJoin's span (OT8): the groups its outer side found of its inner
 * side's, and the inner side's groups.  A row node, no VexecNode: a reporter
 * of its own, which reads its state alone.
 */
static void
vexec_aggjoin_report(PlanState *ps, PgOtelProbeAttrs *attrs, int when)
{
	int64		joined;
	int64		inner;

	vexec_aggjoin_figures(ps, &joined, &inner);
	add_count(attrs, "vexec.groups_joined", joined);
	add_count(attrs, "vexec.inner_groups", inner);
}

/*
 * Register the reporters from _PG_init. The shared reporter covers nodes
 * that only need VexecNode statistics. Other operators read their own state.
 */
void
vexec_report_install(void)
{
	const CustomExecMethods *(*const kinds[]) (void) = {
		vexec_scan_exec_methods,
		vexec_bitmapscan_exec_methods,
		vexec_result_exec_methods,
		vexec_agg_exec_methods,
		vexec_hashjoin_exec_methods,
		vexec_sort_exec_methods,
		vexec_repart_exec_methods,
		vexec_window_exec_methods,
		vexec_insert_exec_methods,
		vexec_foreign_exec_methods,
		vexec_batch_input_exec_methods,
		vexec_ingest_exec_methods,
		vexec_motion_send_exec_methods,
		vexec_motion_recv_exec_methods,
	};

	for (int i = 0; i < lengthof(kinds); i++)
		pg_otel_probe_register_node_reporter(kinds[i](), vexec_node_report,
											 PG_OTEL_PROBE_ABORT_SAFE);
	pg_otel_probe_register_node_reporter(vexec_aggjoin_exec_methods(), vexec_aggjoin_report,
										 PG_OTEL_PROBE_ABORT_SAFE);

	vexec_asof_report_install();
	vexec_interval_report_install();
	vexec_spatial_report_install();
	vexec_pair_count_report_install();
	vexec_set_project_report_install();
	vexec_series_report_install();
	vexec_table_report_install();
	vexec_udf_window_report_install();
	vexec_index_reuse_report_install();
	vexec_stream_window_report_install();
}
