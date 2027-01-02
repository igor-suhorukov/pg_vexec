/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * vexec_kernels.h
 *	  The kernel packs' registry: what a pack declares of another
 *	  extension's functions, so that vexec may call them ahead of
 *	  PostgreSQL's order (pg_vector_executor.md §3.17, VK).
 *
 * A vector node evaluates its quals and targets a batch at a time, ahead of
 * the rows being asked for, only where that can neither change an answer nor
 * raise an error PostgreSQL would not raise: a call with one of vexec's
 * kernels, or of a leakproof function.  Any other call makes its whole qual
 * or target lazy: PostgreSQL's evaluator runs it a row at a time, in row
 * order, for the rows asked for.  So a qual over pgvector's distances or
 * PostGIS's predicates, none of them leakproof, is wholly row by row.
 *
 * A kernel pack, an extension of its own, declares what vexec cannot know of
 * an extension's functions, for the versions of that extension whose code
 * its authors read, in one of three ways:
 *
 *	VEXEC_DECL_NEVER_RAISES   the function raises no error on any value the
 *							  extension stores.  vexec calls it on every row
 *							  it computes.
 *	VEXEC_DECL_CHECK		  a function of the call's arguments that returns
 *							  true only where the function cannot raise.
 *							  vexec calls the function on the rows it passes.
 *	VEXEC_DECL_PREFILTER	  a function of the call's arguments that gives
 *							  the function's own result where a cheap test
 *							  decides it, and reports every other row
 *							  undecided.  vexec takes its answers, and calls
 *							  the function on no row itself.
 *
 * vexec calls the extension's own function through fmgr, with one prepared
 * call frame, a batch's rows at a time.  A row a check fails, or a prefilter
 * leaves undecided, goes to PostgreSQL's evaluator, in row order, when it is
 * asked for: the function is called there as PostgreSQL calls it, and its
 * error, if it raises one, is PostgreSQL's own, where PostgreSQL would raise
 * it.  So every result vexec does not take from a prefilter is the
 * extension's own function's, and exact by construction.
 *
 * No module link dependency. Scalar checks use PostgreSQL's fmgr convention
 * and soft errors; optional decoded operations exchange owned values and
 * bitmaps. A pack includes PostgreSQL's headers and this one; it never sees
 * vexec's batches, and never calls into vexec by symbol -- there is no order
 * between the modules in "shared_preload_libraries".
 *
 * A pack's functions -- its checks and prefilters -- are called:
 *
 *	- with the call's arguments, as the function would be called: Datums in
 *	  a FunctionCallInfo, with the call's collation.  Only on the rows the
 *	  function would be called for: for a strict function, never with a NULL
 *	  argument;
 *	- for a check, its varlena arguments detoasted, with 4-byte headers --
 *	  vexec detoasts them once a row, and hands the function the same Datums,
 *	  so that it detoasts nothing again; a prefilter is handed them as they
 *	  are stored, and reads what it needs itself, a toasted value's header
 *	  through a slice, say;
 *	- with a call frame of their own whose flinfo has fn_oid InvalidOid and
 *	  fn_extra NULL at every row: they keep no state from row to row, and
 *	  need no catalog entry;
 *	- in a memory context reset after each row.
 *
 * A check returns a bool, never NULL, and never raises.  A prefilter returns
 * the function's result for a row it decides, and for a row it does not,
 * reports it by a soft error -- ereturn(fcinfo->context, (Datum) 0, ...) --
 * which vexec reads with SOFT_ERROR_OCCURRED; it raises nothing else.
 * Called without vexec's ErrorSaveContext, a prefilter's ereturn() raises,
 * as ereport(ERROR) does, which is what a pack's own tests of it expect.
 *
 * A pack's rules (§3.17):
 *
 *	- a declaration is written only for a function whose code was read, for
 *	  each version of the extension it names;
 *	- a prefilter gives the function's own answer for the rows it decides,
 *	  only where the function would raise no error, and leaves every other
 *	  row to the function; a pack never reimplements what it cannot
 *	  reproduce exactly;
 *	- nothing is marked LEAKPROOF with ALTER FUNCTION, which would change
 *	  what the planner moves past row-level security: a declaration holds
 *	  only for vexec's own evaluation ahead of PostgreSQL's order;
 *	- the pack ships a differential suite, which compares each prefilter's
 *	  answers with the function's own, and tries each never-raising
 *	  declaration and each check, over random inputs and edge cases.
 *
 * Binding (vexec's, in each database, since an extension's functions have
 * OIDs of their own there).  A call binds to a declaration where the
 * function belongs to the extension the pack serves, by name; its installed
 * version, pg_extension.extversion, is one the pack names; its name and
 * argument types are the declaration's, each type of that name in
 * pg_catalog or a member of the same extension; and it is the extension's
 * own C function -- language C, its prosrc and probin the declaration's
 * symbol and library.  Otherwise the call runs as it does without the pack.
 * So a server without the pack, or with another version of the extension,
 * gives the same answers, more slowly.
 *
 * Registration.  A pack registers from its _PG_init while the postmaster
 * preloads libraries, on every server -- the coordinator, each segment, one
 * node -- before or after vexec: whichever comes first makes the registry.
 * The pack and everything it points to must stay valid for the life of the
 * process: static data.
 *
 * Versions: as vexec_source.h's.  The major version is in the rendezvous
 * name; minor additions go at the end of VexecKernelPack, whose size says how
 * much of it the pack was built with.
 *
 * Minor 1 permits a pack to evaluate checked distances against a constant
 * over a block of selected rows, with the same row-ordered error handling.
 * Minor 2 permits a prepared Boolean prefilter for a literal on either side.
 * Minor 3 permits conservative box pruning for a strict binary join predicate.
 *
 * vexec installs this header with itself, into the server's include
 * directory under extension/vexec/, so that a pack built elsewhere can
 * include it.
 *
 *-------------------------------------------------------------------------
 */
#ifndef VEXEC_KERNELS_H
#define VEXEC_KERNELS_H

#include "access/attnum.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/parsenodes.h"
#include "utils/memutils.h"

#define VEXEC_KERNELS_RENDEZVOUS	"vexec/kernels_v1"	/* the major version is
														 * in the name */
#define VEXEC_KERNELS_MINOR			21
#define VEXEC_KERNELS_MAGIC			0x56584B31	/* "VXK1" */
#define VEXEC_KERNELS_MAX			32	/* packs in one server */

/* What a declaration says of a function. */
typedef enum VexecDeclKind
{
	VEXEC_DECL_NEVER_RAISES = 1,	/* no pack function */
	VEXEC_DECL_CHECK = 2,			/* fn: may the function be called? */
	VEXEC_DECL_PREFILTER = 3		/* fn: the function's answer, or
									 * undecided */
} VexecDeclKind;

/*
 * One function of the extension, as pg_proc holds it in a database where the
 * extension is installed: its name, its arguments' types by name, and the C
 * function it is -- the symbol and the library CREATE FUNCTION named,
 * pg_proc's prosrc and probin.  library is as the extension's script stored
 * it, MODULE_PATHNAME replaced: '$libdir/vector', '$libdir/postgis-3'.
 */
typedef struct VexecKernelDecl
{
	const char *name;			/* pg_proc.proname */
	int			nargs;
	const char *const *argtypes;	/* nargs pg_type.typname */
	const char *symbol;			/* pg_proc.prosrc */
	const char *library;		/* pg_proc.probin */
	int			kind;			/* VexecDeclKind */
	PGFunction	fn;				/* the check or the prefilter; NULL for
								 * VEXEC_DECL_NEVER_RAISES */
} VexecKernelDecl;

/* Prepared evaluation of a strict binary Boolean prefilter with a SQL
 * literal on either side. Return false when the row needs ordered redo. */
typedef bool (*VexecPreparedPredicate) (void *state, Datum value, bool *result);

/* Own any retained bytes in the caller's context, within budget. A NULL
 * return declines preparation. A false test leaves the pair to ExecQual. */
typedef VexecPreparedPredicate (*VexecPrepareSpatialKey) (Datum key, Size budget, void **state);

/* Minor 10. Pack-owned, fixed-size decoded values. decode must never raise
 * and must retain no pointers into its transient input or scratch context.
 * A view's stride is zero for a constant, value_size otherwise. evaluate
 * touches only active rows, setting decided for exact answers (including
 * SQL NULL); all other rows go to PostgreSQL's ordered evaluator. */
typedef struct VexecDecodedView
{
	const void *values;
	Size stride;
} VexecDecodedView;

typedef struct VexecDecodedOps
{
	Size value_size;
	void (*decode) (Datum value, void *decoded);
	bool (*supports) (const VexecKernelDecl *decl);
	void (*evaluate) (const VexecKernelDecl *decl, int nrows,
					  const VexecDecodedView *args, const uint64 *active,
					  NullableDatum *results, uint64 *decided);
} VexecDecodedOps;

/* Minor 15. Demand-driven fields of a unary decoded value. A callback may
 * settle several fields in one pass; returned bits include exact answers and
 * undecided answers that must use ordered redo. The native frame belongs to
 * this declaration, has its one non-NULL argument set, and may be invoked only
 * after the pack proves the call cannot raise on this value. Retain no pointer
 * into that frame or transient input. Existing decoded layouts are unchanged. */
typedef struct VexecDecodedFieldOps
{
	uint64 (*fields) (const VexecKernelDecl *decl);
	uint64 (*decode) (const VexecKernelDecl *decl, Datum value, void *decoded,
					  uint64 requested, FunctionCallInfo native);
} VexecDecodedFieldOps;

/* Minor 12. Optional packed (for example SoA) view of the same decoded
 * values. pack updates only selected rows, retaining no input pointers;
 * size includes all packed storage. Views may select a subrange, or a
 * single constant row. evaluate_mask handles strict non-NULL Boolean
 * calls, returning true/known masks without per-row Datum results.
 * decode_inline may avoid scratch contexts only when it allocates nothing;
 * false leaves decoding to the ordinary bounded-scratch callback. */
typedef struct VexecDecodedBatchView
{
	const void *values;
	int offset;
	bool constant;
} VexecDecodedBatchView;

typedef struct VexecDecodedBatchOps
{
	bool (*decode_inline) (Datum value, void *decoded);
	bool (*supports) (const VexecKernelDecl *decl);
	Size (*size) (int nrows);
	void (*pack) (int nrows, const void *decoded, const uint64 *active, void *packed);
	void (*evaluate_mask) (const VexecKernelDecl *decl, int nrows,
						   const VexecDecodedBatchView *args, const uint64 *active,
						   uint64 *matches, uint64 *known);
} VexecDecodedBatchOps;

/* Minor 11. Compare one decoded probe with at most 64 contiguous decoded
 * build values. Set known for exact answers and matches for true answers.
 * A pack offering this capability certifies that its original strict binary
 * Boolean predicate on two varlenas raises no errors on valid stored values,
 * so unknown pairs may be rechecked in any order. probe_is_right preserves
 * argument order when the smaller build input is the SQL left operand.
 * NULLs are excluded by the caller. */
typedef void (*VexecDecodedPairs) (const VexecKernelDecl *decl, const void *probe,
								  const void *build, int nrows, bool probe_is_right,
								  uint64 *matches, uint64 *known);

/* Minor 14. A certified nonraising, literal set plus projection, used as
 * an INSERT source. plan returns a serializable recipe and exact row count;
 * row_cost prices its actual scalar work in PostgreSQL cost units;
 * begin revalidates bindings and permissions, or declines to the retained
 * native plan. next writes row-major output Datums in the supplied scratch
 * context; the executor copies them into its bounded batch. */
typedef struct VexecSetProjection
{
	const char *name;
	bool (*plan) (Query *query, List *targetlist, Expr *setcall, List **recipe, double *rows, double *row_cost);
	void *(*begin) (List *recipe, MemoryContext context);
	int (*next) (void *state, int capacity, Datum *values, bool *nulls);
	void (*rescan) (void *state);
} VexecSetProjection;

/* False from the reader means unknown: recheck with the predicate.
 * An inverted box means the value cannot match any row of this join. */
typedef struct VexecBox2D
{
	double xmin, xmax, ymin, ymax;
} VexecBox2D;

typedef bool (*VexecJoinBoxReader) (Datum value, VexecBox2D *box);

/* A strict Boolean predicate (type, type, float8) or a strict float8
 * distance (type, type) compared to a constant. A reader certifies
 * pruning with one probe box expanded by the constant radius. The
 * original predicate evaluates every candidate. This is a join capability
 * only: it grants no permission to evaluate scalar calls ahead of order. */
typedef struct VexecRadiusJoin
{
	const char *name;
	const char *type;
	const char *symbol;
	const char *library;
	VexecJoinBoxReader (*boxes) (int32 left_typmod, int32 right_typmod, double radius);
} VexecRadiusJoin;

typedef bool (*VexecBinaryFloat8) (Datum left, Datum right, double *result);

/* A pack: the extension it serves, its versions, its declarations. */
typedef struct VexecKernelPack
{
	Size		size;			/* sizeof as the pack was built */
	int			minor;			/* VEXEC_KERNELS_MINOR it was built with */
	const char *name;			/* the pack's, for EXPLAIN: "vexec_pgvector" */
	const char *extension;		/* pg_extension.extname: "vector" */
	const char *const *versions;	/* pg_extension.extversion values its
									 * declarations were written for,
									 * NULL-terminated */
	int			ndecls;
	const VexecKernelDecl *decls;
	/* Minor 1. Optional for strict binary CHECK declarations on two
	 * varlenas returning float8. The right argument is a non-NULL
	 * detoasted constant in call->args[1]. Inputs are detoasted, selected
	 * non-NULL left arguments. Set each result's isnull for scalar redo
	 * on a failed check. A successful row must equal the original call. */
	void		(*batch_right_const) (FunctionCallInfo call, int n, const Datum *left,
									  NullableDatum *results);
	/* Minor 2. The plan literal and state live for the expression's lifetime.
	 * Return NULL to use the ordinary prefilter. No PARAM is a literal. */
	VexecPreparedPredicate (*prepare_predicate) (const VexecKernelDecl *decl,
												 int literal_arg, Datum literal,
												 void **state);
	/* Planner estimate for a literal paired with a column of this typmod. */
	bool		(*estimate_prepared) (const VexecKernelDecl *decl, int literal_arg,
									  Datum literal, int32 column_typmod);
	/* Minor 3. For this strict predicate and column typmods, disjoint
	 * boxes imply false without suppressing an error. NULL declines. */
	VexecJoinBoxReader (*join_boxes) (const VexecKernelDecl *decl, int32 left_typmod,
									 int32 right_typmod);
	/* Minor 4. Explicit overlap guard for this predicate, including
	 * unconstrained columns. Disjoint boxes prove the guard false. */
	VexecJoinBoxReader (*guarded_join_boxes) (const VexecKernelDecl *predicate,
											   const VexecKernelDecl *guard);
	/* Minor 5. Statistics-only estimate in the column's own type. Used
	 * exclusively for costing, never to discard a row at execution. */
	bool		(*estimate_point_extent) (Oid relation, AttrNumber attno, Oid type,
										  int32 typmod, Datum *extent);
	/* Minor 6. Resolve the pack's geometry constructor for runtime GiST
	 * extent keys, or return InvalidOid when the caller cannot use it. */
	Oid         (*extent_envelope) (Oid type);
	/* Minor 7. Like prepare_predicate, but the build-side Datum is transient.
	 * Own any retained bytes in the caller's context. Decline large inputs
	 * before detoasting if the remaining block budget is too small. */
	VexecPreparedPredicate (*prepare_join) (const VexecKernelDecl *decl, int build_arg,
											Datum value, Size budget, void **state);
	/* Minor 8. Optional constant-radius spatial join. */
	const VexecRadiusJoin *radius_join;
	/* Minor 9. Estimated fraction of exact predicate CPU saved on repeated
	 * calls with the same probe. Widths are ANALYZE averages in bytes. */
	double		(*probe_reuse_discount) (const VexecKernelDecl *decl, int32 probe_typmod,
										 int32 build_typmod, int32 probe_width, int32 build_width);
	/* Minor 10. Shared decoding and evaluation of strict declared calls. */
	const VexecDecodedOps *decoded;
	/* Minor 11. NULL declines fusion of this predicate with COUNT(*). */
	VexecDecodedPairs (*count_pairs) (const VexecKernelDecl *decl);
	/* Minor 12. Packed decoded views and Boolean mask evaluation. */
	const VexecDecodedBatchOps *decoded_batch;
	/* Minor 13. A declaration may use a different owned decoded format.
	 * Guarded pair fusion validates every non-NULL input first. If any is
	 * unsafe, the executor replays the native predicate in nested-loop order
	 * over spillable input spools. Unlike count_pairs, this does not certify
	 * that the predicate never raises for all stored values. */
	const VexecDecodedOps *(*decoded_for) (const VexecKernelDecl *decl);
	VexecDecodedPairs (*guarded_count_pairs) (const VexecKernelDecl *decl);
	bool (*pair_safe) (const VexecKernelDecl *decl, const void *decoded);
	const VexecSetProjection *set_projection;
	const VexecDecodedFieldOps *decoded_fields;
	/* Minor 16. Select a join-only prefilter once using both input types.
	 * key_arg is the SQL argument index of the key that will be retained. */
	VexecPrepareSpatialKey (*spatial_key) (const VexecKernelDecl *decl, int key_arg,
										   int32 key_typmod, int32 other_typmod);
	/* Minor 17. Additional statistics-only extent for costing a single
	 * GiST search on the build side of a spatial join. */
	bool (*estimate_indexed_extent) (const VexecKernelDecl *decl, Oid relation,
									 AttrNumber attno, Oid type, int32 typmod,
									 int32 indexed_typmod, Datum *extent);
	/* Minor 18. Box pruning for distance(a,b) <= radius. The original
	 * comparison, including its NULL semantics, remains the join qual. */
	const VexecRadiusJoin *distance_join;
	/* Minor 19. Certify a repeated strict binary recheck whose second
	 * argument is the index's runtime key. Use prepare_join for that key. */
	bool (*can_prepare_index_recheck) (const VexecKernelDecl *decl, int32 row_typmod,
									  int32 key_typmod);
	/* Minor 20. Replace a grouped projection with an equivalent expression
	 * that admits partial aggregation. Return the original aggregate OID
	 * for plan invalidation, or NULL to keep the expression. */
	Expr *(*partial_group_projection) (Expr *expr, Oid *original);
	/* Minor 21. Fuse outer(inner(left, right)). Return false from the
	 * evaluator to run the original expression in PostgreSQL's row order. */
	VexecBinaryFloat8 (*fuse_binary_float8) (const FuncExpr *outer, const FuncExpr *inner);
} VexecKernelPack;

/* Whether a pack has a member: it was built with a struct that long. */
#define VEXEC_KERNEL_PACK_HAS(pack, member) \
	((pack)->size >= offsetof(VexecKernelPack, member) + sizeof((pack)->member))

static inline const VexecRadiusJoin *
vexec_pack_radius(const VexecKernelPack *pack, bool distance)
{
	if (distance)
		return pack->minor >= 18 && VEXEC_KERNEL_PACK_HAS(pack, distance_join) ? pack->distance_join : NULL;
	return pack->minor >= 8 && VEXEC_KERNEL_PACK_HAS(pack, radius_join) ? pack->radius_join : NULL;
}

static inline const VexecDecodedOps *
vexec_pack_decoded(const VexecKernelPack *pack, const VexecKernelDecl *decl)
{
	if (pack->minor >= 13 && VEXEC_KERNEL_PACK_HAS(pack, decoded_for) && pack->decoded_for)
		return pack->decoded_for(decl);
	return pack->minor >= 10 && VEXEC_KERNEL_PACK_HAS(pack, decoded) ? pack->decoded : NULL;
}

/*
 * The registry the rendezvous variable points at.  Whichever module comes
 * first while the postmaster loads libraries makes it; it is never freed.
 * Its layout is fixed for the major version.
 */
typedef struct VexecKernelRegistry
{
	uint32		magic;
	int			npacks;
	const VexecKernelPack *packs[VEXEC_KERNELS_MAX];
} VexecKernelRegistry;

/* The registry, made if no module has made it yet. */
static inline VexecKernelRegistry *
vexec_kernel_registry(void)
{
	VexecKernelRegistry **rv;

	rv = (VexecKernelRegistry **) find_rendezvous_variable(VEXEC_KERNELS_RENDEZVOUS);
	if (*rv == NULL)
	{
		VexecKernelRegistry *reg;

		reg = (VexecKernelRegistry *)
			MemoryContextAllocZero(TopMemoryContext, sizeof(VexecKernelRegistry));
		reg->magic = VEXEC_KERNELS_MAGIC;
		*rv = reg;
	}
	else if ((*rv)->magic != VEXEC_KERNELS_MAGIC)
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("the rendezvous variable \"%s\" does not hold vexec's kernel registry",
						VEXEC_KERNELS_RENDEZVOUS)));
	return *rv;
}

/*
 * Register a pack, from its _PG_init.  Only while the postmaster preloads
 * libraries, as vexec_register_source() refuses otherwise: a backend that
 * loaded the pack later would bind calls its siblings do not.  A pack loaded
 * otherwise -- by a call of one of its SQL functions -- registers nothing,
 * so it tests whether it may (process_shared_preload_libraries_in_progress)
 * before calling this.  Each declaration is checked here, so that a pack's
 * mistake fails the server's start rather than a statement.
 */
static inline void
vexec_register_kernel_pack(const VexecKernelPack *pack)
{
	VexecKernelRegistry *reg;
	int			i;

	if (!process_shared_preload_libraries_in_progress)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("a vexec kernel pack can only be registered while \"shared_preload_libraries\" are loaded")));
	if (pack == NULL || pack->size < offsetof(VexecKernelPack, decls) + sizeof(pack->decls) ||
		pack->name == NULL || pack->extension == NULL || pack->versions == NULL ||
		pack->versions[0] == NULL || pack->ndecls < 0 ||
		(pack->ndecls > 0 && pack->decls == NULL))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("a vexec kernel pack must name itself, its extension, a version of it, and its declarations")));
	for (i = 0; i < 2; i++)
	{
		const VexecRadiusJoin *join = vexec_pack_radius(pack, i != 0);

		if (join && (!join->name || !join->type || !join->symbol || !join->library || !join->boxes))
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("incomplete radius join declaration in vexec kernel pack \"%s\"", pack->name)));
	}
	if (pack->minor >= 10 && VEXEC_KERNEL_PACK_HAS(pack, decoded) && pack->decoded &&
		(!pack->decoded->value_size || !pack->decoded->decode ||
		 !pack->decoded->supports || !pack->decoded->evaluate))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("incomplete decoded operations in vexec kernel pack \"%s\"", pack->name)));
	if (pack->minor >= 15 && VEXEC_KERNEL_PACK_HAS(pack, decoded_fields) && pack->decoded_fields &&
		(!pack->decoded_fields->fields || !pack->decoded_fields->decode))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("incomplete decoded field operations in vexec kernel pack \"%s\"", pack->name)));
	for (i = 0; i < pack->ndecls; i++)
	{
		const VexecKernelDecl *d = &pack->decls[i];
		int			a;
		bool		ok;

		ok = d->name != NULL && d->symbol != NULL && d->library != NULL &&
			d->nargs >= 0 && d->nargs <= FUNC_MAX_ARGS &&
			(d->nargs == 0 || d->argtypes != NULL) &&
			(d->kind == VEXEC_DECL_NEVER_RAISES ? d->fn == NULL :
			 (d->kind == VEXEC_DECL_CHECK || d->kind == VEXEC_DECL_PREFILTER) && d->fn != NULL);
		for (a = 0; ok && a < d->nargs; a++)
			ok = d->argtypes[a] != NULL;
		if (!ok)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("declaration %d of vexec kernel pack \"%s\" is malformed", i + 1, pack->name)));
	}

	reg = vexec_kernel_registry();
	for (i = 0; i < reg->npacks; i++)
		if (strcmp(reg->packs[i]->name, pack->name) == 0)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_OBJECT),
					 errmsg("a vexec kernel pack named \"%s\" is already registered", pack->name)));
	if (reg->npacks >= VEXEC_KERNELS_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("too many vexec kernel packs"),
				 errdetail("At most %d can be registered.", VEXEC_KERNELS_MAX)));
	reg->packs[reg->npacks++] = pack;
}

/* The registry, or NULL where no module has made it. */
static inline const VexecKernelRegistry *
vexec_find_kernel_registry(void)
{
	VexecKernelRegistry **rv;

	rv = (VexecKernelRegistry **) find_rendezvous_variable(VEXEC_KERNELS_RENDEZVOUS);
	if (*rv == NULL || (*rv)->magic != VEXEC_KERNELS_MAGIC)
		return NULL;
	return *rv;
}

#endif							/* VEXEC_KERNELS_H */
