/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * eval.c
 *	  Vector programs over a batch (pg_vector_executor.md §3.7).
 *
 * vexec_eval() evaluates a compiled expression over the batch's `active`
 * rows and returns its column, valid at those rows; a boolean result is a
 * bit a row, its validity beside.  What PostgreSQL does not evaluate, it
 * does not evaluate:
 *
 *	- AND looks at its next operand only for the rows still undecided --
 *	  true or NULL so far -- and OR for those false or NULL so far, as
 *	  ExecEvalAnd and ExecEvalOr stop at the first false or true
 *	  (PG19:src/backend/executor/execExprInterp.c);
 *	- a strict function is not called for a row with a NULL argument
 *	  (execExprInterp.c:944-1000): its kernel computes only the rows whose
 *	  arguments are all valid, and the result there is NULL;
 *	- a kernel that meets a row PostgreSQL's function would raise on marks
 *	  it in the batch's redo rows, and the rows evaluated after it leave it
 *	  out: the node evaluates it with PostgreSQL's evaluator, in row order,
 *	  when it is asked for (exec/node.c);
 *	- a call bound to a kernel pack's declaration (vexec_kernels.h) calls
 *	  the extension's own function through fmgr only where its declaration
 *	  says it cannot raise, and sends the other rows to redo in the same
 *	  way (call_declared()).
 *
 * A parameter is read once a batch.  A PARAM_EXEC whose InitPlan has not
 * run yet (ParamExecData.execPlan) is read only where the rows evaluated
 * are exactly those PostgreSQL would reach -- the qual list's eager prefix,
 * with no redo row before -- since reading it runs the InitPlan, which may
 * raise or have side effects; elsewhere its rows go to PostgreSQL's
 * evaluator, which runs the InitPlan where PostgreSQL would.
 *
 * Registers -- the columns a program makes -- are allocated in the work
 * batch, reset with the input batch.
 *
 * A subtree that reads one input column and constants alone, where that
 * column is a dictionary's codes, is evaluated over the dictionary's values
 * and its rows take their values' results (VC5; Velox's peeling,
 * pg_vector_executor.md §3.18, X8).  Its results are kept for the
 * dictionary's identity, so that every batch with that dictionary maps its
 * codes and computes nothing; a dictionary without one is evaluated only
 * where its values are fewer than the rows they answer.  A value whose
 * kernel failed sends the rows holding it to redo; a value no row asked for
 * raises nothing, as a kernel's failure at a row nobody asked for.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/tupmacs.h"
#include "access/xact.h"
#include "pgstat.h"
#include "utils/resowner.h"
#include "executor/executor.h"
#include "nodes/miscnodes.h"
#include "nodes/nodeFuncs.h"
#include "port/pg_bitutils.h"
#include "utils/array.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/uuid.h"

#include "vexec_kernels.h"

#include "vexec.h"
#include "batch/batch.h"
#include "exec/exec.h"
#include "exec/vector_udf.h"
#include "expr/expr.h"
#include "expr/inset.h"
#include "expr/kernel.h"

const VexecShape vexec_bool_bits = {VEXEC_BIT_BOOL, false, 0, 1, 1};

/* ---- bitmaps ---- */

uint64 *
vexec_bits_copy(VexecBatch *work, const uint64 *bits, int nrows)
{
	uint64	   *r = vexec_bitmap_alloc(work, nrows, bits == NULL);

	if (bits != NULL)
		memcpy(r, bits, sizeof(uint64) * VEXEC_WORDS(nrows));
	return r;
}

/* a & b; a NULL bitmap is every row */
uint64 *
vexec_bits_and(VexecBatch *work, const uint64 *a, const uint64 *b, int nrows)
{
	uint64	   *r;
	int			w;

	if (a == NULL)
		return vexec_bits_copy(work, b, nrows);
	if (b == NULL)
		return vexec_bits_copy(work, a, nrows);
	r = vexec_bitmap_alloc(work, nrows, false);
	for (w = 0; w < VEXEC_WORDS(nrows); w++)
		r[w] = a[w] & b[w];
	return r;
}

/* a & ~b */
uint64 *
vexec_bits_andnot(VexecBatch *work, const uint64 *a, const uint64 *b, int nrows)
{
	uint64	   *r = vexec_bits_copy(work, a, nrows);
	int			w;

	if (b == NULL)
	{
		memset(r, 0, sizeof(uint64) * VEXEC_WORDS(nrows));
		return r;
	}
	for (w = 0; w < VEXEC_WORDS(nrows); w++)
		r[w] &= ~b[w];
	return r;
}

void
vexec_bits_or_into(uint64 *dst, const uint64 *src, int nrows)
{
	int			w;

	if (src == NULL)
		return;
	for (w = 0; w < VEXEC_WORDS(nrows); w++)
		dst[w] |= src[w];
}

bool
vexec_bits_any(const uint64 *bits, int nrows)
{
	int			w;

	if (bits == NULL)
		return nrows > 0;
	for (w = 0; w < VEXEC_WORDS(nrows); w++)
		if (bits[w] != 0)
			return true;
	return false;
}

int
vexec_bits_count(const uint64 *bits, int nrows)
{
	int			n = 0;
	int			w;

	if (bits == NULL)
		return nrows;
	for (w = 0; w < VEXEC_WORDS(nrows); w++)
		n += pg_popcount64(bits[w]);
	return n;
}

/* The first set bit at or after `from`, or -1. */
int
vexec_bits_next(const uint64 *bits, int nrows, int from)
{
	int			w;

	if (from >= nrows)
		return -1;
	if (bits == NULL)
		return from;
	w = from >> 6;
	{
		uint64		word = bits[w] & (~UINT64CONST(0) << (from & 63));

		while (true)
		{
			if (word != 0)
			{
				int			i = w * 64 + pg_rightmost_one_pos64(word);

				return i < nrows ? i : -1;
			}
			if (++w >= VEXEC_WORDS(nrows))
				return -1;
			word = bits[w];
		}
	}
}

/* ---- registers ---- */

/* A flat register of a type's build shape, every row valid, values zero. */
static VexecVec *
new_register(VexecEval *ev, VexecType *type, const VexecShape *shape)
{
	VexecVec   *v = vexec_batch_alloc0(ev->work, sizeof(VexecVec));
	VexecShape	s;

	if (shape == NULL)
	{
		vexec_type_build_shape(type, &s);
		shape = &s;
	}
	v->type = type;
	vexec_vec_init(ev->work, v, shape, ev->nrows);
	return v;
}

/* Mark row r of a register NULL, making its validity on the first. */
static void
register_set_null(VexecEval *ev, VexecVec *v, int r)
{
	if (v->validity == NULL)
		v->validity = vexec_bitmap_alloc(ev->work, ev->nrows, true);
	vexec_bit_clear(v->validity, r);
}

/* Store a Datum at row r of a register in its type's build shape. */
static void
register_store(VexecEval *ev, VexecVec *v, int r, Datum value, bool isnull)
{
	const VexecType *type = v->type;

	if (isnull)
	{
		register_set_null(ev, v, r);
		return;
	}
	if (v->validity)
		vexec_bit_set(v->validity, r);
	switch (v->shape.layout)
	{
		case VEXEC_BYTE_BOOL:
			((uint8 *) v->values)[r] = DatumGetBool(value) ? 1 : 0;
			break;
		case VEXEC_FIXED:
			{
				char	   *p = (char *) v->values + (Size) r * v->shape.stride;

				if (type->typbyval)
					store_att_byval(p, value, type->typlen);
				else
					memcpy(p, DatumGetPointer(value), type->typlen);
				break;
			}
		case VEXEC_DATUM:
			((Datum *) v->values)[r] = vexec_varlena_copy(ev->work, type, value);
			break;
		default:
			elog(ERROR, "vexec: a register of layout %d takes no Datum", v->shape.layout);
	}
}

/* A constant register in the work batch. */
static VexecVec *
const_register(VexecEval *ev, VexecType *type, Datum value, bool isnull)
{
	VexecVec   *v = vexec_batch_alloc0(ev->work, sizeof(VexecVec));
	VexecShape	s;
	int			save = ev->nrows;

	vexec_type_build_shape(type, &s);
	v->type = type;
	vexec_vec_init(ev->work, v, &s, 1);
	ev->nrows = 1;
	register_store(ev, v, 0, value, isnull);
	ev->nrows = save;
	v->encoding = VEXEC_CONST;
	v->nvalues = 1;
	return v;
}

/* A boolean register: a bit a row, and its validity. */
static VexecVec *
bool_register(VexecEval *ev, uint64 *truth, uint64 *valid)
{
	VexecVec   *v = vexec_batch_alloc0(ev->work, sizeof(VexecVec));
	static VexecType *booltype = NULL;

	/*
	 * Made once a backend and kept for every statement after: in
	 * TopMemoryContext, not in the statement's memory, which is gone when
	 * the next statement's registers point at it.
	 */
	if (booltype == NULL)
	{
		MemoryContext old = MemoryContextSwitchTo(TopMemoryContext);

		booltype = vexec_type_make(BOOLOID, -1, InvalidOid);
		MemoryContextSwitchTo(old);
	}
	v->type = booltype;
	v->shape = vexec_bool_bits;
	v->encoding = VEXEC_FLAT;
	v->nvalues = ev->nrows;
	v->values = truth;
	v->validity = valid;
	return v;
}

/*
 * A boolean column as full bitmaps of its truth and validity, whatever its
 * layout and encoding; *valid NULL when every row is valid.
 */
static void
bool_bits(VexecEval *ev, VexecVec *v, uint64 **truth, uint64 **valid)
{
	int			n = ev->nrows;
	int			i;

	if (v->encoding == VEXEC_CONST)
	{
		bool		isnull = v->validity != NULL && !vexec_bit(v->validity, 0);
		bool		val = !isnull && (v->shape.layout == VEXEC_BIT_BOOL ?
									  vexec_bit((uint64 *) v->values, 0) :
									  ((uint8 *) v->values)[0] != 0);

		*truth = vexec_bitmap_alloc(ev->work, n, val);
		*valid = isnull ? vexec_bitmap_alloc(ev->work, n, false) : NULL;
		return;
	}
	if (v->encoding == VEXEC_DICT)
	{
		VexecVec   *flat = vexec_batch_alloc(ev->work, sizeof(VexecVec));

		*flat = *v;
		vexec_vec_flatten(ev->work, flat);
		v = flat;
	}
	*valid = v->validity;
	if (v->shape.layout == VEXEC_BIT_BOOL)
		*truth = (uint64 *) v->values;
	else
	{
		const uint8 *bytes = v->values;

		*truth = vexec_bitmap_alloc(ev->work, n, false);
		for (i = 0; i < n; i++)
			if (bytes[i])
				vexec_bit_set(*truth, i);
	}
}

/* The rows a step computes: active, less those already sent to redo. */
static uint64 *
live_rows(VexecEval *ev, const uint64 *active)
{
	return vexec_bits_andnot(ev->work, active ? active : NULL, ev->redo, ev->nrows);
}

/*
 * A kernel's failures among the rows it was asked for, to redo.  A kernel
 * computes every row of the batch (kernel.h); a row it was not asked for --
 * one a qual before it, or a vector child's quals, removed -- is one
 * PostgreSQL never evaluates, and its failure is no error.
 */
static void
keep_failures(VexecEval *ev, const uint64 *failed, const uint64 *asked)
{
	int			w;

	for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		ev->redo[w] |= failed[w] & asked[w];
}

/*
 * A column a kernel can read: flat or constant, never a dictionary's codes;
 * a nested one (PQ21, §3.40) as its source handed it only where the kernel
 * reads that argument so, else its source's Datums.
 */
static VexecVec *
kernel_arg(VexecEval *ev, VexecVec *v, const VexecKernelDef *def, int arg)
{
	VexecVec   *c;

	if (VEXEC_NESTED_LAYOUT(v->shape.layout) &&
		!(def != NULL && def->nested_layout == v->shape.layout && def->nested_arg == arg))
	{
		VexecShape	datum = {VEXEC_DATUM, false, 0, 0, 0};

		c = vexec_batch_alloc(ev->work, sizeof(VexecVec));
		*c = *v;
		(void) vexec_vec_convert(ev->work, c, &datum);
		return c;
	}
	if (v->encoding != VEXEC_DICT)
		return v;
	c = vexec_batch_alloc(ev->work, sizeof(VexecVec));
	*c = *v;
	vexec_vec_flatten(ev->work, c);
	return c;
}

/* ---- the steps ---- */

static VexecVec *eval_step(VexecEval *ev, VexecExpr *e, const uint64 *active);

/*
 * VC5: a subtree's results over a dictionary's values, kept for the
 * dictionary's identity while batches come with it.
 */
typedef struct VexecDictMemo
{
	uint64		id;				/* the dictionary's; 0: none kept */
	bool		refused;		/* its result is no column of values: never again */
	VexecBatch *mem;			/* where the kept results live */
	VexecVec   *result;			/* a value for each dictionary value */
	uint64	   *redo;			/* the values whose rows PostgreSQL redoes */
	bool		any_redo;
	uint8	   *bools;			/* a boolean result's: bit 0 its truth, bit 1
								 * its validity, a byte a value; or NULL */
	uint64		result_id;		/* the results' identity, as a dictionary */
	bool		have_null;		/* the result for a NULL computed: */
	VexecVec   *null_result;
	bool		null_redo;
} VexecDictMemo;

/*
 * A subtree over `values`, nvals of them, in place of its input column's
 * rows, its registers in `work`; *redo the values its kernels could not
 * compute.
 */
static VexecVec *
eval_over_values(VexecEval *ev, VexecExpr *e, VexecBatch *work, const VexecVec *values,
				 int nvals, uint64 **redo)
{
	VexecEval	dev = *ev;
	VexecBatch	din = *ev->in;
	VexecVec   *r;

	din.nrows = nvals;
	din.selection = NULL;
	din.cols = vexec_batch_alloc(work, sizeof(VexecVec) * Max(din.ncols, 1));
	memcpy(din.cols, ev->in->cols, sizeof(VexecVec) * din.ncols);
	din.cols[e->dict_col] = *values;
	din.cols[e->dict_col].nvalues = nvals;
	dev.in = &din;
	dev.work = work;
	dev.nrows = nvals;
	dev.redo = vexec_bitmap_alloc(work, nvals, false);
	dev.exact = false;
	dev.over_dict = true;
	r = eval_step(&dev, e, NULL);
	*redo = dev.redo;
	return r;
}

/* Value i of a boolean result, and whether it is valid */
static inline bool
result_bool(const VexecVec *r, int i, bool *valid)
{
	if (r->encoding == VEXEC_CONST)
		i = 0;
	*valid = r->validity == NULL || vexec_bit(r->validity, i);
	if (r->shape.layout == VEXEC_BIT_BOOL)
		return vexec_bit((const uint64 *) r->values, i);
	return ((const uint8 *) r->values)[i] != 0;
}

/* A boolean result over nvals values as a byte a value: bit 0 true, bit 1 valid */
static uint8 *
result_bools(VexecBatch *work, const VexecVec *r, int nvals)
{
	uint8	   *b = vexec_batch_alloc(work, Max(nvals, 1));
	int			i;

	for (i = 0; i < nvals; i++)
	{
		bool		valid;
		bool		t = result_bool(r, i, &valid);

		b[i] = (t ? 1 : 0) | (valid ? 2 : 0);
	}
	return b;
}

/*
 * A subtree over a dictionary column's values, its rows mapped to their
 * values' results; NULL where it is better evaluated over the rows.
 */
static VexecVec *
eval_dict(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *in = &ev->in->cols[e->dict_col];
	VexecVec   *dict = in->dictionary;
	VexecDictMemo *m = e->dict_memo;
	int			n = ev->nrows;
	uint64	   *live;
	VexecVec   *result;
	uint64	   *redo;
	bool		any_redo;
	uint8	   *bools;
	VexecVec   *null_result = NULL;
	bool		null_redo = false;
	bool		null_rows = false;
	int			r;

	if (m != NULL && m->refused)
		return NULL;
	live = live_rows(ev, active);
	if (in->validity != NULL)
	{
		int			w;

		for (w = 0; w < VEXEC_WORDS(n) && !null_rows; w++)
			null_rows = (live[w] & ~in->validity[w]) != 0;
	}

	if (in->dict_id != 0 && m != NULL && m->id == in->dict_id)
	{
		result = m->result;
		redo = m->redo;
		any_redo = m->any_redo;
		bools = m->bools;
	}
	else
	{
		VexecBatch *work;

		/* without an identity, only where its values are fewer than the rows */
		if (in->dict_id == 0 && dict->nvalues > vexec_bits_count(live, n))
			return NULL;
		if (m == NULL)
		{
			VexecType  *none = NULL;

			m = MemoryContextAllocZero(ev->node->mcxt, sizeof(VexecDictMemo));
			m->mem = vexec_batch_create(ev->node->mcxt, 0, &none);
			e->dict_memo = m;
		}
		m->id = 0;
		m->have_null = false;
		if (in->dict_id != 0)
		{
			vexec_batch_reset(m->mem);
			work = m->mem;
		}
		else
			work = ev->work;
		result = eval_over_values(ev, e, work, dict, dict->nvalues, &redo);
		if (result->encoding == VEXEC_DICT)
		{
			m->refused = true;
			return NULL;
		}
		ev->node->stats.dict_values += dict->nvalues;
		any_redo = vexec_bits_any(redo, dict->nvalues);
		bools = result->shape.layout == VEXEC_BIT_BOOL || result->shape.layout == VEXEC_BYTE_BOOL ?
			result_bools(work, result, dict->nvalues) : NULL;
		if (in->dict_id != 0)
		{
			m->id = in->dict_id;
			m->result = result;
			m->redo = redo;
			m->any_redo = any_redo;
			m->bools = bools;
			m->result_id = vexec_dict_new_id();
		}
	}

	/* a NULL row's result: the subtree over a NULL alone */
	if (null_rows)
	{
		if (m->id != 0 && m->have_null)
		{
			null_result = m->null_result;
			null_redo = m->null_redo;
		}
		else
		{
			VexecBatch *work = m->id != 0 ? m->mem : ev->work;
			VexecVec	nv;
			VexecShape	shape;
			uint64	   *nredo;

			nv.type = dict->type;
			vexec_type_build_shape(dict->type, &shape);
			vexec_vec_init(work, &nv, &shape, 1);
			nv.validity = vexec_bitmap_alloc(work, 1, false);
			null_result = eval_over_values(ev, e, work, &nv, 1, &nredo);
			if (null_result->encoding == VEXEC_DICT)
			{
				m->refused = true;
				return NULL;
			}
			null_redo = vexec_bit(nredo, 0);
			if (m->id != 0)
			{
				m->have_null = true;
				m->null_result = null_result;
				m->null_redo = null_redo;
			}
		}
	}

	/* the rows asked for whose value's evaluation PostgreSQL redoes */
	if (any_redo || null_redo)
		for (r = vexec_bits_next(live, n, 0); r >= 0; r = vexec_bits_next(live, n, r + 1))
			if (vexec_vec_isnull(in, r) ? null_redo : vexec_bit(redo, in->codes[r]))
				vexec_bit_set(ev->redo, r);
	ev->node->stats.dict_rows += vexec_bits_count(live, n);

	if (bools != NULL)
	{
		/*
		 * The rows' bits from their values' bytes, a word of rows at a time;
		 * a NULL row's from the result over a NULL, where it was computed
		 */
		uint64	   *truth = vexec_bitmap_alloc(ev->work, n, false);
		uint64	   *valid = vexec_bitmap_alloc(ev->work, n, false);
		uint64		null_truth = 0;
		uint64		null_valid = 0;
		bool		all_valid = true;
		const int32 *codes = in->codes;
		int			w;

		if (null_result != NULL)
		{
			bool		ok;

			null_truth = result_bool(null_result, 0, &ok) ? ~UINT64CONST(0) : 0;
			null_valid = ok ? ~UINT64CONST(0) : 0;
		}
		for (w = 0; w < VEXEC_WORDS(n); w++)
		{
			int			base = w * 64;
			int			end = Min(n - base, 64);
			uint64		tw = 0;
			uint64		vw = 0;
			uint64		mask = end == 64 ? ~UINT64CONST(0) : (UINT64CONST(1) << end) - 1;
			int			b;

			for (b = 0; b < end; b++)
			{
				uint8		x = bools[codes[base + b]];

				tw |= (uint64) (x & 1) << b;
				vw |= (uint64) ((x >> 1) & 1) << b;
			}
			if (in->validity != NULL)
			{
				uint64		rv = in->validity[w];

				tw = (tw & rv) | (null_truth & ~rv);
				vw = (vw & rv) | (null_valid & ~rv);
			}
			truth[w] = tw & mask;
			valid[w] = vw & mask;
			if ((vw & mask) != mask)
				all_valid = false;
		}
		return bool_register(ev, truth, all_valid ? NULL : valid);
	}

	/*
	 * Any other result: the rows' codes into the results, as a dictionary
	 * column -- a NULL row's result must be NULL, as a strict call's is -- or
	 * flattened where a result is NULL, so that a dictionary never holds one
	 */
	if (result->encoding != VEXEC_FLAT ||
		(null_result != NULL && !vexec_vec_isnull(null_result, 0)))
		return NULL;
	{
		VexecVec   *v = vexec_batch_alloc0(ev->work, sizeof(VexecVec));
		bool		entry_nulls = result->validity != NULL &&
			vexec_vec_null_count(NULL, result) > 0;

		v->type = e->type;
		v->shape = result->shape;
		v->encoding = VEXEC_DICT;
		v->nvalues = n;
		v->codes = in->codes;
		v->dictionary = result;
		v->dict_id = m->id != 0 && !entry_nulls ? m->result_id : 0;
		if (in->validity != NULL || entry_nulls)
		{
			v->validity = vexec_bitmap_alloc(ev->work, n, false);
			for (r = 0; r < n; r++)
				if (!vexec_vec_isnull(in, r) &&
					(!entry_nulls || vexec_bit(result->validity, in->codes[r])))
					vexec_bit_set(v->validity, r);
		}
		if (entry_nulls)
			vexec_vec_flatten(ev->work, v);
		else if (result->validity != NULL)
		{
			/* a dictionary's values have no validity of their own */
			VexecVec   *d = vexec_batch_alloc(ev->work, sizeof(VexecVec));

			*d = *result;
			d->validity = NULL;
			v->dictionary = d;
		}
		return v;
	}
}

/*
 * A parameter, once a batch.  An InitPlan not yet run is run here only
 * where the rows are exactly those PostgreSQL would reach (above).
 */
static VexecVec *
eval_param(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	Datum		value;
	bool		isnull;

	/*
	 * No row reaches the parameter: PostgreSQL reads it for none, and an
	 * InitPlan behind it must not run.
	 */
	if (!vexec_bits_any(live_rows(ev, active), ev->nrows))
		return const_register(ev, e->type, (Datum) 0, true);
	if (e->paramid >= 0)
	{
		ParamExecData *prm = &ev->econtext->ecxt_param_exec_vals[e->paramid];

		if (prm->execPlan != NULL && (!ev->exact || vexec_bits_any(ev->redo, ev->nrows)))
		{
			vexec_bits_or_into(ev->redo, live_rows(ev, active), ev->nrows);
			return const_register(ev, e->type, (Datum) 0, true);
		}
	}
	value = ExecEvalExprSwitchContext(e->param_state, ev->econtext, &isnull);
	return const_register(ev, e->type, value, isnull);
}

/* The fallback: PostgreSQL's evaluator, a live row at a time. */
static VexecVec *
eval_fallback(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	uint64	   *rows = live_rows(ev, active);
	VexecVec   *v = new_register(ev, e->type, NULL);
	int			r;

	for (r = vexec_bits_next(rows, ev->nrows, 0); r >= 0; r = vexec_bits_next(rows, ev->nrows, r + 1))
	{
		Datum		value;
		bool		isnull;

		vexec_node_load_input(ev->node, r);
		value = ExecEvalExprSwitchContext(e->state, ev->econtext, &isnull);
		register_store(ev, v, r, value, isnull);
		ResetExprContext(ev->econtext);
	}
	vexec_node_count_fallback(ev->node, vexec_bits_count(rows, ev->nrows));
	return v;
}

/* ---- CASE, COALESCE and NULLIF (pg_vector_executor.md §3.22's T5) ---- */

/* A word of a register's validity: a constant's spread over the batch. */
static inline uint64
valid_word(const VexecVec *v, int w)
{
	if (v->validity == NULL)
		return ~UINT64CONST(0);
	if (v->encoding == VEXEC_CONST)
		return vexec_bit(v->validity, 0) ? ~UINT64CONST(0) : 0;
	return v->validity[w];
}

/* CASE arms, COALESCE arguments and NULLIF's two masks write disjoint
 * rows of an initially all-valid register. Only NULLs need validity writes. */
static inline void
set_null_word(VexecEval *ev, VexecVec *out, int w, uint64 nulls)
{
	if (!out->validity)
		out->validity = vexec_bitmap_alloc(ev->work, ev->nrows, true);
	out->validity[w] &= ~nulls;
}

static void
null_rows(VexecEval *ev, VexecVec *out, const uint64 *rows)
{
	for (int w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		if (rows[w])
			set_null_word(ev, out, w, rows[w]);
}

/* Copy matching representations without a Datum round trip. A fixed
 * memcpy size also covers unaligned and floating-point values exactly. */
static pg_always_inline void
copy_selected(VexecEval *ev, VexecVec *out, const VexecVec *src,
			  const uint64 *rows, int width)
{
	char	   *dst = out->values;
	const char *from = src->values;
	bool		constant = src->encoding == VEXEC_CONST;

	for (int w = 0; w < VEXEC_WORDS(ev->nrows); w++)
	{
		uint64		take = rows[w];
		int			base = w * 64;

		if (src->validity)
		{
			uint64		nulls = take & ~valid_word(src, w);

			if (nulls)
			{
				set_null_word(ev, out, w, nulls);
				take &= ~nulls;
			}
		}
		if (!constant && take == ~UINT64CONST(0))
		{
			memcpy(dst + base * width, from + base * width, 64 * width);
			continue;
		}
		for (; take; take &= take - 1)
		{
			int			i = base + pg_rightmost_one_pos64(take);

			memcpy(dst + i * width, from + (constant ? 0 : i * width), width);
		}
	}
}

/*
 * Rows of a register into a result in its type's build shape. A Datum by
 * reference is kept in the input or work batch, which outlive the register.
 */
static void
copy_rows(VexecEval *ev, VexecVec *out, const VexecVec *src, const uint64 *rows)
{
	if (src->encoding == VEXEC_CONST && vexec_vec_isnull(src, 0))
	{
		null_rows(ev, out, rows);
		return;
	}
	if ((src->encoding == VEXEC_FLAT || src->encoding == VEXEC_CONST) &&
		out->shape.width == out->shape.stride &&
		vexec_shape_equal(&src->shape, &out->shape))
	{
		int			width = out->shape.layout == VEXEC_DATUM ? sizeof(Datum) :
			out->shape.stride;

		switch (width)
		{
			case 1: copy_selected(ev, out, src, rows, 1); return;
			case 2: copy_selected(ev, out, src, rows, 2); return;
			case 4: copy_selected(ev, out, src, rows, 4); return;
			case 8: copy_selected(ev, out, src, rows, 8); return;
		}
	}
	VEXEC_FOREACH_ROW(rows, ev->nrows, r)
	{
		bool		isnull;
		Datum		value = vexec_vec_datum(ev->work, src, r, &isnull);

		if (isnull)
			register_set_null(ev, out, r);
		else if (out->shape.layout == VEXEC_DATUM)
		{
			if (out->validity)
				vexec_bit_set(out->validity, r);
			((Datum *) out->values)[r] = value;
		}
		else
			register_store(ev, out, r, value, false);
	}
}

/*
 * CASE: each WHEN's condition over the rows no condition before it decided,
 * each result over the rows its condition took, and the ELSE over the rows
 * left -- the rows PostgreSQL evaluates each for, so that a result that
 * would raise on a row its condition does not take is never computed
 * there.  A row a step sent to redo is decided by PostgreSQL's evaluator,
 * the whole expression again (vexec_resolve_row()).  A simple CASE's
 * argument is computed once, and read by its conditions alone, as
 * PostgreSQL gives it to them (execExpr.c's innermost_caseval); a searched
 * CASE's conditions have none.
 */
static VexecVec *
eval_case(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	uint64	   *undecided = live_rows(ev, active);
	VexecVec   *out = new_register(ev, e->type, NULL);
	VexecVec   *outer_value = ev->case_value;
	VexecVec   *value = NULL;
	int			first = e->case_arg ? 1 : 0;
	int			nwhen = (e->nargs - first - 1) / 2;
	int			i,
				w;

	if (e->case_arg)
		value = vexec_eval(ev, e->args[0], undecided);
	for (i = 0; i < nwhen; i++)
	{
		VexecExpr  *cond = e->args[first + 2 * i];
		VexecExpr  *result = e->args[first + 2 * i + 1];
		uint64	   *take;
		uint64	   *t;
		uint64	   *va;
		VexecVec   *c;

		for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
			undecided[w] &= ~ev->redo[w];
		if (!vexec_bits_any(undecided, ev->nrows))
			break;
		ev->case_value = value;
		c = vexec_eval(ev, cond, undecided);
		ev->case_value = outer_value;
		bool_bits(ev, c, &t, &va);
		take = vexec_bitmap_alloc(ev->work, ev->nrows, false);
		for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		{
			uint64		u = undecided[w] & ~ev->redo[w];

			take[w] = u & t[w] & (va ? va[w] : ~UINT64CONST(0));
			undecided[w] = u & ~take[w];
		}
		if (vexec_bits_any(take, ev->nrows))
			copy_rows(ev, out, vexec_eval(ev, result, take), take);
	}
	for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		undecided[w] &= ~ev->redo[w];
	if (vexec_bits_any(undecided, ev->nrows))
		copy_rows(ev, out, vexec_eval(ev, e->args[e->nargs - 1], undecided), undecided);
	vexec_node_count_kernel(ev->node);
	return out;
}

/*
 * COALESCE: each argument over the rows every argument before it left NULL,
 * as PostgreSQL computes them; NULL where all of them are.
 */
static VexecVec *
eval_coalesce(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	uint64	   *undecided = live_rows(ev, active);
	VexecVec   *out = new_register(ev, e->type, NULL);
	int			i,
				w;

	for (i = 0; i < e->nargs && vexec_bits_any(undecided, ev->nrows); i++)
	{
		VexecVec   *a = vexec_eval(ev, e->args[i], undecided);
		uint64	   *take = vexec_bitmap_alloc(ev->work, ev->nrows, false);

		for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		{
			uint64		u = undecided[w] & ~ev->redo[w];

			take[w] = u & valid_word(a, w);
			undecided[w] = u & ~take[w];
		}
		if (vexec_bits_any(take, ev->nrows))
			copy_rows(ev, out, a, take);
	}
	for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		undecided[w] &= ~ev->redo[w];
	null_rows(ev, out, undecided);
	vexec_node_count_kernel(ev->node);
	return out;
}

/* NULLIF(a, b): a, NULL where a = b holds. */
static VexecVec *
eval_nullif(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	uint64	   *live = live_rows(ev, active);
	VexecVec   *a = vexec_eval(ev, e->args[0], live);
	VexecVec   *eq = vexec_eval(ev, e->args[1], live);
	VexecVec   *out = new_register(ev, e->type, NULL);
	uint64	   *keep;
	uint64	   *equal;
	uint64	   *t;
	uint64	   *va;
	int			w;

	bool_bits(ev, eq, &t, &va);
	/* NULLIF only changes validity. Copy a flat fixed-width payload once,
	 * including the unused slots, and combine the two sources of NULLs.
	 * An unknown comparison leaves a non-NULL first argument intact. */
	if (a->encoding == VEXEC_FLAT && a->shape.layout == VEXEC_FIXED &&
		a->shape.width == a->shape.stride &&
		vexec_shape_equal(&a->shape, &out->shape))
	{
		memcpy(out->values, a->values, (Size) ev->nrows * a->shape.stride);
		for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		{
			uint64		match = t[w] & (va ? va[w] : ~UINT64CONST(0));
			uint64		nulls = live[w] & ~ev->redo[w] & (match | ~valid_word(a, w));

			if (nulls)
				set_null_word(ev, out, w, nulls);
		}
		vexec_node_count_kernel(ev->node);
		return out;
	}
	keep = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	equal = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
	{
		uint64		l = live[w] & ~ev->redo[w];

		equal[w] = l & t[w] & (va ? va[w] : ~UINT64CONST(0));
		keep[w] = l & ~equal[w];
	}
	copy_rows(ev, out, a, keep);
	null_rows(ev, out, equal);
	vexec_node_count_kernel(ev->node);
	return out;
}

static VexecVec *
eval_and_or(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	bool		is_and = e->kind == VE_AND;
	int			n = ev->nrows;
	uint64	   *undecided = live_rows(ev, active);
	uint64	   *decided = vexec_bitmap_alloc(ev->work, n, false);	/* false for AND,
																	 * true for OR */
	uint64	   *nulls = vexec_bitmap_alloc(ev->work, n, false);
	uint64	   *truth;
	uint64	   *valid = NULL;
	int			i,
				w;

	for (i = 0; i < e->nargs && vexec_bits_any(undecided, n); i++)
	{
		VexecVec   *a = vexec_eval(ev, e->args[i], undecided);
		uint64	   *t;
		uint64	   *va;

		bool_bits(ev, a, &t, &va);
		for (w = 0; w < VEXEC_WORDS(n); w++)
		{
			uint64		u = undecided[w] & ~ev->redo[w];
			uint64		vv = va ? va[w] : ~UINT64CONST(0);
			uint64		hit = u & vv & (is_and ? ~t[w] : t[w]);

			decided[w] |= hit;
			nulls[w] |= u & ~vv;
			undecided[w] = u & ~hit;
		}
	}

	/*
	 * AND: false where decided, else NULL where any operand was NULL, else
	 * true.  OR: true where decided, else NULL, else false.
	 */
	truth = vexec_bitmap_alloc(ev->work, n, false);
	for (w = 0; w < VEXEC_WORDS(n); w++)
	{
		uint64		null_only = nulls[w] & ~decided[w];

		if (null_only)
		{
			if (valid == NULL)
				valid = vexec_bitmap_alloc(ev->work, n, true);
			valid[w] &= ~null_only;
		}
		if (is_and)
			truth[w] = ~decided[w] & ~null_only;
		else
			truth[w] = decided[w];
	}
	return bool_register(ev, truth, valid);
}

static VexecVec *
eval_not(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *a = vexec_eval(ev, e->args[0], active);
	uint64	   *t;
	uint64	   *va;
	uint64	   *truth;
	int			w;

	bool_bits(ev, a, &t, &va);
	truth = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		truth[w] = ~t[w];
	return bool_register(ev, truth, va ? vexec_bits_copy(ev->work, va, ev->nrows) : NULL);
}

/* IS [NOT] NULL: never NULL itself. */
static VexecVec *
eval_nulltest(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *a = vexec_eval(ev, e->args[0], active);
	bool		want_null = e->testtype == IS_NULL;
	uint64	   *truth;

	/* An indexed join column's validity is in its base row order. */
	if (a->encoding == VEXEC_JOIN_INDEXED)
	{
		truth = vexec_bitmap_alloc(ev->work, ev->nrows, false);
		for (int r = 0; r < ev->nrows; r++)
			if (vexec_vec_isnull(a, r) == want_null)
				vexec_bit_set(truth, r);
	}
	else if (a->validity == NULL || a->encoding == VEXEC_CONST)
		truth = vexec_bitmap_alloc(ev->work, ev->nrows, vexec_vec_isnull(a, 0) == want_null);
	else
	{
		/* Flat vectors and dictionary codes have one validity bit per
		 * input row. Start with all rows to mask off the last word's tail. */
		truth = vexec_bitmap_alloc(ev->work, ev->nrows, true);
		for (int w = 0; w < VEXEC_WORDS(ev->nrows); w++)
			truth[w] &= want_null ? ~a->validity[w] : a->validity[w];
	}
	return bool_register(ev, truth, NULL);
}

/* IS [NOT] TRUE / FALSE / UNKNOWN: never NULL itself. */
static VexecVec *
eval_booltest(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *a = vexec_eval(ev, e->args[0], active);
	uint64	   *t;
	uint64	   *va;
	uint64	   *truth = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	int			w;

	bool_bits(ev, a, &t, &va);
	for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
	{
		uint64		vv = va ? va[w] : ~UINT64CONST(0);
		uint64		r;

		switch (e->testtype)
		{
			case IS_TRUE:
				r = vv & t[w];
				break;
			case IS_NOT_TRUE:
				r = ~(vv & t[w]);
				break;
			case IS_FALSE:
				r = vv & ~t[w];
				break;
			case IS_NOT_FALSE:
				r = ~(vv & ~t[w]);
				break;
			case IS_UNKNOWN:
				r = ~vv;
				break;
			default:			/* IS_NOT_UNKNOWN */
				r = vv;
				break;
		}
		truth[w] = r;
	}
	return bool_register(ev, truth, NULL);
}

/*
 * The rows a strict call computes, and its result's validity: the live
 * rows whose arguments are all valid.  *none when a constant argument is
 * NULL.
 */
static uint64 *
strict_rows(VexecEval *ev, VexecVec **args, int nargs, const uint64 *live, uint64 **validity)
{
	uint64	   *valid = NULL;
	int			i;

	for (i = 0; i < nargs; i++)
	{
		VexecVec   *a = args[i];

		if (a->validity == NULL)
			continue;
		if (a->encoding == VEXEC_CONST)
		{
			if (!vexec_bit(a->validity, 0))
			{
				valid = vexec_bitmap_alloc(ev->work, ev->nrows, false);
				break;
			}
			continue;
		}
		valid = valid == NULL ? vexec_bits_copy(ev->work, a->validity, ev->nrows)
			: vexec_bits_and(ev->work, valid, a->validity, ev->nrows);
	}
	*validity = valid;
	return vexec_bits_and(ev->work, live, valid, ev->nrows);
}

/* A declared call's kernel: no variant, so call_rows() runs it. */
static bool
declared_variant(VexecKernelCall *kc, VexecVec **args, VexecVariant *v)
{
	(void) kc;
	(void) args;
	(void) v;
	return false;
}

const VexecKernelDef vexec_declared_kernel = {"declared", false, NULL, declared_variant};

/* Decoded values belong to the work batch, shared by every expression
 * reading this vector. Decode lazily: a later CASE arm may request rows
 * that an earlier expression did not reach. No transient Datum survives. */
typedef struct VexecDecodedCache
{
	struct VexecDecodedCache *next;
	const VexecVec *input;
	const VexecDecodedOps *ops;
	int nrows;
	uint64 *ready;
	uint64 *fields;
	VexecDecodedView view;
	uint64 *packed_ready;
	void *packed;
	const VexecDecodedBatchOps *packed_ops;
} VexecDecodedCache;

static VexecDecodedView
decoded_view(VexecEval *ev, VexecExpr *e, VexecVec *input,
			 const uint64 *compute, const VexecDecodedBatchOps *batch_ops,
			 VexecDecodedBatchView *packed, FunctionCallInfo native)
{
	const VexecDecodedOps *ops = e->decoded;
	VexecDecodedCache *cache;
	int n = input->encoding == VEXEC_CONST ? 1 : ev->nrows;
	uint64 *pack_rows = NULL;

	for (cache = ev->work->decoded; cache; cache = cache->next)
		if (cache->input == input && cache->ops == ops && cache->nrows == ev->nrows)
			break;
	if (!cache)
	{
		cache = vexec_batch_alloc0(ev->work, sizeof(*cache));
		cache->input = input;
		cache->ops = ops;
		cache->nrows = ev->nrows;
		cache->ready = vexec_bitmap_alloc(ev->work, n, false);
		if (e->decoded_required) cache->fields = vexec_batch_alloc0(ev->work, n * sizeof(uint64));
		cache->view.values = vexec_batch_alloc0(ev->work, ops->value_size * n);
		cache->view.stride = n == 1 ? 0 : ops->value_size;
		cache->next = ev->work->decoded;
		ev->work->decoded = cache;
	}
	if (e->decoded_required && !cache->fields)
		cache->fields = vexec_batch_alloc0(ev->work, n * sizeof(uint64));
	if (packed)
	{
		if (!cache->packed || cache->packed_ops != batch_ops)
		{
			cache->packed = vexec_batch_alloc0(ev->work, batch_ops->size(n));
			cache->packed_ready = vexec_bitmap_alloc(ev->work, n, false);
			cache->packed_ops = batch_ops;
		}
		pack_rows = vexec_bitmap_alloc(ev->work, n, false);
		*packed = (VexecDecodedBatchView) {cache->packed, 0, n == 1};
	}
	for (int r = vexec_bits_next(compute, ev->nrows, 0); r >= 0;
		 r = vexec_bits_next(compute, ev->nrows, r + 1))
	{
		int at = input->encoding == VEXEC_CONST ? 0 : r;

		if (!vexec_bit(cache->ready, at) ||
			(e->decoded_required && (cache->fields[at] & e->decoded_required) != e->decoded_required))
		{
			bool isnull;
			Datum value = vexec_vec_datum(ev->work, input, r, &isnull);
			void *dest = (char *) cache->view.values + at * ops->value_size;

			Assert(!isnull);
			if (e->decoded_required)
			{
				MemoryContext old = MemoryContextSwitchTo(ev->econtext->ecxt_per_tuple_memory);
				native->args[0] = (NullableDatum) {value, false};
				native->isnull = false;
				native->flinfo->fn_extra = NULL;
				cache->fields[at] |= e->decoded_fields->decode(e->decl, value, dest, e->decoded_required, native);
				MemoryContextSwitchTo(old);
				ResetExprContext(ev->econtext);
			}
			else if (!batch_ops || !batch_ops->decode_inline || !batch_ops->decode_inline(value, dest))
			{
				MemoryContext old = MemoryContextSwitchTo(ev->econtext->ecxt_per_tuple_memory);

				ops->decode(value, dest);
				MemoryContextSwitchTo(old);
				ResetExprContext(ev->econtext);
			}
			vexec_bit_set(cache->ready, at);
			ev->node->stats.decoded_rows++;
		}
		else
			ev->node->stats.decoded_reuses++;
		if (packed && !vexec_bit(cache->packed_ready, at))
		{
			vexec_bit_set(pack_rows, at);
			vexec_bit_set(cache->packed_ready, at);
		}
	}
	if (packed && vexec_bits_any(pack_rows, n))
		batch_ops->pack(n, cache->view.values, pack_rows, cache->packed);
	return cache->view;
}

static void
call_decoded(VexecEval *ev, VexecExpr *e, VexecVec **args,
			 const uint64 *compute, VexecVec *out)
{
	VexecDecodedView views[VEXEC_KERNEL_MAXARGS];
	NullableDatum *results;
	uint64 *decided = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	int done = 0;
	LOCAL_FCINFO(native, VEXEC_KERNEL_MAXARGS);
	InitFunctionCallInfoData(*native, e->finfo, e->nargs, e->collation, NULL, NULL);

	if (e->decoded_batch && e->type->typid == BOOLOID && e->decoded_batch->supports(e->decl))
	{
		VexecDecodedBatchView packed[VEXEC_KERNEL_MAXARGS];
		uint64 *truth = vexec_bitmap_alloc(ev->work, ev->nrows, false);
		uint64 *valid = out->validity ? vexec_bits_copy(ev->work, out->validity, ev->nrows) :
			vexec_bitmap_alloc(ev->work, ev->nrows, true);

		for (int i = 0; i < e->nargs; i++)
			decoded_view(ev, e, args[i], compute, e->decoded_batch, &packed[i], native);
		e->decoded_batch->evaluate_mask(e->decl, ev->nrows, packed, compute, truth, decided);
		for (int w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		{
			uint64 redo = compute[w] & ~decided[w];

			ev->redo[w] |= redo;
			valid[w] &= ~redo;
			truth[w] &= compute[w] & decided[w];
			done += pg_popcount64(compute[w] & decided[w]);
		}
		*out = *bool_register(ev, truth, valid);
		vexec_node_count_declared(ev->node, done);
		return;
	}
	results = vexec_batch_alloc0(ev->work, sizeof(*results) * ev->nrows);
	for (int i = 0; i < e->nargs; i++)
		views[i] = decoded_view(ev, e, args[i], compute, e->decoded_batch, NULL, native);
	e->decoded->evaluate(e->decl, ev->nrows, views, compute, results, decided);
	for (int r = vexec_bits_next(compute, ev->nrows, 0); r >= 0;
		 r = vexec_bits_next(compute, ev->nrows, r + 1))
	{
		if (vexec_bit(decided, r))
		{
			register_store(ev, out, r, results[r].value, results[r].isnull);
			done++;
		}
		else
		{
			vexec_bit_set(ev->redo, r);
			register_store(ev, out, r, (Datum) 0, true);
		}
	}
	vexec_node_count_declared(ev->node, done);
}

/* Evaluate only rows surviving the filter. Bound detoasted input memory
 * to one small block and leave dimension errors to the ordered redo path. */
static void
call_const_batch(VexecEval *ev, VexecExpr *e, VexecVec *left, const uint64 *compute,
				 FunctionCallInfo call, VexecVec *out)
{
	int			rows[16];
	Datum		values[lengthof(rows)];
	NullableDatum results[lengthof(rows)];
	int			row = vexec_bits_next(compute, ev->nrows, 0);
	int			done = 0;

	while (row >= 0)
	{
		MemoryContext old = MemoryContextSwitchTo(ev->econtext->ecxt_per_tuple_memory);
		int			n = 0;

		while (row >= 0 && n < lengthof(rows))
		{
			bool		isnull;
			Datum		value = vexec_vec_datum(ev->work, left, row, &isnull);

			Assert(!isnull);
			rows[n] = row;
			values[n++] = PointerGetDatum(PG_DETOAST_DATUM(value));
			row = vexec_bits_next(compute, ev->nrows, row + 1);
		}
		e->pack->batch_right_const(call, n, values, results);
		MemoryContextSwitchTo(old);
		for (int i = 0; i < n; i++)
		{
			if (results[i].isnull)
				vexec_bit_set(ev->redo, rows[i]);
			else
				done++;
			register_store(ev, out, rows[i], results[i].value, results[i].isnull);
		}
		ResetExprContext(ev->econtext);
	}
	vexec_node_count_declared(ev->node, done);
}

/*
 * A call bound to a kernel pack's declaration (vexec_kernels.h, packs.c):
 * the extension's own function through fmgr, a row at a time over the rows
 * it computes, with one prepared call frame, where its declaration lets it
 * run ahead of PostgreSQL's order:
 *
 *	never raises	the function, on every row;
 *	check			the pack's check, then the function where the check
 *					passes; the call's varlena arguments detoasted once a
 *					row first -- a constant once a batch -- and handed to
 *					both, so that neither reads a toasted value again;
 *	prefilter		the pack's prefilter, under an ErrorSaveContext: its
 *					answer where it gives one; the function is never called.
 *
 * A row the check fails or the prefilter leaves undecided goes to redo:
 * PostgreSQL's evaluator calls the function there, in row order, when the
 * row is asked for, and raises its error, if any, where PostgreSQL would.
 * The pack's function has a call frame of its own, its flinfo fn_extra NULL
 * at every row: it keeps nothing from row to row.  Each row's memory -- the
 * detoasted values, what the functions allocate -- is reset after it.
 */
static VexecVec *
call_declared(VexecEval *ev, VexecExpr *e, VexecVec **args, const uint64 *compute,
			  uint64 *validity)
{
	const VexecKernelDecl *decl = e->decl;
	MemoryContext rowcxt = ev->econtext->ecxt_per_tuple_memory;
	VexecVec   *v = new_register(ev, e->type, NULL);
	LOCAL_FCINFO(fcinfo, VEXEC_KERNEL_MAXARGS);
	LOCAL_FCINFO(pfcinfo, VEXEC_KERNEL_MAXARGS);
	FmgrInfo	pflinfo;
	ErrorSaveContext escontext = {T_ErrorSaveContext};
	bool		detoast[VEXEC_KERNEL_MAXARGS];
	NullableDatum constargs[VEXEC_KERNEL_MAXARGS];
	int			computed = 0;
	int			r,
				i;

	if (validity)
		v->validity = vexec_bits_copy(ev->work, validity, ev->nrows);
	if (e->prepared_predicate)
	{
		VexecVec   *input = args[e->predicate_input];
		MemoryContext old = MemoryContextSwitchTo(rowcxt);
		int			pending = 0;

		for (r = vexec_bits_next(compute, ev->nrows, 0); r >= 0;
			 r = vexec_bits_next(compute, ev->nrows, r + 1))
		{
			bool		isnull;
			bool		result = false;
			Datum		value = vexec_vec_datum(ev->work, input, r, &isnull);
			bool		decided = e->prepared_predicate(e->extra, value, &result);

			Assert(!isnull);
			if (decided)
				computed++;
			else
				vexec_bit_set(ev->redo, r);
			register_store(ev, v, r, BoolGetDatum(result), !decided);
			if (++pending == 16)
			{
				ResetExprContext(ev->econtext);
				pending = 0;
			}
		}
		MemoryContextSwitchTo(old);
		ResetExprContext(ev->econtext);
		vexec_node_count_declared(ev->node, computed);
		return v;
	}
	if (e->decoded)
	{
		call_decoded(ev, e, args, compute, v);
		return v;
	}
	InitFunctionCallInfoData(*fcinfo, e->finfo, e->nargs, e->collation, NULL, NULL);
	/* the pack's function's frame: no catalog entry, no state */
	MemSet(&pflinfo, 0, sizeof(pflinfo));
	pflinfo.fn_addr = decl->fn;
	pflinfo.fn_oid = InvalidOid;
	pflinfo.fn_nargs = e->nargs;
	pflinfo.fn_mcxt = rowcxt;
	InitFunctionCallInfoData(*pfcinfo, &pflinfo, e->nargs, e->collation,
							 decl->kind == VEXEC_DECL_PREFILTER ? (Node *) &escontext : NULL,
							 NULL);

	/* a check's varlena arguments are detoasted; a constant's, once */
	for (i = 0; i < e->nargs; i++)
	{
		detoast[i] = decl->kind == VEXEC_DECL_CHECK && args[i]->type->typlen == -1;
		if (args[i]->encoding != VEXEC_CONST)
			continue;
		constargs[i].value = vexec_vec_datum(ev->work, args[i], 0, &constargs[i].isnull);
		if (detoast[i] && !constargs[i].isnull)
		{
			MemoryContext old = MemoryContextSwitchTo(ev->work->mcxt);

			constargs[i].value = PointerGetDatum(PG_DETOAST_DATUM(constargs[i].value));
			MemoryContextSwitchTo(old);
		}
	}

	if (e->pack->size >= offsetof(VexecKernelPack, batch_right_const) + sizeof(e->pack->batch_right_const) &&
		e->pack->minor >= 1 && e->pack->batch_right_const && e->strict && e->nargs == 2 &&
		e->type->typid == FLOAT8OID && detoast[0] && detoast[1] &&
		args[1]->encoding == VEXEC_CONST && !constargs[1].isnull)
	{
		fcinfo->args[1] = constargs[1];
		call_const_batch(ev, e, args[0], compute, fcinfo, v);
		return v;
	}

	for (r = vexec_bits_next(compute, ev->nrows, 0); r >= 0;
		 r = vexec_bits_next(compute, ev->nrows, r + 1))
	{
		MemoryContext old = MemoryContextSwitchTo(rowcxt);
		Datum		result = (Datum) 0;
		bool		isnull = true;
		bool		decided = true;

		for (i = 0; i < e->nargs; i++)
		{
			if (args[i]->encoding == VEXEC_CONST)
				fcinfo->args[i] = constargs[i];
			else
			{
				fcinfo->args[i].value = vexec_vec_datum(ev->work, args[i], r,
														&fcinfo->args[i].isnull);
				if (detoast[i] && !fcinfo->args[i].isnull)
					fcinfo->args[i].value = PointerGetDatum(PG_DETOAST_DATUM(fcinfo->args[i].value));
			}
		}
		switch (decl->kind)
		{
			case VEXEC_DECL_NEVER_RAISES:
				fcinfo->isnull = false;
				result = FunctionCallInvoke(fcinfo);
				isnull = fcinfo->isnull;
				break;
			case VEXEC_DECL_CHECK:
				{
					Datum		ok;

					for (i = 0; i < e->nargs; i++)
						pfcinfo->args[i] = fcinfo->args[i];
					pflinfo.fn_extra = NULL;
					pfcinfo->isnull = false;
					ok = FunctionCallInvoke(pfcinfo);
					decided = !pfcinfo->isnull && DatumGetBool(ok);
					if (decided)
					{
						fcinfo->isnull = false;
						result = FunctionCallInvoke(fcinfo);
						isnull = fcinfo->isnull;
					}
					break;
				}
			case VEXEC_DECL_PREFILTER:
				for (i = 0; i < e->nargs; i++)
					pfcinfo->args[i] = fcinfo->args[i];
				pflinfo.fn_extra = NULL;
				pfcinfo->isnull = false;
				escontext.error_occurred = false;
				result = FunctionCallInvoke(pfcinfo);
				decided = !SOFT_ERROR_OCCURRED(&escontext);
				isnull = pfcinfo->isnull;
				break;
			default:
				elog(ERROR, "vexec: unknown declaration %d of pack \"%s\"",
					 decl->kind, e->pack->name);
		}
		MemoryContextSwitchTo(old);
		if (decided)
		{
			register_store(ev, v, r, result, isnull);
			computed++;
		}
		else
		{
			vexec_bit_set(ev->redo, r);
			register_store(ev, v, r, (Datum) 0, true);
		}
		ResetExprContext(ev->econtext);
	}
	vexec_node_count_declared(ev->node, computed);
	return v;
}

/*
 * The row-by-row variant: the function through fmgr, for one that cannot
 * raise; for one that can, its rows go to PostgreSQL's evaluator.  A call
 * bound to a kernel pack's declaration has its own (call_declared()).
 */
static VexecVec *
call_rows(VexecEval *ev, VexecExpr *e, VexecVec **args, const uint64 *compute,
		  uint64 *validity)
{
	VexecVec   *v;
	LOCAL_FCINFO(fcinfo, VEXEC_KERNEL_MAXARGS);
	int			r;

	if (e->decl != NULL)
		return call_declared(ev, e, args, compute, validity);
	if (e->kernel->can_fail)
	{
		vexec_bits_or_into(ev->redo, compute, ev->nrows);
		v = new_register(ev, e->type, NULL);
		v->validity = vexec_bitmap_alloc(ev->work, ev->nrows, false);
		return v;
	}
	v = new_register(ev, e->type, NULL);
	if (validity)
		v->validity = vexec_bits_copy(ev->work, validity, ev->nrows);
	InitFunctionCallInfoData(*fcinfo, e->finfo, e->nargs, e->collation, NULL, NULL);
	for (r = vexec_bits_next(compute, ev->nrows, 0); r >= 0;
		 r = vexec_bits_next(compute, ev->nrows, r + 1))
	{
		Datum		result;
		int			i;
		MemoryContext old;

		for (i = 0; i < e->nargs; i++)
		{
			fcinfo->args[i].value = vexec_vec_datum(ev->work, args[i], vexec_arg_row(args[i], r),
													&fcinfo->args[i].isnull);
		}
		old = MemoryContextSwitchTo(ev->econtext->ecxt_per_tuple_memory);
		fcinfo->isnull = false;
		result = FunctionCallInvoke(fcinfo);
		MemoryContextSwitchTo(old);
		register_store(ev, v, r, result, fcinfo->isnull);
		ResetExprContext(ev->econtext);
	}
	return v;
}

/* Isolate speculative scalar or aggregate batch calls. The caller retains
 * any successful results in its own context and can replay data errors in
 * PostgreSQL's row order. Resource errors and cancellation propagate. */
bool
vexec_try_batch(void (*call)(void *), void *arg)
{
	MemoryContext caller = CurrentMemoryContext;
	ResourceOwner owner = CurrentResourceOwner;
	volatile bool ok = false;

	BeginInternalSubTransaction(NULL);
	PG_TRY();
	{
		MemoryContextSwitchTo(caller);
		call(arg);
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(caller);
		CurrentResourceOwner = owner;
		ok = true;
	}
	PG_CATCH();
	{
		ErrorData  *error;
		int			category;

		MemoryContextSwitchTo(caller);
		error = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(caller);
		CurrentResourceOwner = owner;
		category = ERRCODE_TO_CATEGORY(error->sqlerrcode);
		if (category == ERRCODE_TRANSACTION_ROLLBACK ||
			category == ERRCODE_INSUFFICIENT_RESOURCES ||
			category == ERRCODE_PROGRAM_LIMIT_EXCEEDED ||
			category == ERRCODE_OPERATOR_INTERVENTION ||
			category == ERRCODE_SYSTEM_ERROR || category == ERRCODE_INTERNAL_ERROR)
			ReThrowError(error);
		FreeErrorData(error);
	}
	PG_END_TRY();
	return ok;
}

typedef struct BatchUdfCall
{
	FunctionCallInfo fcinfo;
	Datum		result;
} BatchUdfCall;

static void
invoke_batch_udf(void *arg)
{
	BatchUdfCall *call = arg;
	PgStat_FunctionCallUsage usage;

	pgstat_init_function_usage(call->fcinfo, &usage);
	call->result = FunctionCallInvoke(call->fcinfo);
	pgstat_end_function_usage(&usage, true);
	if (!call->fcinfo->isnull)
		call->result = PointerGetDatum(DatumGetArrayTypePCopy(call->result));
}

static VexecVec *
eval_batch_udf(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *out = new_register(ev, e->type, NULL);
	VexecVec  **args;
	uint64	   *live = live_rows(ev, active);
	FunctionCallInfo fcinfo;
	MemoryContext old;
	Datum	   *values;
	bool	   *nulls;
	BatchUdfCall call;
	int			count;
	int			lower = 1;

	/* A preceding lazy qual or aggregate FILTER may still reject these rows. */
	if (!ev->exact)
	{
		vexec_bits_or_into(ev->redo, live, ev->nrows);
		return out;
	}
	args = vexec_batch_alloc(ev->work, sizeof(*args) * e->nargs);
	for (int i = 0; i < e->nargs; i++)
		args[i] = kernel_arg(ev, vexec_eval(ev, e->args[i], live), NULL, i);
	live = live_rows(ev, live);
	count = vexec_bits_count(live, ev->nrows);
	if (count == 0)
		return out;

	old = MemoryContextSwitchTo(ev->econtext->ecxt_per_tuple_memory);
	fcinfo = palloc(SizeForFunctionCallInfo(e->nargs));
	InitFunctionCallInfoData(*fcinfo, e->finfo, e->nargs, e->collation, NULL, NULL);
	values = palloc(sizeof(*values) * count);
	nulls = palloc(sizeof(*nulls) * count);
	for (int i = 0; i < e->nargs; i++)
	{
		VexecType  *type = e->args[i]->type;
		int			j = 0;

		VEXEC_FOREACH_ROW(live, ev->nrows, r)
		{
			values[j] = vexec_vec_datum(ev->work, args[i], r, &nulls[j]);
			j++;
		}
		fcinfo->args[i].value = PointerGetDatum(
			construct_md_array(values, nulls, 1, &count, &lower, type->typid,
							   type->typlen, type->typbyval, type->typalign));
		fcinfo->args[i].isnull = false;
	}
	call.fcinfo = fcinfo;
	if (!vexec_try_batch(invoke_batch_udf, &call) || fcinfo->isnull)
		vexec_bits_or_into(ev->redo, live, ev->nrows);
	else
	{
		ArrayType  *array = vexec_batch_result(call.result, e->type->typid, count);
		ArrayIterator iter = array_create_iterator(array, 0, NULL);

		VEXEC_FOREACH_ROW(live, ev->nrows, r)
		{
			Datum		value;
			bool		isnull;

			if (!array_iterate(iter, &value, &isnull))
				elog(ERROR, "batch UDF result ended early");
			register_store(ev, out, r, value, isnull);
		}
		array_free_iterator(iter);
		ev->node->stats.udf_calls++;
		ev->node->stats.udf_rows += count;
	}
	MemoryContextSwitchTo(old);
	ResetExprContext(ev->econtext);
	return out;
}

typedef struct VectorScalarCall
{
	const VexecVectorKernels *kernels;
	VexecVectorBatch batch;
	VexecSelectiveOutput out;
	bool		accepted;
} VectorScalarCall;

static void
invoke_vector_scalar(void *arg)
{
	VectorScalarCall *call = arg;

	call->accepted = call->kernels->scalar(&call->batch, &call->out.output);
}

static VexecVec *
eval_vector_udf(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VectorScalarCall call = {0};
	VexecVectorBatch *batch = &call.batch;
	VexecShape	shape;
	VexecVec   *out;
	VexecVec  **args;
	uint64	   *live = live_rows(ev, active);
	MemoryContext old;

	vexec_type_shape(e->type, &ev->node->layout, &shape);
	out = new_register(ev, e->type, &shape);
	vexec_vector_output(ev->work, out, &call.out.output);
	if (!ev->exact)
	{
		vexec_bits_or_into(ev->redo, live, ev->nrows);
		return out;
	}
	args = vexec_batch_alloc(ev->work, sizeof(*args) * Max(e->nargs, 1));
	for (int i = 0; i < e->nargs; i++)
		args[i] = vexec_eval(ev, e->args[i], live);
	live = live_rows(ev, live);
	if (e->strict)
		for (int i = 0; i < e->nargs; i++)
			if (args[i]->validity || args[i]->encoding == VEXEC_JOIN_INDEXED)
				VEXEC_FOREACH_ROW(live, ev->nrows, r)
				{
					if (vexec_vec_isnull(args[i], r))
						vexec_bit_clear(live, r);
				}
	batch->count = vexec_bits_count(live, ev->nrows);
	if (!batch->count)
		return out;
	if (batch->count != ev->nrows)
	{
		int		   *rows = vexec_batch_alloc(ev->work, sizeof(int) * batch->count);
		int			n = 0;

		VEXEC_FOREACH_ROW(live, ev->nrows, r)
			rows[n++] = r;
		vexec_vector_selection(batch, rows, n);
	}
	call.kernels = e->vector;
	if (e->vector->flags & VEXEC_VECTOR_SCALAR_ROW_REPLAY)
		call.out.redo = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	batch->function = e->funcid;
	batch->collation = e->collation;
	batch->nargs = e->nargs;
	batch->args = vexec_vector_inputs(ev->work, args, e->nargs);
	batch->nrows = ev->nrows;
	old = MemoryContextSwitchTo(ev->econtext->ecxt_per_tuple_memory);
	if (!vexec_try_batch(invoke_vector_scalar, &call) || !call.accepted)
	{
		vexec_bits_or_into(ev->redo, live, ev->nrows);
		/* Discard any partial writes, including borrowed by-reference values. */
		out = new_register(ev, e->type, &shape);
		vexec_vector_output(ev->work, out, &call.out.output);
	}
	else
	{
		if (call.out.redo)
		{
			VEXEC_FOREACH_ROW(call.out.redo, ev->nrows, row)
			{
				if (!vexec_bit(live, row))
					continue;
				vexec_bit_set(ev->redo, row);
				vexec_bit_clear(out->validity, row);
				batch->count--;
			}
		}
		ev->node->stats.vector_calls++;
		ev->node->stats.vector_rows += batch->count;
	}
	MemoryContextSwitchTo(old);
	ResetExprContext(ev->econtext);
	return out;
}

/* A call with a kernel. */
static VexecVec *
eval_call(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *args[VEXEC_KERNEL_MAXARGS];
	uint64	   *live = live_rows(ev, active);
	uint64	   *validity = NULL;
	uint64	   *compute;
	VexecKernelCall kc;
	VexecVariant variant;
	VexecVec   *result;
	int			i;

	for (i = 0; i < e->nargs; i++)
		args[i] = kernel_arg(ev, vexec_eval(ev, e->args[i], live), e->kernel, i);
	/* the arguments' evaluation may have sent rows to redo */
	live = live_rows(ev, live);

	if (e->strict)
		compute = strict_rows(ev, args, e->nargs, live, &validity);
	else
		compute = live;

	memset(&kc, 0, sizeof(kc));
	kc.work = ev->work;
	kc.nrows = ev->nrows;
	kc.active = compute;
	kc.nargs = e->nargs;
	kc.call = e;
	for (i = 0; i < e->nargs; i++)
		kc.args[i] = args[i];
	memset(&variant, 0, sizeof(variant));
	if (!e->kernel->variant(&kc, args, &variant))
		return call_rows(ev, e, args, compute, validity);
	for (i = 0; i < e->nargs; i++)
		kc.args[i] = args[i];

	result = vexec_batch_alloc0(ev->work, sizeof(VexecVec));
	result->type = e->type;
	vexec_vec_init(ev->work, result, &variant.result, ev->nrows);
	if (e->strict)
		result->validity = validity ? vexec_bits_copy(ev->work, validity, ev->nrows) : NULL;
	kc.result = result;
	kc.failed = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	if (vexec_bits_any(compute, ev->nrows))
		variant.fn(&kc);
	if (e->kernel->can_fail)
		keep_failures(ev, kc.failed, compute);
	vexec_node_count_kernel(ev->node);
	return result;
}

/* IS DISTINCT FROM, through the equality's kernel. */
static VexecVec *
eval_distinct(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *args[VEXEC_KERNEL_MAXARGS];
	uint64	   *live = live_rows(ev, active);
	uint64	   *both;
	uint64	   *validity = NULL;
	uint64	   *truth;
	VexecKernelCall kc;
	VexecVariant variant;
	VexecVec   *eq;
	int			r;

	for (r = 0; r < 2; r++)
		args[r] = kernel_arg(ev, vexec_eval(ev, e->args[r], live), NULL, r);
	live = live_rows(ev, live);
	both = strict_rows(ev, args, 2, live, &validity);

	memset(&kc, 0, sizeof(kc));
	kc.work = ev->work;
	kc.nrows = ev->nrows;
	kc.active = both;
	kc.nargs = 2;
	kc.call = e;
	kc.args[0] = args[0];
	kc.args[1] = args[1];
	if (e->kernel->variant(&kc, args, &variant))
	{
		kc.args[0] = args[0];
		kc.args[1] = args[1];
		eq = vexec_batch_alloc0(ev->work, sizeof(VexecVec));
		eq->type = e->type;
		vexec_vec_init(ev->work, eq, &variant.result, ev->nrows);
		kc.result = eq;
		kc.failed = vexec_bitmap_alloc(ev->work, ev->nrows, false);
		if (vexec_bits_any(both, ev->nrows))
			variant.fn(&kc);
		if (e->kernel->can_fail)
			keep_failures(ev, kc.failed, both);
	}
	else
		eq = call_rows(ev, e, args, both, NULL);

	/* distinct: exactly one NULL, or both valid and not equal */
	if (eq->shape.layout == VEXEC_BIT_BOOL && eq->encoding == VEXEC_FLAT &&
		args[0]->encoding != VEXEC_JOIN_INDEXED && args[1]->encoding != VEXEC_JOIN_INDEXED)
	{
		/* The equality result is private to this step. Its bits outside
		 * both are unspecified, including those for two NULL inputs. */
		truth = eq->values;
		for (int w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		{
			uint64		one_null = valid_word(args[0], w) ^ valid_word(args[1], w);

			truth[w] = (live[w] & one_null) | (both[w] & ~truth[w]);
		}
		return bool_register(ev, truth, NULL);
	}
	truth = vexec_bitmap_alloc(ev->work, ev->nrows, false);
	for (r = 0; r < ev->nrows; r++)
	{
		bool		n0 = vexec_vec_isnull(args[0], r);
		bool		n1 = vexec_vec_isnull(args[1], r);
		bool		d;

		if (n0 || n1)
			d = n0 != n1;
		else if (eq->shape.layout == VEXEC_BIT_BOOL)
			d = !vexec_bit((uint64 *) eq->values, r);
		else
			d = ((uint8 *) eq->values)[r] == 0;
		if (d)
			vexec_bit_set(truth, r);
	}
	return bool_register(ev, truth, NULL);
}

/*
 * x op ANY / ALL (array), element by element: the comparison's kernel once
 * per element over the rows still undecided, ANY's rows decided by a true
 * comparison and ALL's by a false one into `decided`, and a NULL element's
 * or comparison's rows into `nulls`.  `compute` is used up.
 */
static void
saop_compare(VexecEval *ev, VexecExpr *e, VexecVec *x, uint64 *compute, uint64 *decided,
			 uint64 *nulls)
{
	VexecSaop  *s = (VexecSaop *) e->saop;
	int			n = ev->nrows;
	int			i,
				w;

	/* a set's elements, as registers, for the batch the set could not read */
	if (s->elems == NULL)
		vexec_saop_elems(ev->node->mcxt, s);
	if (s->nelems >= 3 && s->nelems < VEXEC_INSET_MIN &&
		e->funcid == (e->useOr ? F_INT4EQ : F_INT4NE) &&
		x->encoding == VEXEC_FLAT && x->shape.layout == VEXEC_FIXED &&
		x->shape.width == sizeof(int32) &&
		vexec_inset_small_i4(s->elems, s->nelems, x->values, compute, decided, nulls, n))
		return;
	for (i = 0; i < s->nelems && vexec_bits_any(compute, n); i++)
	{
		VexecVec   *args[2];
		VexecKernelCall kc;
		VexecVariant variant;
		VexecVec   *r;

		if (s->elems[i] == NULL)
		{
			/* a NULL element: NULL for every row still undecided */
			vexec_bits_or_into(nulls, compute, n);
			continue;
		}
		args[0] = x;
		args[1] = s->elems[i];
		memset(&kc, 0, sizeof(kc));
		kc.work = ev->work;
		kc.nrows = n;
		kc.active = compute;
		kc.nargs = 2;
		kc.call = e;
		kc.args[0] = args[0];
		kc.args[1] = args[1];
		if (e->kernel->variant(&kc, args, &variant))
		{
			kc.args[0] = args[0];
			kc.args[1] = args[1];
			r = vexec_batch_alloc0(ev->work, sizeof(VexecVec));
			r->type = e->type;
			vexec_vec_init(ev->work, r, &variant.result, n);
			kc.result = r;
			kc.failed = vexec_bitmap_alloc(ev->work, n, false);
			variant.fn(&kc);
			if (e->kernel->can_fail)
				keep_failures(ev, kc.failed, compute);
		}
		else
			r = call_rows(ev, e, args, compute, NULL);
		{
			uint64	   *t;
			uint64	   *va;

			bool_bits(ev, r, &t, &va);
			for (w = 0; w < VEXEC_WORDS(n); w++)
			{
				uint64		vv = va ? va[w] : ~UINT64CONST(0);
				uint64		hit = compute[w] & vv & (e->useOr ? t[w] : ~t[w]);

				decided[w] |= hit;
				nulls[w] |= compute[w] & ~vv;
				compute[w] &= ~hit & ~ev->redo[w];
			}
		}
	}
}

/* VEXEC_SAOP_NUMERIC's equalities of a row's value with a key (inset.h) */
typedef struct SaopScaled
{
	int64		value;
	int			scale;
} SaopScaled;

static bool
saop_scaled_eq(void *arg, Datum key)
{
	const SaopScaled *v = arg;

	return vexec_scaled_numeric_eq(v->value, v->scale, key);
}

static bool
saop_numeric_eq(void *arg, Datum key)
{
	return DatumGetBool(DirectFunctionCall2(numeric_eq, *(const Datum *) arg, key));
}

/*
 * Whether the set has row i's value, x read as saop_lookup() made it
 * readable.  A numeric is looked up by hash_numeric()'s hash and compared by
 * numeric_eq()'s rule: a scaled int64 through batch/numeric.c's own, which
 * make no numeric (F10), an int128 or a Datum through numeric.c's, which
 * allocate in the work batch's memory, the current one.
 */
static bool
saop_found(VexecEval *ev, const VexecSaopHash *h, const VexecVec *x, int i)
{
	const VexecInSet *set = h->set;
	int			r = vexec_arg_row(x, i);

	switch (h->key)
	{
		case VEXEC_SAOP_INT:
			switch (x->shape.width)
			{
				case 2:
					return vexec_inset_has_int(set, ((const int16 *) x->values)[r]);
				case 4:
					return vexec_inset_has_int(set, ((const int32 *) x->values)[r]);
				default:
					return vexec_inset_has_int(set, ((const int64 *) x->values)[r]);
			}
		case VEXEC_SAOP_OID:
			return vexec_inset_has_int(set, (int64) ((const uint32 *) x->values)[r]);
		case VEXEC_SAOP_CHAR:
			return vexec_inset_has_int(set, (int64) ((const uint8 *) x->values)[r]);
		case VEXEC_SAOP_BOOL:
			return vexec_inset_has_int(set, x->shape.layout == VEXEC_BIT_BOOL ?
									   (vexec_bit((const uint64 *) x->values, r) ? 1 : 0) :
									   (((const uint8 *) x->values)[r] != 0 ? 1 : 0));
		case VEXEC_SAOP_FLOAT:
			return vexec_inset_has_int(set,
									   vexec_inset_float_key(x->shape.width == 4 ?
															 (float8) ((const float4 *) x->values)[r] :
															 ((const float8 *) x->values)[r]));
		case VEXEC_SAOP_DATE:
			return vexec_inset_has_int(set, ((const int32 *) x->values)[r]);
		case VEXEC_SAOP_TIMESTAMP:
			return vexec_inset_has_int(set, ((const int64 *) x->values)[r]);
		case VEXEC_SAOP_UUID:
			return vexec_inset_has_bytes(set, (const char *) x->values + (Size) r * x->shape.stride,
										 UUID_LEN);
		case VEXEC_SAOP_TEXT:
		case VEXEC_SAOP_BPCHAR:
			{
				const char *p;
				Size		len;

				vexec_vec_value_bytes(x, r, &p, &len);
				if (h->key == VEXEC_SAOP_BPCHAR)
					len = vexec_inset_bpchar_len(p, (int) len);
				return vexec_inset_has_bytes(set, p, (int) len);
			}
		case VEXEC_SAOP_NUMERIC:
			{
				Datum		d;

				if (x->shape.layout == VEXEC_SCALED && x->shape.width == 8)
				{
					SaopScaled	v = {((const int64 *) x->values)[r], x->shape.scale};

					return vexec_inset_has_hashed(set, vexec_scaled_hash_numeric(v.value, v.scale),
												  saop_scaled_eq, &v);
				}
				if (x->shape.layout == VEXEC_SCALED)
					d = vexec_scaled_to_numeric(ev->work, ((const int128 *) x->values)[r],
												x->shape.scale);
				else
					d = ((const Datum *) x->values)[r];
				return vexec_inset_has_hashed(set,
											  DatumGetUInt32(DirectFunctionCall1(hash_numeric, d)),
											  saop_numeric_eq, &d);
			}
	}
	return false;
}

/*
 * x op ANY / ALL (array) of many elements, by its set (inset.h): the rows
 * of `compute` whose value the set has into `found` -- ANY's true, ALL's
 * false -- and, where the array has a NULL, every row of `compute` into
 * `nulls`, which a found row's answer overrides: ExecEvalHashedScalarArrayOp()'s
 * answers, for a strict equality (execExprInterp.c:4421-4478).  False, with
 * nothing written, where x's layout is none a key is read from here: the
 * elements are then compared one by one (saop_compare()).
 */
static bool
saop_lookup(VexecEval *ev, VexecExpr *e, VexecVec *x, const uint64 *compute, uint64 *found,
			uint64 *nulls)
{
	const VexecSaopHash *h = e->saop->hash;
	const VexecInSet *set = h->set;
	int			n = ev->nrows;
	int			layout = x->shape.layout;
	int			width = x->shape.width;
	bool		readable;
	MemoryContext old;

	switch (h->key)
	{
		case VEXEC_SAOP_INT:
			readable = layout == VEXEC_FIXED && (width == 2 || width == 4 || width == 8);
			break;
		case VEXEC_SAOP_OID:
		case VEXEC_SAOP_DATE:
			readable = layout == VEXEC_FIXED && width == 4;
			break;
		case VEXEC_SAOP_CHAR:
			readable = layout == VEXEC_FIXED && width == 1;
			break;
		case VEXEC_SAOP_TIMESTAMP:
			readable = layout == VEXEC_FIXED && width == 8;
			break;
		case VEXEC_SAOP_FLOAT:
			readable = layout == VEXEC_FIXED && (width == 4 || width == 8);
			break;
		case VEXEC_SAOP_BOOL:
			readable = layout == VEXEC_BIT_BOOL || layout == VEXEC_BYTE_BOOL;
			break;
		case VEXEC_SAOP_UUID:
			readable = layout == VEXEC_FIXED && width == UUID_LEN;
			break;
		case VEXEC_SAOP_TEXT:
		case VEXEC_SAOP_BPCHAR:
			readable = (layout == VEXEC_DATUM && x->type->typlen == -1) ||
				layout == VEXEC_VIEW || layout == VEXEC_OFFSETS;
			break;
		case VEXEC_SAOP_NUMERIC:
			readable = (layout == VEXEC_SCALED && (width == 8 || width == 16)) ||
				layout == VEXEC_DATUM;
			break;
		default:
			readable = false;
			break;
	}
	if (!readable)
		return false;

	/* a date or a timestamp kept in Arrow's epoch, back in PostgreSQL's (§3.4.2) */
	if ((h->key == VEXEC_SAOP_DATE || h->key == VEXEC_SAOP_TIMESTAMP) && x->shape.arrow_values)
	{
		VexecShape	to = x->shape;
		VexecVec   *c = vexec_batch_alloc(ev->work, sizeof(VexecVec));

		to.arrow_values = false;
		*c = *x;
		if (!vexec_vec_convert(ev->work, c, &to))
			return false;
		x = c;
	}
	/* a text Datum compressed or stored out of line, detoasted */
	if ((h->key == VEXEC_SAOP_TEXT || h->key == VEXEC_SAOP_BPCHAR) && layout == VEXEC_DATUM)
	{
		VexecKernelCall kc;

		memset(&kc, 0, sizeof(kc));
		kc.work = ev->work;
		kc.nrows = n;
		kc.active = compute;
		x = vexec_text_plain(&kc, x);
	}

	if (h->has_null)
		vexec_bits_or_into(nulls, compute, n);
	old = MemoryContextSwitchTo(ev->work->mcxt);
	if (x->encoding == VEXEC_CONST)
	{
		if (vexec_bits_any(compute, n) && saop_found(ev, h, x, 0))
			vexec_bits_or_into(found, compute, n);
	}
	else if (h->key == VEXEC_SAOP_INT && width == 4 && set->bits &&
			 set->min >= PG_INT32_MIN && set->max <= PG_INT32_MAX)
		vexec_inset_bitmap_i4(set, x->values, compute, found, n);
	else if (h->key == VEXEC_SAOP_INT && width == 4)
	{
		const int32 *v = x->values;

		VEXEC_FOREACH_ROW(compute, n, i)
			if (vexec_inset_has_int(set, v[i]))
			vexec_bit_set(found, i);
	}
	else if ((h->key == VEXEC_SAOP_INT || h->key == VEXEC_SAOP_TIMESTAMP) && width == 8)
	{
		const int64 *v = x->values;

		VEXEC_FOREACH_ROW(compute, n, i)
			if (vexec_inset_has_int(set, v[i]))
			vexec_bit_set(found, i);
	}
	else
	{
		VEXEC_FOREACH_ROW(compute, n, i)
			if (saop_found(ev, h, x, i))
			vexec_bit_set(found, i);
	}
	MemoryContextSwitchTo(old);
	return true;
}

/*
 * x op ANY / ALL (array), combined as ExecEvalScalarArrayOp combines them
 * (PG19:src/backend/executor/execExprInterp.c:4033): an empty array gives
 * false for ANY and true for ALL whatever x is; a NULL x gives NULL;
 * otherwise ANY is true where any element's comparison is true, else NULL
 * where any was NULL, else false, and ALL the reverse.  Many elements of an
 * equality are looked up in a set, as ExecEvalHashedScalarArrayOp() looks
 * them up (saop_lookup()); others are compared one by one.
 */
static VexecVec *
eval_saop(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecSaop  *s = (VexecSaop *) e->saop;
	uint64	   *live = live_rows(ev, active);
	VexecVec   *x;
	uint64	   *xvalid = NULL;
	uint64	   *compute;
	uint64	   *decided;
	uint64	   *nulls;
	uint64	   *truth;
	uint64	   *valid = NULL;
	int			n = ev->nrows;
	int			w;

	if (s->array_null)
		return bool_register(ev, vexec_bitmap_alloc(ev->work, n, false),
							 vexec_bitmap_alloc(ev->work, n, false));
	if (s->nelems == 0)
		return bool_register(ev, vexec_bitmap_alloc(ev->work, n, !e->useOr), NULL);

	x = kernel_arg(ev, vexec_eval(ev, e->args[0], live), NULL, 0);
	live = live_rows(ev, live);
	compute = strict_rows(ev, &x, 1, live, &xvalid);
	decided = vexec_bitmap_alloc(ev->work, n, false);
	nulls = vexec_bitmap_alloc(ev->work, n, false);

	if (s->hash == NULL || !saop_lookup(ev, e, x, compute, decided, nulls))
		saop_compare(ev, e, x, compute, decided, nulls);

	truth = vexec_bitmap_alloc(ev->work, n, false);
	for (w = 0; w < VEXEC_WORDS(n); w++)
	{
		uint64		xnull = xvalid ? ~xvalid[w] : 0;
		uint64		null_only = (nulls[w] & ~decided[w]) | xnull;

		if (null_only)
		{
			if (valid == NULL)
				valid = vexec_bitmap_alloc(ev->work, n, true);
			valid[w] &= ~null_only;
		}
		truth[w] = e->useOr ? decided[w] & ~xnull : ~decided[w] & ~null_only;
	}
	return bool_register(ev, truth, valid);
}

/*
 * Evaluate a compiled expression over the active rows (NULL: every row of
 * the batch).  Its column is valid at the active rows not in redo.
 */
static VexecVec *eval_step(VexecEval *ev, VexecExpr *e, const uint64 *active);

/*
 * X10 (§3.18): a shared subtree's result, kept for the batch: again where
 * it is asked over the rows it was computed over, else computed again.
 */
static VexecVec *
eval_shared(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *v;

	if (e->memo != NULL && e->memo_work == ev->work &&
		e->memo_generation == ev->work->generation &&
		(e->memo_active == active ||
		 (active != NULL && e->memo_active != NULL &&
		  memcmp(e->memo_active, active, sizeof(uint64) * VEXEC_WORDS(ev->nrows)) == 0)))
		return e->memo;
	v = eval_step(ev, e, active);
	e->memo = v;
	e->memo_work = ev->work;
	e->memo_generation = ev->work->generation;
	e->memo_active = active == NULL ? NULL : vexec_bits_copy(ev->work, active, ev->nrows);
	return v;
}

VexecVec *
vexec_eval(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	if (e->shared && !ev->over_dict)
		return eval_shared(ev, e, active);
	return eval_step(ev, e, active);
}

static VexecVec *
eval_step(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	check_stack_depth();

	/* VC5: over a dictionary's values, where the subtree reads its column alone */
	if (e->dict_pure && e->dict_col >= 0 && e->kind != VE_VAR && e->kind != VE_CONST &&
		e->kind != VE_RELABEL && ev->in != NULL &&
		ev->in->cols[e->dict_col].encoding == VEXEC_DICT)
	{
		VexecVec   *v = eval_dict(ev, e, active);

		if (v != NULL)
			return v;
	}

	switch (e->kind)
	{
		case VE_VAR:
			return &ev->in->cols[e->col];
		case VE_CONST:
			return e->constvec;
		case VE_PARAM:
			return eval_param(ev, e, active);
		case VE_RELABEL:
			{
				VexecVec   *a = vexec_eval(ev, e->args[0], active);
				VexecVec   *v = vexec_batch_alloc(ev->work, sizeof(VexecVec));

				*v = *a;
				v->type = e->type;
				return v;
			}
		case VE_AND:
		case VE_OR:
			return eval_and_or(ev, e, active);
		case VE_NOT:
			return eval_not(ev, e, active);
		case VE_NULLTEST:
			return eval_nulltest(ev, e, active);
		case VE_BOOLTEST:
			return eval_booltest(ev, e, active);
		case VE_CALL:
			return eval_call(ev, e, active);
		case VE_VECTOR_UDF:
			return eval_vector_udf(ev, e, active);
		case VE_BATCH_UDF:
			return eval_batch_udf(ev, e, active);
		case VE_DISTINCT:
			return eval_distinct(ev, e, active);
		case VE_SAOP:
			return eval_saop(ev, e, active);
		case VE_CASE:
			return eval_case(ev, e, active);
		case VE_CASETEST:
			if (ev->case_value == NULL)
				elog(ERROR, "vexec: a CASE's argument read outside its conditions");
			return ev->case_value;
		case VE_COALESCE:
			return eval_coalesce(ev, e, active);
		case VE_NULLIF:
			return eval_nullif(ev, e, active);
		case VE_FALLBACK:
			return eval_fallback(ev, e, active);
	}
	elog(ERROR, "vexec: unknown step %d", e->kind);
	return NULL;				/* keep the compiler quiet */
}

/*
 * A qual over the active rows: the rows where it is true, less those sent
 * to redo.  NULL and false both reject, as ExecQual's do.
 */
uint64 *
vexec_eval_qual(VexecEval *ev, VexecExpr *e, const uint64 *active)
{
	VexecVec   *v;
	uint64	   *t;
	uint64	   *va;
	uint64	   *pass;
	int			w;

	/* no row reaches the qual: nothing of it is evaluated */
	pass = live_rows(ev, active);
	if (!vexec_bits_any(pass, ev->nrows))
		return pass;
	v = vexec_eval(ev, e, active);
	bool_bits(ev, v, &t, &va);
	for (w = 0; w < VEXEC_WORDS(ev->nrows); w++)
		pass[w] &= t[w] & (va ? va[w] : ~UINT64CONST(0)) & ~ev->redo[w];
	return pass;
}
