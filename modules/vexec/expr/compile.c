/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * compile.c
 *	  A vector node's expressions into vector programs, when the node begins
 *	  (pg_vector_executor.md §3.7; expr.h says what eager and lazy are).
 *
 * An expression compiles into a tree of steps:
 *
 *	- a call with a kernel, whose arguments compile in turn: the kernel never
 *	  raises, and defers a row PostgreSQL's function would raise on to
 *	  PostgreSQL's evaluator (expr.h);
 *	- a call of another extension's function that a kernel pack declares
 *	  (vexec_kernels.h, packs.c): the function itself, through fmgr, a
 *	  batch's rows at a time, where its declaration says it cannot raise,
 *	  and the other rows deferred to PostgreSQL's evaluator (eval.c's
 *	  call_rows());
 *	- boolean logic, NULL and boolean tests, a relabelling, a column of the
 *	  node's input, a constant, a parameter;
 *	- the fallback, for a subtree whose root has none of these forms:
 *	  PostgreSQL's evaluator, a row at a time, over the node's input row.
 *
 * A step runs ahead of PostgreSQL's order -- for every row of a batch the
 * qual or target reaches, before the node's consumer asks for any -- so a
 * fallback subtree must be pure: it can neither raise an error that depends
 * on its rows nor have a side effect.  Every function in it is not volatile
 * and is leakproof, which by PostgreSQL's definition reveals nothing of its
 * arguments through errors (CREATE FUNCTION's LEAKPROOF), or is declared
 * never to raise by a kernel pack, or an integer remainder with a known
 * nonzero divisor (see safe_remainder); and it holds nothing PostgreSQL's
 * evaluator may raise on of its own accord: a SubPlan, a coercion through
 * I/O, a domain's check, an array built of arrays.  Its calls with kernels
 * count for nothing there, since the fallback runs them through
 * PostgreSQL's evaluator, and so do a pack's checks and prefilters.
 *
 * A qual or target that does not compile is lazy: PostgreSQL's evaluator
 * runs it a row at a time, in row order, for the rows the node's consumer
 * asks for, so its errors, call counts and order stay PostgreSQL's.
 *
 * A PARAM_EXEC compiles: an InitPlan it would run is run only where
 * PostgreSQL would run it (eval.c).
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/sysattr.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "executor/executor.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "utils/array.h"
#include "utils/date.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/pg_locale.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/uuid.h"

#include "vexec.h"
#include "batch/batch.h"
#include "expr/expr.h"
#include "expr/inset.h"
#include "expr/kernel.h"
#include "exec/vector_udf.h"

/*
 * Whether a function may be called ahead of PostgreSQL's order through
 * PostgreSQL's evaluator: not volatile, and leakproof -- or declared never
 * to raise by a kernel pack (packs.c), which holds for vexec's own
 * evaluation alone, where LEAKPROOF would hold for the planner's too.
 */
static bool
func_pure(Oid funcid)
{
	return func_volatile(funcid) != PROVOLATILE_VOLATILE &&
		(get_func_leakproof(funcid) || vexec_declared_never_raises(funcid));
}

/* The argument types of a call, for binding. */
static int
arg_types(List *args, Oid *types)
{
	ListCell   *lc;
	int			n = 0;

	foreach(lc, args)
	{
		if (n < VEXEC_KERNEL_MAXARGS)
			types[n] = exprType(lfirst(lc));
		n++;
	}
	return n;
}

/*
 * The kernel a call can use, or NULL: one is bound to the function for
 * these inputs, and takes the call -- its constant arguments, its
 * collation.  An IN list needs its array a constant.  What the kernel
 * keeps of the call goes into *extra.
 */
static const VexecKernelEntry *
usable_kernel(Expr *expr, Oid funcid, List *args, Oid inputcollid, void **extra)
{
	Oid			types[VEXEC_KERNEL_MAXARGS];
	int			n = arg_types(args, types);
	const VexecKernelEntry *ke;
	VexecExpr	probe;

	if (n > VEXEC_KERNEL_MAXARGS)
		return NULL;
	if (IsA(expr, ScalarArrayOpExpr) && n == 2 && !IsA(lsecond(args), Const))
	{
		/* PQ21 (§3.40): x = ANY of an array that is no constant, a list column's: a kernel of its own */
		if (!((ScalarArrayOpExpr *) expr)->useOr)
			return NULL;
		ke = vexec_any_list_kernel(funcid, types[0], types[1], inputcollid);
		if (ke != NULL && extra)
			*extra = (void *) ke->info;
		return ke;
	}
	if (IsA(expr, ScalarArrayOpExpr))
	{
		/* the comparison of x with each element of a constant array */
		if (n != 2 || !IsA(lsecond(args), Const))
			return NULL;
		types[1] = get_element_type(types[1]);
		if (!OidIsValid(types[1]))
			return NULL;
	}
	ke = vexec_kernel_find(funcid, n, types, inputcollid);
	/* PQ21: another extension's function a kernel of vexec's own binds, by the kernel packs' rule */
	if (ke == NULL && !IsA(expr, ScalarArrayOpExpr) && !IsA(expr, DistinctExpr))
		ke = vexec_extension_kernel_find(funcid);
	if (ke == NULL)
		return NULL;
	memset(&probe, 0, sizeof(probe));
	probe.kind = IsA(expr, ScalarArrayOpExpr) ? VE_SAOP :
		IsA(expr, DistinctExpr) ? VE_DISTINCT : VE_CALL;
	probe.expr = expr;
	probe.funcid = funcid;
	probe.collation = inputcollid;
	probe.nargs = n;
	if (IsA(expr, ScalarArrayOpExpr))
		probe.useOr = ((ScalarArrayOpExpr *) expr)->useOr;
	probe.extra = (void *) ke->info;
	if (ke->def->bind != NULL && !ke->def->bind(&probe, ke->info))
		return NULL;
	if (extra)
		*extra = probe.extra;
	return ke;
}

/*
 * PostgreSQL's int2mod, int4mod and int8mod only raise for a zero divisor.
 * They return zero directly for -1, even for the most negative dividend.
 * The walker must still check the dividend before allowing read-ahead.
 */
static bool
safe_remainder(OpExpr *op)
{
	Const	   *d;

	if ((op->opfuncid != F_INT2MOD && op->opfuncid != F_INT4MOD &&
		 op->opfuncid != F_INT8MOD) ||
		!IsA(op, OpExpr) || list_length(op->args) != 2 ||
		!IsA(lsecond(op->args), Const))
		return false;
	d = (Const *) lsecond(op->args);
	if (d->constisnull || func_volatile(op->opfuncid) != PROVOLATILE_IMMUTABLE ||
		!vexec_kernel_permitted(op->opfuncid))
		return false;
	switch (op->opfuncid)
	{
		case F_INT2MOD:
			return d->consttype == INT2OID && DatumGetInt16(d->constvalue) != 0;
		case F_INT4MOD:
			return d->consttype == INT4OID && DatumGetInt32(d->constvalue) != 0;
		case F_INT8MOD:
			return d->consttype == INT8OID && DatumGetInt64(d->constvalue) != 0;
		default:
			return false;
	}
}

/*
 * Why a subtree cannot run ahead through PostgreSQL's evaluator.  A target
 * list's entry computes nothing itself (pg_vector_executor.md §3.22's T1):
 * without it, a plan's every target list read as one that may raise.
 */
static bool
impurity_walker(Node *node, const char **why)
{
	if (node == NULL)
		return false;

	switch (nodeTag(node))
	{
		case T_TargetEntry:
		case T_Var:
		case T_Const:
		case T_RelabelType:
		case T_CollateExpr:
		case T_BoolExpr:
		case T_BooleanTest:
		case T_NullTest:
		case T_CaseExpr:
		case T_CaseWhen:
		case T_CaseTestExpr:
		case T_CoalesceExpr:
		case T_RowExpr:
		case T_FieldSelect:
		case T_SQLValueFunction:
		case T_List:
			break;
		case T_Param:
			{
				Param	   *p = (Param *) node;

				if (p->paramkind != PARAM_EXTERN && p->paramkind != PARAM_EXEC)
				{
					*why = "a sublink's parameter";
					return true;
				}
				break;
			}
		case T_FuncExpr:
			{
				FuncExpr   *f = (FuncExpr *) node;

				if (f->funcretset)
				{
					*why = "a set-returning function";
					return true;
				}
				if (!func_pure(f->funcid))
				{
					*why = psprintf("%s(), which may raise", get_func_name(f->funcid));
					return true;
				}
				break;
			}
		case T_OpExpr:
		case T_DistinctExpr:
		case T_NullIfExpr:
			{
				OpExpr	   *op = (OpExpr *) node;

				set_opfuncid(op);
				if (op->opretset)
				{
					*why = "a set-returning operator";
					return true;
				}
				if (!func_pure(op->opfuncid) && !safe_remainder(op))
				{
					*why = psprintf("%s(), which may raise", get_func_name(op->opfuncid));
					return true;
				}
				break;
			}
		case T_ScalarArrayOpExpr:
			{
				ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) node;

				set_sa_opfuncid(saop);
				if (!func_pure(saop->opfuncid) ||
					(OidIsValid(saop->hashfuncid) && !func_pure(saop->hashfuncid)))
				{
					*why = psprintf("%s(), which may raise", get_func_name(saop->opfuncid));
					return true;
				}
				break;
			}
		case T_SubPlan:
		case T_AlternativeSubPlan:
			*why = "a SubPlan, run a row at a time";
			return true;
		default:
			*why = "an expression PostgreSQL's evaluator may raise on";
			return true;
	}
	return expression_tree_walker(node, impurity_walker, why);
}

/*
 * Why an expression cannot run ahead of PostgreSQL's order through
 * PostgreSQL's evaluator, or NULL when it can.
 */
const char *
vexec_expr_impurity(Node *expr, bool kernels)
{
	const char *why = NULL;

	(void) kernels;
	(void) impurity_walker(expr, &why);
	return why;
}

/*
 * The collation class a kernel is bound by (§3.7): C, other deterministic,
 * nondeterministic.  C_COLLATION_OID stands for every collation that
 * compares bytes, DEFAULT_COLLATION_OID for the other deterministic ones,
 * InvalidOid for nondeterministic ones and for none.
 */
Oid
vexec_collation_class(Oid collation)
{
	pg_locale_t locale;

	if (!OidIsValid(collation))
		return InvalidOid;
	locale = pg_newlocale_from_collation(collation);
	if (!locale->deterministic)
		return InvalidOid;
	return locale->collate_is_c ? C_COLLATION_OID : DEFAULT_COLLATION_OID;
}

static VexecExpr *
new_expr(VexecCompileContext *cc, VexecExprKind kind, Expr *expr, int nargs)
{
	VexecExpr  *e = MemoryContextAllocZero(cc->mcxt, sizeof(VexecExpr));
	MemoryContext old = MemoryContextSwitchTo(cc->mcxt);

	e->kind = kind;
	e->expr = expr;
	if (!cc->estimate)
		e->type = vexec_type_make(exprType((Node *) expr), exprTypmod((Node *) expr),
								  exprCollation((Node *) expr));
	e->nargs = nargs;
	if (nargs > 0)
		e->args = palloc0(sizeof(VexecExpr *) * nargs);
	e->col = -1;
	e->paramid = -1;
	e->dict_col = -1;
	MemoryContextSwitchTo(old);
	return e;
}

/* A constant as a one-value batch column, in mcxt. */
static VexecVec *
const_vec_in(MemoryContext mcxt, Const *c, VexecType *type)
{
	VexecBatch *b = vexec_batch_create(mcxt, 1, &type);
	Datum		value = c->constvalue;
	bool		isnull = c->constisnull;
	VexecVec   *v;

	vexec_batch_begin_rows(b);
	vexec_batch_add_values(b, &value, &isnull);
	v = MemoryContextAlloc(mcxt, sizeof(VexecVec));
	*v = b->cols[0];
	v->encoding = VEXEC_CONST;
	v->nvalues = 1;
	return v;
}

/* A constant as a one-value batch column, in the node's memory. */
static VexecVec *
const_vec(VexecCompileContext *cc, Const *c, VexecType *type)
{
	return const_vec_in(cc->mcxt, c, type);
}

/* A Var of the node's input, or NULL when the input has no column for it. */
static VexecExpr *
compile_var(VexecCompileContext *cc, Var *var)
{
	int			idx;
	VexecExpr  *e;

	if (cc->estimate)
	{
		if (var->varlevelsup != 0)
			return NULL;
		e = new_expr(cc, VE_VAR, (Expr *) var, 0);
		e->col = var->varattno;
		return e;
	}
	if (var->varno != cc->input_varno || var->varlevelsup != 0)
		return NULL;
	idx = var->varattno + cc->attno_base;
	if (idx < 0 || var->varattno > cc->attno_max || cc->attno_col[idx] < 0)
		return NULL;
	e = new_expr(cc, VE_VAR, (Expr *) var, 0);
	e->col = cc->attno_col[idx];
	return e;
}

/*
 * The equalities, and their negations, whose IN lists of many elements are
 * looked up in a set (inset.h), and how a value is read as a key: each a
 * function a kernel is bound to (k_compare.c, k_text.c, k_numeric.c), so
 * that its VE_SAOP is compiled at all.  x = ANY of an equality is true where
 * the set has x; x <> ALL of its negation is false there, as
 * ExecEvalHashedScalarArrayOp() answers NOT IN (execExprInterp.c:4421-4428).
 * The pairs of integer widths and of float widths compare their values
 * widened, so their keys are too: PostgreSQL hashes none of them, since the
 * two sides' hash functions differ (clauses.c's condition 3), and prices
 * them as a linear search, above what the set costs.
 */
static const struct
{
	Oid			funcid;
	bool		eq;				/* =, else <> */
	uint8		key;			/* VexecSaopKey */
}			saop_keys[] =
{
	{F_INT2EQ, true, VEXEC_SAOP_INT}, {F_INT2NE, false, VEXEC_SAOP_INT},
	{F_INT4EQ, true, VEXEC_SAOP_INT}, {F_INT4NE, false, VEXEC_SAOP_INT},
	{F_INT8EQ, true, VEXEC_SAOP_INT}, {F_INT8NE, false, VEXEC_SAOP_INT},
	{F_INT24EQ, true, VEXEC_SAOP_INT}, {F_INT24NE, false, VEXEC_SAOP_INT},
	{F_INT42EQ, true, VEXEC_SAOP_INT}, {F_INT42NE, false, VEXEC_SAOP_INT},
	{F_INT28EQ, true, VEXEC_SAOP_INT}, {F_INT28NE, false, VEXEC_SAOP_INT},
	{F_INT82EQ, true, VEXEC_SAOP_INT}, {F_INT82NE, false, VEXEC_SAOP_INT},
	{F_INT48EQ, true, VEXEC_SAOP_INT}, {F_INT48NE, false, VEXEC_SAOP_INT},
	{F_INT84EQ, true, VEXEC_SAOP_INT}, {F_INT84NE, false, VEXEC_SAOP_INT},
	{F_OIDEQ, true, VEXEC_SAOP_OID}, {F_OIDNE, false, VEXEC_SAOP_OID},
	{F_CHAREQ, true, VEXEC_SAOP_CHAR}, {F_CHARNE, false, VEXEC_SAOP_CHAR},
	{F_BOOLEQ, true, VEXEC_SAOP_BOOL}, {F_BOOLNE, false, VEXEC_SAOP_BOOL},
	{F_FLOAT4EQ, true, VEXEC_SAOP_FLOAT}, {F_FLOAT4NE, false, VEXEC_SAOP_FLOAT},
	{F_FLOAT8EQ, true, VEXEC_SAOP_FLOAT}, {F_FLOAT8NE, false, VEXEC_SAOP_FLOAT},
	{F_FLOAT48EQ, true, VEXEC_SAOP_FLOAT}, {F_FLOAT48NE, false, VEXEC_SAOP_FLOAT},
	{F_FLOAT84EQ, true, VEXEC_SAOP_FLOAT}, {F_FLOAT84NE, false, VEXEC_SAOP_FLOAT},
	{F_DATE_EQ, true, VEXEC_SAOP_DATE}, {F_DATE_NE, false, VEXEC_SAOP_DATE},
	{F_TIMESTAMP_EQ, true, VEXEC_SAOP_TIMESTAMP}, {F_TIMESTAMP_NE, false, VEXEC_SAOP_TIMESTAMP},
	{F_TIMESTAMPTZ_EQ, true, VEXEC_SAOP_TIMESTAMP}, {F_TIMESTAMPTZ_NE, false, VEXEC_SAOP_TIMESTAMP},
	{F_UUID_EQ, true, VEXEC_SAOP_UUID}, {F_UUID_NE, false, VEXEC_SAOP_UUID},
	{F_TEXTEQ, true, VEXEC_SAOP_TEXT}, {F_TEXTNE, false, VEXEC_SAOP_TEXT},
	{F_BPCHAREQ, true, VEXEC_SAOP_BPCHAR}, {F_BPCHARNE, false, VEXEC_SAOP_BPCHAR},
	{F_NUMERIC_EQ, true, VEXEC_SAOP_NUMERIC}, {F_NUMERIC_NE, false, VEXEC_SAOP_NUMERIC},
};

/*
 * How x op ANY / ALL of a constant array of nelems elements is decided: by
 * a set's lookup, its key's kind (VexecSaopKey), where the elements are as
 * many as PostgreSQL hashes (inset.h) and the call is x = ANY of an
 * equality above, or x <> ALL of its negation, text's under a
 * deterministic collation, which compares bytes; else VEXEC_SAOP_LINEAR.
 * The planner asks it too (plan/oracle.c), and the node's compilation
 * answers it again when the node begins.
 */
int
vexec_saop_key(Oid opfuncid, bool useOr, Oid collation, int nelems)
{
	int			i;

	if (nelems < VEXEC_INSET_MIN)
		return VEXEC_SAOP_LINEAR;
	for (i = 0; i < lengthof(saop_keys); i++)
	{
		if (saop_keys[i].funcid != opfuncid)
			continue;
		if (saop_keys[i].eq != useOr)
			return VEXEC_SAOP_LINEAR;
		if ((saop_keys[i].key == VEXEC_SAOP_TEXT || saop_keys[i].key == VEXEC_SAOP_BPCHAR) &&
			vexec_collation_class(collation) == InvalidOid)
			return VEXEC_SAOP_LINEAR;
		return saop_keys[i].key;
	}
	return VEXEC_SAOP_LINEAR;
}

/* vexec_saop_key() of an expression: LINEAR unless its array is a constant */
int
vexec_saop_key_of(ScalarArrayOpExpr *saop)
{
	Const	   *c;
	ArrayType  *arr;

	if (list_length(saop->args) != 2 || !IsA(lsecond(saop->args), Const))
		return VEXEC_SAOP_LINEAR;
	c = lsecond_node(Const, saop->args);
	if (c->constisnull)
		return VEXEC_SAOP_LINEAR;
	set_sa_opfuncid(saop);
	arr = DatumGetArrayTypeP(c->constvalue);
	return vexec_saop_key(saop->opfuncid, saop->useOr, saop->inputcollid,
						  ArrayGetNItems(ARR_NDIM(arr), ARR_DIMS(arr)));
}

/*
 * The elements but NULLs as a set of the key's kind, in the current memory
 * context, the node's; NULL where they are ints too few for a set that is
 * no bitmap (inset.h's VEXEC_INSET_MIN_HASHED_INTS), which a kernel's
 * comparisons answer sooner -- the planner prices either as about one
 * lookup.  An element is read by its key and its length, not its type's
 * OID: a constant folded from a binary-compatible relabelling, an array of
 * regclass taken as oid's, keeps its own element type.
 */
static VexecSaopHash *
saop_set(int key, const Datum *values, const bool *nulls, int nelems, int16 elmlen)
{
	VexecSaopHash *h = palloc0(sizeof(VexecSaopHash));
	VexecInSetKind kind;
	int64	   *ints = NULL;
	int			nints = 0;
	int			i;

	kind = key == VEXEC_SAOP_UUID || key == VEXEC_SAOP_TEXT || key == VEXEC_SAOP_BPCHAR ?
		VEXEC_INSET_BYTES : key == VEXEC_SAOP_NUMERIC ? VEXEC_INSET_HASHED : VEXEC_INSET_INTS;
	h->key = key;
	if (kind == VEXEC_INSET_INTS)
		ints = palloc_array(int64, nelems);
	else
		h->set = vexec_inset_create(CurrentMemoryContext, kind, nelems);
	for (i = 0; i < nelems; i++)
	{
		Datum		d = values[i];

		if (nulls[i])
		{
			h->has_null = true;
			continue;
		}
		switch (key)
		{
			case VEXEC_SAOP_INT:
				ints[nints++] = elmlen == 2 ? (int64) DatumGetInt16(d) :
									elmlen == 4 ? (int64) DatumGetInt32(d) : DatumGetInt64(d);
				break;
			case VEXEC_SAOP_OID:
				ints[nints++] = (int64) DatumGetObjectId(d);
				break;
			case VEXEC_SAOP_CHAR:
				ints[nints++] = (int64) (uint8) DatumGetChar(d);
				break;
			case VEXEC_SAOP_BOOL:
				ints[nints++] = DatumGetBool(d) ? 1 : 0;
				break;
			case VEXEC_SAOP_FLOAT:
				ints[nints++] = vexec_inset_float_key(elmlen == 4 ? (float8) DatumGetFloat4(d) :
														  DatumGetFloat8(d));
				break;
			case VEXEC_SAOP_DATE:
				ints[nints++] = (int64) DatumGetDateADT(d);
				break;
			case VEXEC_SAOP_TIMESTAMP:
				ints[nints++] = (int64) DatumGetTimestamp(d);
				break;
			case VEXEC_SAOP_UUID:
				vexec_inset_add_bytes(h->set, (const char *) DatumGetUUIDP(d)->data, UUID_LEN);
				break;
			case VEXEC_SAOP_TEXT:
			case VEXEC_SAOP_BPCHAR:
				{
					varlena    *v = (varlena *) PG_DETOAST_DATUM_PACKED(d);
					const char *p = VARDATA_ANY(v);
					int			len = VARSIZE_ANY_EXHDR(v);

					if (key == VEXEC_SAOP_BPCHAR)
						len = vexec_inset_bpchar_len(p, len);
					vexec_inset_add_bytes(h->set, p, len);
					break;
				}
			case VEXEC_SAOP_NUMERIC:
				{
					Datum		copy = PointerGetDatum(PG_DETOAST_DATUM_COPY(d));

					vexec_inset_add_hashed(h->set,
										   DatumGetUInt32(DirectFunctionCall1(hash_numeric, copy)),
										   copy);
					break;
				}
		}
	}
	if (ints != NULL)
	{
		h->set = vexec_inset_build_ints(CurrentMemoryContext, ints, nints, nelems >= VEXEC_INSET_MIN_HASHED_INTS);
		pfree(ints);
		if (h->set == NULL)
		{
			pfree(h);
			return NULL;
		}
	}
	return h;
}

/* The elements as constant registers, in the current memory context. */
static void
saop_make_elems(VexecSaop *s, const Datum *values, const bool *nulls, Oid elemtype,
				int16 elmlen, bool elmbyval)
{
	MemoryContext mcxt = CurrentMemoryContext;
	int			i;

	s->elems = palloc0(sizeof(VexecVec *) * Max(s->nelems, 1));
	for (i = 0; i < s->nelems; i++)
	{
		Const	   *c;

		if (nulls[i])
			continue;
		c = makeConst(elemtype, -1, s->arr->constcollid, elmlen, values[i], false, elmbyval);
		s->elems[i] = const_vec_in(mcxt, c, s->elem_type);
	}
}

/*
 * An IN list's array: its elements as a set where vexec_saop_key() says
 * so and saop_set() makes one, else as constant registers, one per element.
 */
static VexecSaop *
compile_saop_array(VexecCompileContext *cc, Const *arr, Oid funcid, bool useOr, Oid collation)
{
	VexecSaop  *s = MemoryContextAllocZero(cc->mcxt, sizeof(VexecSaop));
	MemoryContext old = MemoryContextSwitchTo(cc->mcxt);

	s->arr = arr;
	if (arr->constisnull)
		s->array_null = true;
	else
	{
		ArrayType  *a = DatumGetArrayTypeP(arr->constvalue);
		Oid			elemtype = ARR_ELEMTYPE(a);
		int16		elmlen;
		bool		elmbyval;
		char		elmalign;
		Datum	   *values;
		bool	   *nulls;
		int			key;

		s->elem_type = vexec_type_make(elemtype, exprTypmod((Node *) arr), arr->constcollid);
		get_typlenbyvalalign(elemtype, &elmlen, &elmbyval, &elmalign);
		deconstruct_array(a, elemtype, elmlen, elmbyval, elmalign, &values, &nulls, &s->nelems);
		key = vexec_saop_key(funcid, useOr, collation, s->nelems);
		if (key != VEXEC_SAOP_LINEAR)
			s->hash = saop_set(key, values, nulls, s->nelems, elmlen);
		if (s->hash == NULL)
			saop_make_elems(s, values, nulls, elemtype, elmlen, elmbyval);
	}
	MemoryContextSwitchTo(old);
	return s;
}

/*
 * A set's elements as constant registers, made in mcxt the first time a
 * batch comes that the set cannot read (eval.c's eval_saop()).
 */
void
vexec_saop_elems(MemoryContext mcxt, VexecSaop *s)
{
	MemoryContext old;
	ArrayType  *a;
	Oid			elemtype;
	int16		elmlen;
	bool		elmbyval;
	char		elmalign;
	Datum	   *values;
	bool	   *nulls;
	int			n;

	if (s->elems != NULL || s->array_null)
		return;
	old = MemoryContextSwitchTo(mcxt);
	a = DatumGetArrayTypeP(s->arr->constvalue);
	elemtype = ARR_ELEMTYPE(a);
	get_typlenbyvalalign(elemtype, &elmlen, &elmbyval, &elmalign);
	deconstruct_array(a, elemtype, elmlen, elmbyval, elmalign, &values, &nulls, &n);
	Assert(n == s->nelems);
	saop_make_elems(s, values, nulls, elemtype, elmlen, elmbyval);
	MemoryContextSwitchTo(old);
}

/*
 * A call with a kernel, or a plain call bound to a kernel pack's
 * declaration, its arguments compiled; NULL when it has neither or an
 * argument does not compile.
 */
static VexecExpr *
compile_call(VexecCompileContext *cc, Expr *expr, VexecExprKind kind, Oid funcid,
			 List *args, Oid inputcollid)
{
	void	   *extra = NULL;
	const VexecKernelEntry *ke = usable_kernel(expr, funcid, args, inputcollid, &extra);
	VexecDeclared declared = {NULL, NULL};
	VexecExpr  *e;
	ListCell   *lc;
	int			i = 0;

	bool		any_list = IsA(expr, ScalarArrayOpExpr) && ke != NULL && !IsA(lsecond(args), Const);

	if (ke == NULL &&
		(kind != VE_CALL || list_length(args) > VEXEC_KERNEL_MAXARGS ||
		 !vexec_declared_find(funcid, &declared)))
		return NULL;
	/* PQ21: x = ANY of an array column, a call of its kernel over (x, array), its NULLs ANY's own */
	if (any_list)
		kind = VE_CALL;
	e = new_expr(cc, kind, expr, list_length(args));
	e->kernel = ke != NULL ? ke->def : &vexec_declared_kernel;
	e->pack = declared.pack;
	e->decl = declared.decl;
	e->funcid = funcid;
	e->collation = inputcollid;
	e->strict = any_list ? false : func_strict(funcid);
	if (e->decl && e->strict)
	{
		const VexecDecodedOps *ops = vexec_pack_decoded(e->pack, e->decl);

		if (ops && ops->supports(e->decl))
			e->decoded = ops;
	}
	if (e->decoded && e->nargs == 1 && e->pack->minor >= 15 &&
		VEXEC_KERNEL_PACK_HAS(e->pack, decoded_fields) && e->pack->decoded_fields)
	{
		e->decoded_fields = e->pack->decoded_fields;
		e->decoded_required = e->decoded_fields->fields(e->decl);
	}
	if (e->decoded && e->pack->minor >= 12 && VEXEC_KERNEL_PACK_HAS(e->pack, decoded_batch))
	{
		const VexecDecodedBatchOps *ops = e->pack->decoded_batch;

		if (ops && (e->decoded == e->pack->decoded || ops->supports(e->decl)))
			e->decoded_batch = ops;
	}
	e->extra = extra;
	if (IsA(expr, ScalarArrayOpExpr) && !any_list)
	{
		e->useOr = ((ScalarArrayOpExpr *) expr)->useOr;
		if (!cc->estimate)
			e->saop = compile_saop_array(cc, lsecond_node(Const, args), funcid, e->useOr,
									 inputcollid);
	}
	foreach(lc, args)
	{
		e->args[i] = vexec_compile_expr(cc, lfirst(lc));
		if (e->args[i] == NULL)
			return NULL;
		i++;
	}
	if (cc->estimate)
		return e;
	{
		MemoryContext old = MemoryContextSwitchTo(cc->mcxt);

		e->finfo = palloc0(sizeof(FmgrInfo));
		fmgr_info(funcid, e->finfo);
		fmgr_info_set_expr((Node *) expr, e->finfo);
		if (e->decl && e->decl->kind == VEXEC_DECL_PREFILTER && e->strict &&
			e->nargs == 2 && e->type->typid == BOOLOID && e->pack->minor >= 2 &&
			VEXEC_KERNEL_PACK_HAS(e->pack, prepare_predicate) && e->pack->prepare_predicate)
		{
			for (i = 0; i < 2; i++)
			{
				if (e->args[i]->kind == VE_CONST)
				{
					Const	   *c = (Const *) e->args[i]->expr;

					if (!c->constisnull)
						e->prepared_predicate = e->pack->prepare_predicate(
							e->decl, i, c->constvalue, &e->extra);
					e->predicate_input = 1 - i;
					break;
				}
			}
		}
		if (e->decl != NULL)
			cc->declared = lappend(cc->declared, e);
		MemoryContextSwitchTo(old);
	}
	if (e->decl == NULL)
		cc->nkernels++;
	if (e->saop != NULL && e->saop->hash != NULL)
		cc->nhashed++;
	return e;
}

/*
 * The fallback for a subtree with no vector form at its root: PostgreSQL's
 * evaluator, a row at a time, ahead of PostgreSQL's order, so only for a
 * pure one.
 */
static VexecExpr *
compile_fallback(VexecCompileContext *cc, Expr *expr)
{
	const char *why = vexec_expr_impurity((Node *) expr, false);
	VexecExpr  *e;
	MemoryContext old;

	if (why != NULL)
	{
		if (cc->why == NULL)
			cc->why = why;
		return NULL;
	}
	e = new_expr(cc, VE_FALLBACK, expr, 0);
	old = MemoryContextSwitchTo(cc->mcxt);
	if (!cc->estimate)
		e->state = ExecInitExpr(expr, cc->parent);
	MemoryContextSwitchTo(old);
	cc->nfallbacks++;
	return e;
}

/* Whether a subtree reads a CASE's argument: a CaseTestExpr in it. */
static bool
casetest_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, CaseTestExpr))
		return true;
	return expression_tree_walker(node, casetest_walker, context);
}

/*
 * Whether a compiled condition has a fallback step that reads its CASE's
 * argument: PostgreSQL's evaluator, given the step alone, would not find
 * the argument where the CASE it is not part of sets it.
 */
static bool
fallback_reads_case(const VexecExpr *e)
{
	if (e->kind == VE_FALLBACK)
		return casetest_walker((Node *) e->expr, NULL);
	for (int i = 0; i < e->nargs; i++)
		if (fallback_reads_case(e->args[i]))
			return true;
	return false;
}

/*
 * CASE (pg_vector_executor.md §3.22's T5): args[0] its argument where it has
 * one (case_arg), then each WHEN's condition and result, then its ELSE, a
 * NULL constant of its type where it has none.  A simple CASE's conditions
 * read its argument through CaseTestExpr (VE_CASETEST); a searched CASE's
 * read none, as execExpr.c's innermost_caseval gives them none.  Where a
 * condition has no vector form and its fallback reads the argument, the
 * CASE has no vector form either: PostgreSQL's evaluator takes it whole,
 * and sets the argument for its conditions itself.
 */
static VexecExpr *
compile_case(VexecCompileContext *cc, CaseExpr *c)
{
	VexecExpr  *e;
	Expr	   *defresult = c->defresult;
	int			first = c->arg != NULL ? 1 : 0;
	int			depth = cc->case_depth;
	int			i = first;
	ListCell   *lc;

	e = new_expr(cc, VE_CASE, (Expr *) c, first + 2 * list_length(c->args) + 1);
	e->case_arg = c->arg != NULL;
	if (c->arg != NULL && (e->args[0] = vexec_compile_expr(cc, c->arg)) == NULL)
		return NULL;
	foreach(lc, c->args)
	{
		CaseWhen   *w = lfirst_node(CaseWhen, lc);

		cc->case_depth = c->arg != NULL ? depth + 1 : 0;
		e->args[i] = vexec_compile_expr(cc, w->expr);
		cc->case_depth = depth;
		if (e->args[i] == NULL || (c->arg != NULL && fallback_reads_case(e->args[i])))
			return NULL;
		if ((e->args[i + 1] = vexec_compile_expr(cc, w->result)) == NULL)
			return NULL;
		i += 2;
	}
	if (defresult == NULL)
		defresult = (Expr *) makeNullConst(c->casetype, exprTypmod((Node *) c), c->casecollid);
	if ((e->args[i] = vexec_compile_expr(cc, defresult)) == NULL)
		return NULL;
	cc->nkernels++;
	return e;
}

/*
 * NULLIF (§3.22's T5): its first argument, and the equality of the two as
 * an operator's call, which a kernel computes where one is bound.  A strict
 * equality's alone: PostgreSQL calls it on two non-NULL arguments only.
 */
static VexecExpr *
compile_nullif(VexecCompileContext *cc, NullIfExpr *n)
{
	OpExpr	   *eq = makeNode(OpExpr);
	VexecExpr  *e;

	set_opfuncid((OpExpr *) n);
	if (list_length(n->args) != 2 || !func_strict(n->opfuncid))
		return NULL;
	eq->opno = n->opno;
	eq->opfuncid = n->opfuncid;
	eq->opresulttype = BOOLOID;
	eq->opretset = false;
	eq->opcollid = InvalidOid;
	eq->inputcollid = n->inputcollid;
	eq->args = n->args;
	eq->location = n->location;
	e = new_expr(cc, VE_NULLIF, (Expr *) n, 2);
	if ((e->args[0] = vexec_compile_expr(cc, linitial(n->args))) == NULL ||
		(e->args[1] = vexec_compile_expr(cc, (Expr *) eq)) == NULL)
		return NULL;
	cc->nkernels++;
	return e;
}

static VexecExpr *
compile_integer_like(VexecCompileContext *cc, Expr *expr)
{
	Expr *arg;
	void *extra;
	const VexecKernelDef *kernel = vexec_integer_like(expr, &arg, &extra);
	VexecExpr *e;

	if (!kernel)
		return NULL;
	e = new_expr(cc, VE_CALL, expr, 1);
	e->kernel = kernel;
	e->funcid = ((OpExpr *) expr)->opfuncid;
	e->collation = ((OpExpr *) expr)->inputcollid;
	e->strict = e->fused = true;
	e->extra = extra;
	e->args[0] = vexec_compile_expr(cc, arg);
	if (!e->args[0])
		return NULL;
	cc->nkernels++;
	return e;
}

/* Reversal preserves the number of characters. Keep the original SQL
 * expression for ExecInitExpr's permission checks and ordered redo, and
 * compile only the input and length kernel. Recheck both builtins at each
 * compilation so hooks and per-function settings remain observable. */
static VexecExpr *
compile_length_reverse(VexecCompileContext *cc, FuncExpr *f)
{
	FuncExpr *reverse;
	VexecExpr *e;

	if ((f->funcid != F_LENGTH_TEXT && f->funcid != F_CHAR_LENGTH_TEXT &&
		 f->funcid != F_CHARACTER_LENGTH_TEXT) || list_length(f->args) != 1 ||
		!IsA(linitial(f->args), FuncExpr))
		return NULL;
	reverse = linitial_node(FuncExpr, f->args);
	if (reverse->funcid != F_REVERSE_TEXT || reverse->funcretset ||
		list_length(reverse->args) != 1 || reverse->funcresulttype != TEXTOID ||
		exprType(linitial(reverse->args)) != TEXTOID ||
		!vexec_kernel_permitted(f->funcid) || !vexec_kernel_permitted(reverse->funcid))
		return NULL;
	e = compile_call(cc, (Expr *) f, VE_CALL, f->funcid, reverse->args, f->inputcollid);
	if (e)
		e->fused = true;
	return e;
}

/* The original expression owns permission checks and row-ordered redo. */
static pg_noinline VexecExpr *
compile_fused_binary_float8(VexecCompileContext *cc, FuncExpr *f)
{
	VexecDeclared declared;
	FuncExpr *inner;
	VexecBinaryFloat8 evaluate;
	VexecExpr *e;

	if (f->funcresulttype != FLOAT8OID ||
		list_length(f->args) != 1 || !IsA(linitial(f->args), FuncExpr))
		return NULL;
	inner = linitial_node(FuncExpr, f->args);
	if (inner->funcretset || list_length(inner->args) != 2 ||
		!vexec_declared_find(f->funcid, &declared) ||
		!VEXEC_KERNEL_PACK_HAS(declared.pack, fuse_binary_float8) ||
		!declared.pack->fuse_binary_float8 ||
		!vexec_kernel_permitted(inner->funcid) ||
		!func_strict(f->funcid) || !func_strict(inner->funcid))
		return NULL;
	evaluate = declared.pack->fuse_binary_float8(f, inner);
	if (!evaluate)
		return NULL;
	e = new_expr(cc, VE_CALL, (Expr *) f, 2);
	e->kernel = &vexec_binary_float8_kernel;
	e->funcid = f->funcid;
	e->strict = e->fused = true;
	if (!cc->estimate)
	{
		VexecBinaryFloat8 *kernel = MemoryContextAlloc(cc->mcxt, sizeof(*kernel));

		*kernel = evaluate;
		e->extra = kernel;
	}
	e->args[0] = vexec_compile_expr(cc, linitial(inner->args));
	e->args[1] = vexec_compile_expr(cc, lsecond(inner->args));
	if (!e->args[0] || !e->args[1])
		return NULL;
	cc->nkernels++;
	return e;
}

/* The marker and the array function remain in the original expression.
 * ExecInitExpr checks their permissions and supplies the scalar redo path. */
static VexecExpr *
compile_batch_udf(VexecCompileContext *cc, FuncExpr *marker)
{
	FuncExpr   *function;
	List	   *inputs;
	ListCell   *lc;
	VexecExpr  *e;
	int			i = 0;

	if (!vexec_batch_arguments(marker, &function, &inputs))
		return NULL;
	e = new_expr(cc, VE_BATCH_UDF, (Expr *) marker, list_length(inputs));
	e->funcid = function->funcid;
	e->collation = function->inputcollid;
	foreach(lc, inputs)
	{
		e->args[i] = vexec_compile_expr(cc, lfirst(lc));
		if (e->args[i++] == NULL)
			return NULL;
	}
	if (!cc->estimate)
	{
		MemoryContext old = MemoryContextSwitchTo(cc->mcxt);
		List	   *columns = NIL;
		FuncExpr   *call;

		/* Even ARRAY[constant] changes length between batches. Supply real
		 * types and collations to fmgr without promising constant values. */
		foreach(lc, function->args)
		{
			Node	   *arg = lfirst(lc);

			columns = lappend(columns, makeVar(INDEX_VAR, list_length(columns) + 1,
											  exprType(arg), exprTypmod(arg), exprCollation(arg), 0));
		}
		call = makeFuncExpr(function->funcid, function->funcresulttype, columns,
							function->funccollid, function->inputcollid, function->funcformat);
		e->finfo = palloc0(sizeof(FmgrInfo));
		fmgr_info(e->funcid, e->finfo);
		fmgr_info_set_expr((Node *) call, e->finfo);
		MemoryContextSwitchTo(old);
	}
	cc->nkernels++;
	return e;
}

/* The original FuncExpr remains the executor's ACL check and ordered redo. */
static VexecExpr *
compile_vector_udf(VexecCompileContext *cc, FuncExpr *f)
{
	const VexecVectorKernels *kernels = vexec_vector_bind(f->funcid,
										vexec_layout_config().format == VEXEC_FORMAT_ARROW, true);
	VexecExpr  *e;
	ListCell   *lc;
	int			i = 0;

	if (!kernels || !kernels->scalar)
		return NULL;
	e = new_expr(cc, VE_VECTOR_UDF, (Expr *) f, list_length(f->args));
	e->vector = kernels;
	e->funcid = f->funcid;
	e->collation = f->inputcollid;
	e->strict = func_strict(f->funcid);
	foreach(lc, f->args)
		if (!(e->args[i++] = vexec_compile_expr(cc, lfirst(lc))))
			return NULL;
	cc->nkernels++;
	return e;
}

/* The vector forms; NULL for an expression that has none. */
static VexecExpr *
compile_vector(VexecCompileContext *cc, Expr *expr)
{
	VexecExpr  *e;

	switch (nodeTag(expr))
	{
		case T_Var:
			return compile_var(cc, (Var *) expr);
		case T_Const:
			e = new_expr(cc, VE_CONST, expr, 0);
			if (!cc->estimate)
				e->constvec = const_vec(cc, (Const *) expr, e->type);
			return e;
		case T_Param:
			{
				Param	   *p = (Param *) expr;
				MemoryContext old;

				if (p->paramkind != PARAM_EXTERN && p->paramkind != PARAM_EXEC)
					return NULL;
				e = new_expr(cc, VE_PARAM, expr, 0);
				old = MemoryContextSwitchTo(cc->mcxt);
				if (!cc->estimate)
					e->param_state = ExecInitExpr(expr, cc->parent);
				MemoryContextSwitchTo(old);
				if (p->paramkind == PARAM_EXEC)
					e->paramid = p->paramid;
				return e;
			}
		case T_RelabelType:
		case T_CollateExpr:
			{
				Expr	   *arg = IsA(expr, RelabelType) ? ((RelabelType *) expr)->arg
					: ((CollateExpr *) expr)->arg;
				VexecExpr  *a = vexec_compile_expr(cc, arg);

				if (a == NULL)
					return NULL;
				e = new_expr(cc, VE_RELABEL, expr, 1);
				e->args[0] = a;
				return e;
			}
		case T_BoolExpr:
			{
				BoolExpr   *b = (BoolExpr *) expr;
				ListCell   *lc;
				int			i = 0;

				e = new_expr(cc, b->boolop == AND_EXPR ? VE_AND :
							 b->boolop == OR_EXPR ? VE_OR : VE_NOT,
							 expr, list_length(b->args));
				foreach(lc, b->args)
				{
					e->args[i] = vexec_compile_expr(cc, lfirst(lc));
					if (e->args[i] == NULL)
						return NULL;
					i++;
				}
				return e;
			}
		case T_NullTest:
			{
				NullTest   *nt = (NullTest *) expr;

				/* a row's NULL test looks into its fields: the fallback */
				if (nt->argisrow)
					return NULL;
				e = new_expr(cc, VE_NULLTEST, expr, 1);
				e->testtype = nt->nulltesttype;
				e->args[0] = vexec_compile_expr(cc, nt->arg);
				return e->args[0] ? e : NULL;
			}
		case T_BooleanTest:
			{
				BooleanTest *bt = (BooleanTest *) expr;

				e = new_expr(cc, VE_BOOLTEST, expr, 1);
				e->testtype = bt->booltesttype;
				e->args[0] = vexec_compile_expr(cc, bt->arg);
				return e->args[0] ? e : NULL;
			}
		case T_FuncExpr:
			{
				FuncExpr   *f = (FuncExpr *) expr;

				if (f->funcretset)
					return NULL;
				if (f->funcid >= FirstNormalObjectId)
				{
					e = compile_vector_udf(cc, f);
					if (!e)
						e = compile_batch_udf(cc, f);
					if (!e)
						e = compile_fused_binary_float8(cc, f);
				}
				else
					e = compile_length_reverse(cc, f);
				if (e)
					return e;
				return compile_call(cc, expr, VE_CALL, f->funcid, f->args, f->inputcollid);
			}
		case T_OpExpr:
			{
				OpExpr	   *op = (OpExpr *) expr;

				set_opfuncid(op);
				if (op->opretset)
					return NULL;
				e = compile_integer_like(cc, expr);
				if (e)
					return e;
				return compile_call(cc, expr, VE_CALL, op->opfuncid, op->args, op->inputcollid);
			}
		case T_DistinctExpr:
			{
				DistinctExpr *d = (DistinctExpr *) expr;

				set_opfuncid((OpExpr *) d);
				return compile_call(cc, expr, VE_DISTINCT, d->opfuncid, d->args, d->inputcollid);
			}
		case T_ScalarArrayOpExpr:
			{
				ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) expr;

				set_sa_opfuncid(saop);
				return compile_call(cc, expr, VE_SAOP, saop->opfuncid, saop->args,
									saop->inputcollid);
			}
		case T_CaseExpr:
			return compile_case(cc, (CaseExpr *) expr);
		case T_CaseTestExpr:
			/* a simple CASE's argument, only in that CASE's conditions */
			if (cc->case_depth == 0)
				return NULL;
			return new_expr(cc, VE_CASETEST, expr, 0);
		case T_CoalesceExpr:
			{
				CoalesceExpr *c = (CoalesceExpr *) expr;
				ListCell   *lc;
				int			i = 0;

				e = new_expr(cc, VE_COALESCE, expr, list_length(c->args));
				foreach(lc, c->args)
				{
					if ((e->args[i++] = vexec_compile_expr(cc, lfirst(lc))) == NULL)
						return NULL;
				}
				cc->nkernels++;
				return e;
			}
		case T_NullIfExpr:
			return compile_nullif(cc, (NullIfExpr *) expr);
		default:
			return NULL;
	}
}

/*
 * VC5: the one input column a compiled subtree reads, and whether it reads
 * nothing but it and constants (VexecExpr.dict_col): its arguments are
 * compiled before it.
 */
static VexecExpr *
dict_input(VexecExpr *e)
{
	int			i;

	if (e == NULL)
		return NULL;
	e->dict_col = e->kind == VE_VAR ? e->col : -1;
	/* a CASE's argument is a register of the batch's rows, not the column's values */
	e->dict_pure = e->kind != VE_VECTOR_UDF && e->kind != VE_BATCH_UDF && e->kind != VE_PARAM && e->kind != VE_FALLBACK && e->kind != VE_CASETEST;
	for (i = 0; i < e->nargs; i++)
	{
		const VexecExpr *a = e->args[i];

		if (!a->dict_pure)
			e->dict_pure = false;
		if (a->dict_col == -1)
			continue;
		if (e->dict_col == -1)
			e->dict_col = a->dict_col;
		else if (e->dict_col != a->dict_col)
			e->dict_col = -2;
	}
	return e;
}

/*
 * Compile an expression: its vector form where it has one, else a fallback
 * step for the whole subtree where that is pure.  NULL when neither: the
 * qual or target it is part of is lazy (cc->why says why).
 */
VexecExpr *
vexec_compile_expr(VexecCompileContext *cc, Expr *expr)
{
	VexecExpr  *e;
	int			nkernels = cc->nkernels;
	int			nfallbacks = cc->nfallbacks;
	int			nhashed = cc->nhashed;
	int			ndeclared = list_length(cc->declared);

	e = compile_vector(cc, expr);
	if (e != NULL)
		return dict_input(e);
	/* what a failed vector form counted is not in the program */
	cc->nkernels = nkernels;
	cc->nfallbacks = nfallbacks;
	cc->nhashed = nhashed;
	cc->declared = list_truncate(cc->declared, ndeclared);
	return dict_input(compile_fallback(cc, expr));
}

/* Use the executor's compiler for costing too. In particular, a kernel
 * above an uncompileable argument is not a kernel in the actual program.
 * The caller owns the scratch context; no fmgr/ExprState, prepared state,
 * constant batches or type layouts are initialized here. */
VexecExpr *
vexec_compile_estimate(Expr *expr)
{
	VexecCompileContext cc = {0};

	cc.mcxt = CurrentMemoryContext;
	cc.estimate = true;
	return vexec_compile_expr(&cc, expr);
}

/*
 * A top-level qual or target entry: eager when it compiles, lazy otherwise.
 * Its PostgreSQL state is made in both cases: the lazy one runs on it, and
 * the row path uses it for a qual.
 */
void
vexec_compile_top(VexecCompileContext *cc, Expr *expr, bool is_qual, VexecTop *top)
{
	MemoryContext old = MemoryContextSwitchTo(cc->mcxt);
	int			nkernels = cc->nkernels;
	int			nfallbacks = cc->nfallbacks;
	int			nhashed = cc->nhashed;
	int			ndeclared = list_length(cc->declared);

	memset(top, 0, sizeof(VexecTop));
	top->expr = expr;
	top->type = vexec_type_make(exprType((Node *) expr), exprTypmod((Node *) expr),
								exprCollation((Node *) expr));
	if (is_qual)
		top->state = ExecInitQual(list_make1(expr), cc->parent);
	else
		top->state = ExecInitExpr(expr, cc->parent);
	MemoryContextSwitchTo(old);

	cc->why = NULL;
	top->eager = vexec_compile_expr(cc, expr);
	if (top->eager == NULL)
	{
		top->why_lazy = cc->why ? cc->why : "no vector form";
		cc->nkernels = nkernels;
		cc->nfallbacks = nfallbacks;
		cc->nhashed = nhashed;
		cc->declared = list_truncate(cc->declared, ndeclared);
	}
}
