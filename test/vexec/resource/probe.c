/* SPDX-License-Identifier: Apache-2.0 */
/* Installed-header consumer. Retain exactly n bytes in the expression
 * context so that a suspended portal keeps its allocation across FETCH. */
#include "postgres.h"
#include "utils/memutils.h"
#include "vexec_resource.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(resource_probe);

Datum
resource_probe(PG_FUNCTION_ARGS)
{
	int32		n = PG_GETARG_INT32(0);
	MemoryContext context = fcinfo->flinfo->fn_mcxt;
	void	   *ptr;

	/* A non-huge allocation larger than MaxAllocSize must fail inside
	 * the allocator, after reservation and before confirmation. */
	if (n == -1)
	{
		(void) vexec_buffer_alloc(context, MaxAllocSize + 1, 0, 0, VEXEC_BUFFER_BATCH);
		elog(ERROR, "invalid allocation unexpectedly succeeded");
	}
	if (n < 0 || n > 1024 * 1024)
		elog(ERROR, "invalid probe size");
	ptr = vexec_buffer_alloc(context, n, 64, MCXT_ALLOC_ZERO, VEXEC_BUFFER_BATCH);
	if ((uintptr_t) ptr % 64 || (n && ((char *) ptr)[n - 1] != 0))
		elog(ERROR, "incorrect alignment or initialization");
	PG_RETURN_INT32(n);
}

/* A standalone replacement needs only the local API. */
PG_FUNCTION_INFO_V1(resource_probe_install);
static bool active;

static bool
probe_enter(struct QueryDesc *query)
{
	if (active)
		return false;
	active = true;
	return true;
}

static void
probe_leave(void)
{
	active = false;
}

static void *
probe_alloc(MemoryContext context, Size size, Size alignment, int flags,
			VexecBufferKind kind)
{
	if (active && size > 1024)
		ereport(ERROR,
				(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
				 errmsg("probe buffer too large")));
	return alignment ? MemoryContextAllocAligned(context, size, alignment, flags) :
		MemoryContextAllocExtended(context, size, flags);
}

Datum
resource_probe_install(PG_FUNCTION_ARGS)
{
	static const VexecLocalResources provider = {
		/* Advertise only the 0.2 prefix to exercise compatibility. */
		.size = offsetof(VexecLocalResources, spill_limit),
		.name = "resource_probe",
		.enter = probe_enter,
		.leave = probe_leave,
		.allocate = probe_alloc
	};

	vexec_local_resource_publish(&provider);
	PG_RETURN_VOID();
}
