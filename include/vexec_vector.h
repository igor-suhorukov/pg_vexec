/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_VECTOR_H
#define VEXEC_VECTOR_H

#include "fmgr.h"
#include "vexec_source.h"

/*
 * A LANGUAGE C function with SUPPORT vexec.vector_function exports a second
 * symbol, <SQL function's C symbol>_vexec_v1, returning a static descriptor.
 * Use VEXEC_VECTOR_FUNCTION below. All payload pointers refer to host memory.
 * Buffers and row selections are borrowed until the synchronous call returns.
 * Keeping a pointer or derived view after return is an error. Copy data
 * that must outlive the call, and complete asynchronous access before return.
 */
#define VEXEC_VECTOR_ABI_V1 1
#define VEXEC_VECTOR_ABI_V2 2

struct ArrowArray;
struct ArrowSchema;

typedef struct VexecVectorInput
{
	Oid			type;
	int32		typmod;
	Oid			collation;
	int			length;			/* physical rows, before optional indirection */
	const int  *row_index;		/* join output mapping, or NULL */
	VexecColumn column;			/* actual shape, buffers and encoding */
	const struct VexecVectorInput *children[2];	/* list elements or map keys/values */
	/* Optional synchronous Arrow C Data view of the physical storage. A
	 * constant has length one; row_index and the batch selection stay separate.
	 * False means the storage would require conversion. Release both
	 * descriptors before returning. The underlying buffers are read-only. */
	bool (*borrow_arrow) (const struct VexecVectorInput *, struct ArrowSchema *, struct ArrowArray *);
	const void *private_data;
} VexecVectorInput;

/* Arrow BinaryView/StringView, including the inline representation. */
typedef union VexecVectorView
{
	struct { int32 size; char data[12]; } inlined;
	struct { int32 size; char prefix[4]; int32 buffer_index; int32 offset; } ref;
	int64		align_dummy;
} VexecVectorView;

typedef struct VexecVectorBatch
{
	Oid			function;
	Oid			collation;
	int			nargs;
	const VexecVectorInput *args;
	int			nrows;			/* physical result capacity / logical input length */
	int			count;			/* selected rows, in original order */
	const int  *rows;			/* NULL for first .. first + count - 1 */
	int			first;
} VexecVectorBatch;

static inline int
vexec_vector_row(const VexecVectorBatch *batch, int i)
{
	return batch->rows ? batch->rows[i] : batch->first + i;
}

/* Resolve one logical row. NULL returns -1 without reading a dictionary code.
 * On success, read the returned slot from vexec_vector_values(input). */
static inline int
vexec_vector_slot(const VexecVectorInput *input, int row)
{
	const VexecColumn *c = &input->column;
	int			i = input->row_index ? input->row_index[row] : row;

	if (c->encoding == VEXEC_CONST)
		i = 0;
	if (c->validity && !(c->validity[i >> 6] & (UINT64CONST(1) << (i & 63))))
		return -1;
	return c->encoding == VEXEC_DICT ? c->codes[i] : i;
}

static inline const VexecColumn *
vexec_vector_values(const VexecVectorInput *input)
{
	return input->column.encoding == VEXEC_DICT ? input->column.dictionary : &input->column;
}

typedef struct VexecVectorOutput
{
	Oid			type;
	int32		typmod;
	uint8		layout;
	bool		arrow_values;
	int16		scale;
	int32		width;
	int32		stride;
	void	   *values;			/* final output slots, indexed by logical row */
	uint64	   *validity;		/* initially all NULL; mark each non-NULL answer */
	MemoryContext memory;		/* owner for by-reference PostgreSQL Datums */
	/* Reserve the single auxiliary byte buffer for VIEW or OFFSETS once. */
	char	   *(*reserve_bytes) (struct VexecVectorOutput *out, Size bytes);
	void	   *private_data;
} VexecVectorOutput;

static inline void
vexec_vector_valid(VexecVectorOutput *out, int row)
{
	out->validity[row >> 6] |= UINT64CONST(1) << (row & 63);
}

/* Only an ABI v2 scalar declaring VEXEC_VECTOR_SCALAR_ROW_REPLAY may
 * request individual rows. On true, write valid results for the remaining
 * selected rows. Variable-length offsets must still describe all slots.
 * Returning false or throwing discards the whole call as in v1. */
#define VEXEC_VECTOR_SCALAR_ROW_REPLAY 2U
/* Accept these physical inputs whenever available. A source can still
 * supply ordinary storage. STRUCT fields occupy children[0][0..width). */
#define VEXEC_VECTOR_INPUT_LIST   4U
#define VEXEC_VECTOR_INPUT_MAP    8U
#define VEXEC_VECTOR_INPUT_STRUCT 16U
typedef struct VexecSelectiveOutput
{
	VexecVectorOutput output;
	uint64 *redo;
} VexecSelectiveOutput;

static inline void
vexec_vector_replay(VexecVectorOutput *out, int row)
{
	uint64 *redo = ((VexecSelectiveOutput *) out)->redo;
	redo[row >> 6] |= UINT64CONST(1) << (row & 63);
}

typedef struct VexecVectorGroups
{
	int			count;
	const int  *ids;			/* selected ordinal -> group; NULL = one group */
	NullableDatum *states;		/* incoming and outgoing PostgreSQL STYPE values */
	MemoryContext memory;		/* allocate retained internal state here */
	FunctionCallInfo fcinfo;	/* context APIs only; row arguments are unavailable */
} VexecVectorGroups;

/* Return false to request PostgreSQL evaluation of the selected rows. A
 * transition that declines must leave all states, including pointees, intact.
 * Scalar callbacks may use ereport for data errors; vexec replays them in
 * demand order. Transitions run in aggregate context, in input order. */
/* Both the transition and its scalar fallback must be free of input-dependent
 * errors to set this flag. Independent transitions may then be batched together. */
#define VEXEC_VECTOR_TRANSITION_NEVER_RAISES 1U

typedef struct VexecVectorKernels
{
	bool (*scalar) (const VexecVectorBatch *batch, VexecVectorOutput *out);
	bool (*transition) (const VexecVectorBatch *batch, VexecVectorGroups *groups);
	uint32 flags;
} VexecVectorKernels;

typedef struct VexecVectorOps
{
	uint32		version;
	Size		size;
	VexecVectorKernels postgres;
	VexecVectorKernels arrow;
} VexecVectorOps;

#ifdef __cplusplus
#define VEXEC_VECTOR_LINKAGE extern "C"
#else
#define VEXEC_VECTOR_LINKAGE extern
#endif

#define VEXEC_COLUMN_FUNCTION(symbol, suffix, descriptor) \
	VEXEC_VECTOR_LINKAGE PGDLLEXPORT const VexecVectorOps *symbol##suffix(void); \
	PGDLLEXPORT const VexecVectorOps *symbol##suffix(void) { return &(descriptor); }

#define VEXEC_VECTOR_FUNCTION(symbol, descriptor) \
	VEXEC_COLUMN_FUNCTION(symbol, _vexec_v1, descriptor)

/* COMBINEFUNC uses transition with one partial-state column. Deserialized
 * internal states are borrowed Datum pointers. Own any state retained in a
 * group, including when the incoming state is the group's first value.
 * DESERIALFUNC uses scalar: bytea column -> INTERNALOID / VEXEC_DATUM
 * output. Allocate decoded objects in out->memory. It must be pure and
 * total, declining malformed/unsupported input for ordered scalar replay. */
#define VEXEC_COMBINE_FUNCTION(symbol, descriptor) \
	VEXEC_COLUMN_FUNCTION(symbol, _vexec_combine_v1, descriptor)
#define VEXEC_DESERIAL_FUNCTION(symbol, descriptor) \
	VEXEC_COLUMN_FUNCTION(symbol, _vexec_deserial_v1, descriptor)

/* A FINALFUNC companion borrows read-only group states. A strict finalizer
 * receives only non-NULL states in rows (NULL means all rows). Write each
 * answer to its original output slot. The callback must be pure and total.
 * Borrowed states, buffers and derived views must not escape the call. */
typedef struct VexecFinalBatch
{
	Oid function, state_type, collation;
	int nrows, count;
	const int *rows;
	const NullableDatum *states;
} VexecFinalBatch;
typedef void (*VexecFinalKernel)(const VexecFinalBatch *, VexecVectorOutput *);
typedef struct VexecFinalOps
{
	VexecFinalKernel postgres, arrow;
} VexecFinalOps;
#define VEXEC_STATE_OUTPUT_FUNCTION(symbol, suffix, descriptor) \
	VEXEC_VECTOR_LINKAGE PGDLLEXPORT const VexecFinalOps *symbol##suffix(void); \
	PGDLLEXPORT const VexecFinalOps *symbol##suffix(void) { return &(descriptor); }
#define VEXEC_FINAL_FUNCTION(symbol, descriptor) \
	VEXEC_STATE_OUTPUT_FUNCTION(symbol, _vexec_final_v1, descriptor)
/* SERIALFUNC uses the same read-only state handles and strict row selection
 * as FINALFUNC, writing PostgreSQL's serialized bytea in the output layout. */
#define VEXEC_SERIAL_FUNCTION(symbol, descriptor) \
	VEXEC_STATE_OUTPUT_FUNCTION(symbol, _vexec_serial_v1, descriptor)

#endif
