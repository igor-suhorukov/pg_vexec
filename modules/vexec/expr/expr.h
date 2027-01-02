/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * expr.h
 *	  Vector programs: a vector node's expressions, compiled when the node
 *	  begins (pg_vector_executor.md §3.7).
 *
 * A vector node's plan holds only PostgreSQL's Expr trees, its qual and its
 * target list; BeginCustomScan compiles them, as ExecInitExpr compiles row
 * programs, so plans copy, travel to workers and segments, and print in
 * EXPLAIN as any plan does.
 *
 * Each top-level qual and each target entry is one of two things:
 *
 *	eager	a tree of vector steps, evaluated a batch at a time: kernels,
 *			boolean logic, NULL tests, constants and parameters, and the
 *			fallback -- PostgreSQL's evaluator, row by row -- for the pure
 *			subtrees that have no kernel;
 *	lazy	PostgreSQL's evaluator, row by row, in row order, only for the
 *			rows the node's consumer asks for.
 *
 * An expression is eager when evaluating it ahead of PostgreSQL's order can
 * neither change an answer nor raise an error PostgreSQL would not: every
 * call in it has a kernel, or is of a leakproof function, which reveals
 * nothing of its arguments through errors, or is bound to a kernel pack's
 * declaration (vexec_kernels.h: of a function that never raises, called
 * only where its pack's check passes, or answered by its pack's prefilter),
 * and nothing in it is volatile or a SubPlan.  PostgreSQL evaluates a row's
 * quals in order, a row at a time, stops at the first that fails, and
 * evaluates nothing for rows its consumer never asks for; an expression
 * that may raise, or has side effects, is therefore lazy, so that its
 * errors, its call counts and its order stay PostgreSQL's (§3.7,
 * "SubPlans and volatile functions").
 *
 * Kernels never raise.  A kernel that meets a row on which the PostgreSQL
 * function would raise -- an overflow, a division by zero -- marks the row
 * failed and goes on; the node then evaluates that row with PostgreSQL's own
 * evaluator, in row order, when its consumer asks for it, which raises
 * exactly the error the row executor would have raised, SQLSTATE, message
 * and all, or none where PostgreSQL would not have evaluated the failing
 * call for that row (§3.7, "Errors are PostgreSQL's own").  Such rows are
 * the batch's redo rows, and so are a declared call's rows its pack's check
 * fails or its prefilter leaves undecided.
 *
 *-------------------------------------------------------------------------
 */
#ifndef VEXEC_EXPR_H
#define VEXEC_EXPR_H

#include "executor/execdesc.h"
#include "fmgr.h"
#include "utils/array.h"
#include "nodes/execnodes.h"
#include "nodes/primnodes.h"

#include "vexec.h"
#include "vexec_kernels.h"
#include "batch/batch.h"

struct VexecKernelDef;
struct VexecNode;

typedef enum VexecExprKind
{
	VE_VAR,						/* a column of the node's input */
	VE_CONST,					/* a constant */
	VE_PARAM,					/* a parameter, read once a batch */
	VE_CALL,					/* a function with a kernel */
	VE_VECTOR_UDF,			/* borrowed columns and a writable result vector */
	VE_BATCH_UDF,			/* one array-function call over selected rows */
	VE_AND,
	VE_OR,
	VE_NOT,
	VE_NULLTEST,				/* IS [NOT] NULL */
	VE_BOOLTEST,				/* IS [NOT] TRUE / FALSE / UNKNOWN */
	VE_RELABEL,					/* the same values as another type */
	VE_SAOP,					/* x op ANY / ALL (an array constant) */
	VE_DISTINCT,				/* IS [NOT] DISTINCT FROM, through an
								 * equality kernel */
	VE_CASE,					/* CASE: each WHEN's condition, then its
								 * result, over the rows it decides (T5) */
	VE_CASETEST,				/* a simple CASE's argument, in its
								 * conditions */
	VE_COALESCE,				/* COALESCE: each argument over the rows
								 * still NULL */
	VE_NULLIF,					/* NULLIF: its first argument, NULL where
								 * the equality holds */
	VE_FALLBACK					/* PostgreSQL's evaluator, a row at a time:
								 * a pure subtree without a kernel */
} VexecExprKind;

/*
 * How a VE_SAOP of many elements reads a row's value as its set's key
 * (inset.h): of an equality, x = ANY, or of its negation, x <> ALL, whose
 * keys are equal exactly where the function says the values are; LINEAR
 * where it compares x with each element.
 */
typedef enum VexecSaopKey
{
	VEXEC_SAOP_LINEAR = 0,
	VEXEC_SAOP_INT,				/* int2, int4, int8, any pair: the value */
	VEXEC_SAOP_OID,				/* unsigned */
	VEXEC_SAOP_CHAR,			/* "char", unsigned */
	VEXEC_SAOP_BOOL,
	VEXEC_SAOP_FLOAT,			/* float4, float8, any pair: the double's
								 * bits, every NaN one and -0 made 0 */
	VEXEC_SAOP_DATE,			/* in PostgreSQL's epoch */
	VEXEC_SAOP_TIMESTAMP,		/* timestamp, timestamptz: the same */
	VEXEC_SAOP_UUID,			/* the 16 bytes */
	VEXEC_SAOP_TEXT,			/* the bytes, a deterministic collation's */
	VEXEC_SAOP_BPCHAR,			/* the same, without trailing blanks */
	VEXEC_SAOP_NUMERIC			/* by hash_numeric() and numeric_eq() */
} VexecSaopKey;

/* VE_SAOP's set: its elements but NULLs, looked up once a row (inset.h). */
typedef struct VexecSaopHash
{
	uint8		key;			/* VexecSaopKey */
	bool		has_null;		/* a NULL element: no match is NULL */
	struct VexecInSet *set;
} VexecSaopHash;

/*
 * VE_SAOP's array: its elements as constant registers, or, where they are
 * many, as a set; the registers are then made only for a batch the set
 * cannot read, from the plan's constant.
 */
typedef struct VexecSaop
{
	bool		array_null;		/* the array itself is NULL */
	int			nelems;
	VexecVec  **elems;			/* constant registers; NULL for a NULL element;
								 * NULL until made, with a set */
	VexecSaopHash *hash;		/* NULL: compared element by element */
	Const	   *arr;			/* the plan's array */
	VexecType  *elem_type;		/* the elements' */
} VexecSaop;

/* A compiled expression: a node of a vector program. */
typedef struct VexecExpr
{
	VexecExprKind kind;
	Expr	   *expr;			/* what it was compiled from */
	VexecType  *type;			/* its result's */
	int			nargs;
	struct VexecExpr **args;

	/* VE_VAR: the input column */
	int			col;
	/* VE_CONST: one value, in its type's build shape, in the node's memory */
	VexecVec   *constvec;
	/* VE_PARAM */
	ExprState  *param_state;
	int			paramid;		/* PARAM_EXEC's, or -1 */
	/* VE_CALL, VE_SAOP, VE_DISTINCT */
	const struct VexecKernelDef *kernel;
	Oid			funcid;
	Oid			collation;		/* the call's input collation */
	void	   *extra;			/* the kernel's own data for this call */
	bool		strict;
	bool		fused;			/* original expression includes eliminated calls */
	const VexecVectorKernels *vector;
	FmgrInfo   *finfo;			/* for the row-by-row variant */
	/* VE_CALL bound to a kernel pack's declaration (packs.c), else NULL */
	const struct VexecKernelPack *pack;
	const struct VexecKernelDecl *decl;
	const VexecDecodedOps *decoded;
	const VexecDecodedFieldOps *decoded_fields;
	uint64 decoded_required;
	const VexecDecodedBatchOps *decoded_batch;
	VexecPreparedPredicate prepared_predicate;
	int			predicate_input;
	bool		useOr;			/* VE_SAOP: ANY */
	VexecSaop  *saop;			/* VE_SAOP: the array's elements */
	/* VE_NULLTEST, VE_BOOLTEST */
	int			testtype;
	/*
	 * VE_CASE: args[0] its argument where it has one, then each WHEN's
	 * condition and result, then its ELSE; VE_NULLIF: its first argument,
	 * then the equality
	 */
	bool		case_arg;
	/* VE_FALLBACK */
	ExprState  *state;

	/*
	 * X10: a subtree several of the node's eager targets share, computed
	 * once a batch where it is asked over the same rows: its result, in the
	 * work batch of the generation it was computed in, and those rows
	 */
	bool		shared;
	VexecBatch *memo_work;
	uint64		memo_generation;
	const uint64 *memo_active;
	VexecVec   *memo;

	/*
	 * VC5: the one input column the subtree reads, -1 none, -2 several; and
	 * whether it reads nothing else -- no parameter, no fallback step -- so
	 * that over a dictionary column it is a function of the column's value,
	 * computed once for each of the dictionary's values (eval.c)
	 */
	int			dict_col;
	bool		dict_pure;
	struct VexecDictMemo *dict_memo;
} VexecExpr;

/* A top-level qual or target entry: eager, or lazy. */
typedef struct VexecTop
{
	Expr	   *expr;
	VexecExpr  *eager;			/* NULL: lazy */
	ExprState  *state;			/* PostgreSQL's, for the lazy one and the
								 * row path; for a qual, ExecInitQual's */
	VexecType  *type;
	const char *why_lazy;		/* for EXPLAIN */
} VexecTop;

/* What a node's programs are compiled against. */
typedef struct VexecCompileContext
{
	PlanState  *parent;			/* the vector node */
	Index		input_varno;	/* scanrelid, or OUTER_VAR */
	int		   *attno_col;		/* attno -> input column, -1 none; from
								 * FirstLowInvalidHeapAttributeNumber */
	int			attno_base;		/* index of attno 0 in attno_col */
	int			attno_max;
	VexecType **col_types;		/* the input columns' */
	MemoryContext mcxt;			/* the node's */
	bool		estimate;		/* compile capabilities only, without executor state */
	int			nkernels;		/* compiled: kernel steps */
	int			nfallbacks;		/* fallback steps */
	int			nhashed;		/* VE_SAOPs that look their rows up in a set */
	List	   *declared;		/* compiled: the declared calls' steps,
								 * VexecExpr *, for EXPLAIN */
	const char *why;			/* why the last top-level one is lazy */
	int			case_depth;		/* the simple CASEs whose conditions are
								 * being compiled, 0 in a searched CASE's:
								 * a CaseTestExpr reads the innermost's
								 * argument */
} VexecCompileContext;

/* What a batch's evaluation shares. */
typedef struct VexecEval
{
	struct VexecNode *node;
	VexecBatch *in;				/* the input rows */
	VexecBatch *work;			/* where registers are allocated */
	int			nrows;
	uint64	   *redo;			/* rows for PostgreSQL's evaluator */
	bool		exact;			/* the rows evaluated are those PostgreSQL
								 * would reach: an InitPlan may run */
	ExprContext *econtext;		/* for fallback steps and parameters */
	bool		over_dict;		/* VC5: a subtree over a dictionary's values,
								 * not the batch's rows: no X10 memo */
	struct VexecVec *case_value;	/* the argument of the simple CASE whose
									 * conditions are being evaluated */
} VexecEval;

/* batch_udf.c */
extern bool vexec_batch_arguments(FuncExpr *marker, FuncExpr **function, List **inputs);
extern ArrayType *vexec_batch_result(Datum result, Oid element, int count);

/* compile.c */
extern const char *vexec_expr_impurity(Node *expr, bool kernels);
extern VexecExpr *vexec_compile_expr(VexecCompileContext *cc, Expr *expr);
extern VexecExpr *vexec_compile_estimate(Expr *expr);
extern void vexec_compile_top(VexecCompileContext *cc, Expr *expr, bool is_qual,
							  VexecTop *top);
extern Oid	vexec_collation_class(Oid collation);
extern int	vexec_saop_key(Oid opfuncid, bool useOr, Oid collation, int nelems);
extern int	vexec_saop_key_of(ScalarArrayOpExpr *saop);
extern void vexec_saop_elems(MemoryContext mcxt, VexecSaop *s);

/* k_text.c: a LIKE pattern's kind (H7, §3.14) */
typedef enum VexecLikeKind
{
	VEXEC_LIKE_EXACT,			/* 'abc' */
	VEXEC_LIKE_PREFIX,			/* 'abc%' */
	VEXEC_LIKE_SUFFIX,			/* '%abc' */
	VEXEC_LIKE_CONTAINS,		/* '%abc%' */
	VEXEC_LIKE_ANY,				/* '%' */
	VEXEC_LIKE_GENERAL			/* anything else: textlike() */
} VexecLikeKind;

extern bool vexec_like_classify(const char *p, int plen, int *kind, char **lit,
								int *litlen);

/* strsearch.c: a literal's search in text (X4, §3.18) */
extern void vexec_contains_rows(const VexecVec *v, const uint64 *active, int nrows,
								const char *lit, int litlen, uint64 *matches);
extern const char *vexec_find_bytes(const char *s, size_t len, const char *lit,
									size_t litlen);
extern const char *vexec_find_bytes_kind(void);

/* eval.c */
extern bool vexec_try_batch(void (*call)(void *), void *arg);
extern VexecVec *vexec_eval(VexecEval *ev, VexecExpr *e, const uint64 *active);
extern uint64 *vexec_eval_qual(VexecEval *ev, VexecExpr *e, const uint64 *active);
extern uint64 *vexec_bits_copy(VexecBatch *work, const uint64 *bits, int nrows);
extern uint64 *vexec_bits_and(VexecBatch *work, const uint64 *a, const uint64 *b, int nrows);
extern uint64 *vexec_bits_andnot(VexecBatch *work, const uint64 *a, const uint64 *b, int nrows);
extern void vexec_bits_or_into(uint64 *dst, const uint64 *src, int nrows);
extern bool vexec_bits_any(const uint64 *bits, int nrows);
extern int	vexec_bits_count(const uint64 *bits, int nrows);
extern int	vexec_bits_next(const uint64 *bits, int nrows, int from);

#endif							/* VEXEC_EXPR_H */
