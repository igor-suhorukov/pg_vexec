/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_RESOURCE_H
#define VEXEC_RESOURCE_H

#include "fmgr.h"
#include "utils/palloc.h"

struct QueryDesc;

/* Independent, backend-local policy for pg_vexec and optional adapters. */
#define VEXEC_LOCAL_RESOURCE_RENDEZVOUS "vexec/local_resource_v1"

/* Only context-owned buffers. No individual pfree or repalloc. */
typedef enum VexecBufferKind
{
	VEXEC_BUFFER_BATCH,
	VEXEC_BUFFER_ARENA,
	VEXEC_BUFFER_PARQUET,
	VEXEC_BUFFER_DUCKDB,
	VEXEC_BUFFER_ML,
	VEXEC_BUFFER_KINDS
} VexecBufferKind;

typedef enum VexecSpillKind
{
	VEXEC_SPILL_SORT,
	VEXEC_SPILL_AGG_FILE,
	VEXEC_SPILL_JOIN_FILE,
	VEXEC_SPILL_WINDOW_FILE,
	VEXEC_SPILL_WINDOW_STORE,
	VEXEC_SPILL_KINDS
} VexecSpillKind;

typedef struct VexecLocalResources
{
	Size		size;
	const char *name;
	/* Return true for a new scope. Nested executor calls inherit it. */
	bool		(*enter) (struct QueryDesc *query);
	void		(*leave) (void);
	/* Reserve before calling the PostgreSQL allocator. A zero alignment
	 * means the caller only requires ordinary PostgreSQL alignment. */
	void	   *(*allocate) (MemoryContext context, Size size, Size alignment,
							 int flags, VexecBufferKind kind);
	/* Optional since 0.3. Limits in bytes, reported at operator-safe
	 * boundaries. A provider can reduce an operator's ordinary limit. */
	Size		(*spill_limit) (Size normal);
	void		(*spilled) (VexecSpillKind kind);
} VexecLocalResources;

static inline const VexecLocalResources **
vexec_local_resource_slot(void)
{
	static const VexecLocalResources **slot;

	if (unlikely(!slot))
		slot = (const VexecLocalResources **)
			find_rendezvous_variable(VEXEC_LOCAL_RESOURCE_RENDEZVOUS);
	return slot;
}

static inline const VexecLocalResources *
vexec_local_resources(void)
{
	return *vexec_local_resource_slot();
}

#define VEXEC_LOCAL_HAS(p, member) \
	((p) && (p)->size >= offsetof(VexecLocalResources, member) + sizeof((p)->member) && (p)->member)

static inline Size
vexec_spill_limit(Size normal)
{
	const VexecLocalResources *p = vexec_local_resources();
	Size		target;

	if (!VEXEC_LOCAL_HAS(p, spill_limit))
		return normal;
	target = p->spill_limit(normal);
	/* PostgreSQL tuplesort's minimum work area is 64 KiB. */
	return Min(normal, Max(target, (Size) 64 * 1024));
}

static inline int
vexec_spill_kb(int normal_kb)
{
	return (int) (vexec_spill_limit((Size) normal_kb * 1024) / 1024);
}

static inline void
vexec_report_spill(VexecSpillKind kind)
{
	const VexecLocalResources *p = vexec_local_resources();

	if (VEXEC_LOCAL_HAS(p, spilled))
		p->spilled(kind);
}

static inline void
vexec_local_resource_publish(const VexecLocalResources *local)
{
	const VexecLocalResources **slot = vexec_local_resource_slot();

	if (!local || local->size < offsetof(VexecLocalResources, allocate) +
		sizeof(local->allocate) || !local->name || !local->enter ||
		!local->leave || !local->allocate)
		elog(ERROR, "invalid vexec local resource provider");
	if (*slot && *slot != local)
		elog(ERROR, "vexec local resource provider %s is already installed", (*slot)->name);
	*slot = local;
}

static inline void *
vexec_buffer_alloc(MemoryContext context, Size size, Size alignment, int flags,
				   VexecBufferKind kind)
{
	const VexecLocalResources *local = vexec_local_resources();

	if (local)
		return local->allocate(context, size, alignment, flags, kind);
	if (alignment)
		return MemoryContextAllocAligned(context, size, alignment, flags);
	return MemoryContextAllocExtended(context, size, flags);
}

/* Optional call admission and IPC quotas, compatible with 0.1. */
/*
 * One trusted provider per backend, published from _PG_init. The descriptor
 * has static lifetime. Extend v1 by appending optional members after release.
 * A change in semantics requires a new rendezvous name.
 */
#define VEXEC_RESOURCE_RENDEZVOUS "vexec/resource_v1"

typedef enum VexecResourceKind
{
	VEXEC_RESOURCE_GATHER,
	VEXEC_RESOURCE_PACK
} VexecResourceKind;

typedef struct VexecResourceRequest
{
	VexecResourceKind kind;
	const char *dataset;		/* borrowed, never an authorization identity */
	int			shards;			/* one on an individual sender */
	Oid			userid;			/* local effective role */
	Oid			database;
} VexecResourceRequest;

typedef struct VexecResourceProvider
{
	Size		size;
	const char *name;
	/* Return an opaque reservation or ERROR without leaving a slot held.
	 * The consumer releases it on success and ERROR. Providers with shared
	 * state must also arrange cleanup at backend exit. */
	void	   *(*acquire) (const VexecResourceRequest *request);
	/* Incremental bytes of IPC metadata and body. May ERROR. */
	void		(*charge) (void *reservation, uint64 bytes);
	/* Must never throw or perform blocking I/O, including on error paths. */
	void		(*release) (void *reservation, bool success);
	/* Optional. Uncommitted IPC credit on this private ticket. A caller
	 * may divide it among non-overlapping producers until the next charge.
	 * PG_UINT64_MAX denotes an unlimited ticket. */
	uint64		(*remaining) (void *reservation);
} VexecResourceProvider;

#define VEXEC_RESOURCE_HAS_REMAINING(p) \
	((p) && (p)->size >= offsetof(VexecResourceProvider, remaining) + sizeof((p)->remaining) && \
	 (p)->remaining)

static inline const VexecResourceProvider **
vexec_resource_slot(void)
{
	static const VexecResourceProvider **slot;

	if (unlikely(!slot))
		slot = (const VexecResourceProvider **)
			find_rendezvous_variable(VEXEC_RESOURCE_RENDEZVOUS);
	return slot;
}

static inline void
vexec_resource_publish(const VexecResourceProvider *provider)
{
	const VexecResourceProvider **slot = vexec_resource_slot();

	if (!provider || provider->size < offsetof(VexecResourceProvider, release) +
		sizeof(provider->release) || !provider->name ||
		!provider->acquire || !provider->charge || !provider->release)
		elog(ERROR, "invalid vexec resource provider");
	if (*slot && *slot != provider)
		elog(ERROR, "vexec resource provider %s is already installed", (*slot)->name);
	*slot = provider;
}

#endif							/* VEXEC_RESOURCE_H */
