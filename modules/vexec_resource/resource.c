/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Single-node admission and explicit buffer accounting for pg_vexec.
 * Optional IPC callers can share the same local pools.
 */
#include "postgres.h"

#include "access/parallel.h"
#include "executor/executor.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "portability/instr_time.h"
#include "storage/condition_variable.h"
#include "storage/dsm_registry.h"
#include "storage/ipc.h"
#include "storage/spin.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"
#include "utils/wait_event.h"

#include "vexec_resource.h"
#include "cgroup.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(vexec_resource_status);
PG_FUNCTION_INFO_V1(vexec_resource_memory);
PG_FUNCTION_INFO_V1(vexec_resource_spills);
PG_FUNCTION_INFO_V1(vexec_resource_cgroups);

static const struct config_enum_entry pool_names[] = {
	{"default", 0, false},
	{"interactive", 1, false},
	{"batch", 2, false},
	{NULL, 0, false}
};

#define NPOOLS (lengthof(pool_names) - 1)

typedef struct Pool
{
	slock_t		mutex;
	ConditionVariable available;
	int			active;
	int			waiting;
	int64		rejected;
	int64		completed;
	int64		failed;
	int64		ipc_bytes;
	int64		reserved;
	int64		live;
	int64		peak;
	int64		denied;
	int64		allocated[VEXEC_BUFFER_KINDS];
	int64		spills[VEXEC_SPILL_KINDS];
} Pool;

typedef struct Ticket
{
	int			pool;
	uint64		limit;
	uint64		bytes;
	struct QueryBudget *query;
} Ticket;

typedef struct QueryBudget
{
	dlist_node	node;
	EState	   *estate;
	MemoryContextCallback cleanup;
	int			refs;			/* executor, exchange tickets and buffer contexts */
	int			pool;
	bool		admitted;
	bool		owns_slot;
	bool		failed;
	bool		auto_spill;
	int64		spill_threshold;
	int64		limit;
	int64		live;
} QueryBudget;

typedef struct BufferOwner
{
	MemoryContextCallback cleanup;
	MemoryContext context;
	QueryBudget *query;
	int64		bytes;
} BufferOwner;

/* The selected pool and per-call limits are superuser-controlled defaults
 * that can vary by login. Everyone in a pool shares its slot ceiling. */
static int	pool_id;
static VexecCgroup groups[NPOOLS];
static int	slots[NPOOLS];
static int	pool_kb[NPOOLS];
static int	max_memory_kb;
static bool auto_spill;
static int	spill_threshold_kb;
static int	max_shards;
static int	max_exchange_kb;
static int	queue_timeout_ms;
static Pool *pools;
static uint32 wait_event;
static int	owned[NPOOLS];
static int64 held[NPOOLS];
static int64 pending[NPOOLS];
static bool exiting;
static QueryDesc *managed_query;
static QueryBudget *current_budget;
static BufferOwner *last_owner;
static dlist_head budgets = DLIST_STATIC_INIT(budgets);
static int	waiting_for = -1;

static void
init_pools(void *ptr, void *arg)
{
	Pool	   *array = ptr;

	memset(array, 0, sizeof(Pool) * NPOOLS);
	for (int i = 0; i < NPOOLS; i++)
	{
		SpinLockInit(&array[i].mutex);
		ConditionVariableInit(&array[i].available);
	}
}

/* A FATAL exit can bypass ordinary error handling. The named DSM remains
 * attached until after before_shmem_exit callbacks. Never retain pointers
 * to reservations in query memory here. */
static void
backend_exit(int code, Datum arg)
{
	exiting = true;
	for (int i = 0; i < NPOOLS; i++)
	{
		Pool	   *p = &pools[i];

		if (!owned[i] && waiting_for != i && !held[i] && !pending[i])
			continue;
		SpinLockAcquire(&p->mutex);
		p->active -= owned[i];
		p->failed += owned[i];
		p->live -= held[i];
		p->reserved -= pending[i];
		if (waiting_for == i)
			p->waiting--;
		SpinLockRelease(&p->mutex);
		if (owned[i])
			ConditionVariableBroadcast(&p->available);
	}
}

static void
attach_pools(void)
{
	bool		found;
	Pool	   *array;

	if (pools)
		return;
	array = GetNamedDSMSegment("vexec_resource/pools_v3", sizeof(Pool) * NPOOLS,
							   init_pools, &found, NULL);
	wait_event = WaitEventExtensionNew("VexecResourceSlot");
	before_shmem_exit(backend_exit, (Datum) 0);
	pools = array;
}

static bool
try_slot(int id)
{
	Pool	   *p = &pools[id];
	bool		ok;

	SpinLockAcquire(&p->mutex);
	ok = slots[id] == 0 || p->active < slots[id];
	if (ok)
	{
		p->active++;
		owned[id]++;
	}
	SpinLockRelease(&p->mutex);
	return ok;
}

/* The condition is checked again after registering to avoid lost wakeups.
 * The deadline stays fixed across spurious wakes and config reloads. */
static bool
wait_slot(int id, int timeout_ms)
{
	Pool	   *p = &pools[id];
	instr_time	start;
	volatile bool admitted = false;

	INSTR_TIME_SET_CURRENT(start);
	SpinLockAcquire(&p->mutex);
	p->waiting++;
	waiting_for = id;
	SpinLockRelease(&p->mutex);
	PG_TRY();
	{
		ConditionVariablePrepareToSleep(&p->available);
		for (;;)
		{
			instr_time	now;
			long		remaining;

			INSTR_TIME_SET_CURRENT(now);
			INSTR_TIME_SUBTRACT(now, start);
			remaining = timeout_ms - (long) INSTR_TIME_GET_MILLISEC(now);
			if (remaining <= 0)
				break;
			if (try_slot(id))
			{
				admitted = true;
				break;
			}
			/* Periodically observe a higher ceiling after a reload. */
			ConditionVariableTimedSleep(&p->available, Min(remaining, 250L), wait_event);
		}
	}
	PG_FINALLY();
	{
		ConditionVariableCancelSleep();
		SpinLockAcquire(&p->mutex);
		p->waiting--;
		waiting_for = -1;
		SpinLockRelease(&p->mutex);
	}
	PG_END_TRY();
	return admitted;
}

static void
take_slot(int id, bool queue)
{
	Pool	   *p = &pools[id];

	if (try_slot(id) || (queue && queue_timeout_ms && !owned[id] &&
						 wait_slot(id, queue_timeout_ms)))
		return;
	SpinLockAcquire(&p->mutex);
	p->rejected++;
	SpinLockRelease(&p->mutex);
	ereport(ERROR,
			(errcode(ERRCODE_INSUFFICIENT_RESOURCES),
			 errmsg("no free slot in vexec resource pool \"%s\"", pool_names[id].name)));
}

static QueryBudget *query_budget(EState *estate, bool queue);

static void *
acquire_ticket(const VexecResourceRequest *request)
{
	int			id = current_budget ? current_budget->pool : pool_id;
	Ticket	   *ticket = palloc0_object(Ticket);
	Pool	   *p;

	attach_pools();
	p = &pools[id];
	ticket->pool = id;
	ticket->limit = (uint64) max_exchange_kb * 1024;
	if (max_shards && request->shards > max_shards)
	{
		SpinLockAcquire(&p->mutex);
		p->rejected++;
		SpinLockRelease(&p->mutex);
		ereport(ERROR,
				(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
				 errmsg("vexec resource shard limit exceeded (%d requested, %d allowed)",
						request->shards, max_shards)));
	}
	/* A FETCH may return with a ticket still held. Share admission only
	 * with its own executor, never another portal in this backend. The
	 * first instrumented operation may itself be a publisher or gather. */
	if (managed_query && managed_query->estate && !IsParallelWorker())
	{
		ticket->query = query_budget(managed_query->estate, request->kind == VEXEC_RESOURCE_GATHER);
		ticket->query->refs++;
	}
	else
	{
		if (groups[id].mask)
		{
			if (!managed_query)
				ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
								errmsg("vexec cgroup placement requires an executor scope")));
			vexec_cgroup_enter(&groups[id]);
		}
		take_slot(id, request->kind == VEXEC_RESOURCE_GATHER);
	}
	return ticket;
}

static uint64
remaining_ticket(void *reservation)
{
	Ticket	   *ticket = reservation;

	return ticket->limit ? ticket->limit - ticket->bytes : PG_UINT64_MAX;
}

static void
charge_ticket(void *reservation, uint64 bytes)
{
	Ticket	   *ticket = reservation;

	if (bytes > PG_INT64_MAX - ticket->bytes ||
		(ticket->limit && bytes > ticket->limit - ticket->bytes))
		ereport(ERROR,
				(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
				 errmsg("vexec resource IPC byte limit exceeded in pool \"%s\"",
						pool_names[ticket->pool].name)));
	ticket->bytes += bytes;
}

static void
return_slot(int id, bool success, bool shared_slot, int64 bytes)
{
	Pool	   *p = &pools[id];
	bool		wake;

	SpinLockAcquire(&p->mutex);
	if (!shared_slot)
	{
		Assert(owned[id] > 0 && p->active > 0);
		owned[id]--;
		p->active--;
		if (success)
			p->completed++;
		else
			p->failed++;
	}
	p->ipc_bytes += Min(bytes, PG_INT64_MAX - p->ipc_bytes);
	wake = !shared_slot && p->waiting > 0;
	SpinLockRelease(&p->mutex);
	if (wake)
		ConditionVariableBroadcast(&p->available);
}

static void
release_ticket(void *reservation, bool success)
{
	Ticket	   *ticket = reservation;
	QueryBudget *q = ticket->query;

	if (!exiting)
		return_slot(ticket->pool, success, q != NULL, ticket->bytes);
	if (q)
	{
		/* A PL/pgSQL exception block can catch an exchange failure
		 * and still finish the outer executor successfully. */
		q->failed |= !success;
		if (--q->refs == 0)
			pfree(q);
	}
}

static QueryBudget *
find_budget(EState *estate)
{
	dlist_iter	iter;

	if (estate)
		dlist_foreach(iter, &budgets)
		{
			QueryBudget *q = dlist_container(QueryBudget, node, iter.cur);

			if (q->estate == estate)
				return q;
		}
	return NULL;
}

/* ExecutorStart, successive portal fetches and ExecutorFinish visit the
 * same EState. Only enter the outermost scope. Plain PostgreSQL queries
 * never allocate a budget or attach DSM. */
static bool
enter_query(QueryDesc *query)
{
	QueryBudget *q;

	if (managed_query || exiting)
		return false;
	/* A resumed portal can execute entirely from existing buffers.
	 * Rejoin before returning control to the executor. On failure no
	 * scope has been published and the caller need not run leave(). */
	q = find_budget(query->estate);
	if (q && q->admitted && groups[q->pool].mask)
		vexec_cgroup_enter(&groups[q->pool]);
	current_budget = q;
	managed_query = query;
	return true;
}

static void
leave_query(void)
{
	managed_query = NULL;
	current_budget = NULL;
	vexec_cgroup_leave();
}

static void
forget_query(void *arg)
{
	QueryBudget *q = arg;

	if (current_budget == q)
		current_budget = NULL;
	dlist_delete(&q->node);
	if (q->owns_slot && !exiting)
		return_slot(q->pool, q->estate->es_finished && !q->failed, false, 0);
	q->estate = NULL;
	if (--q->refs == 0)
		pfree(q);
}

static QueryBudget *
query_budget(EState *estate, bool queue)
{
	QueryBudget *q = current_budget;

	if (!q)
	{
		attach_pools();
		/* A retained buffer can outlive the executor. Keep its budget
		 * until the last context releases its reference. */
		q = MemoryContextAllocZero(TopMemoryContext, sizeof(*q));
		q->estate = estate;
		q->refs = 1;
		q->pool = pool_id;
		q->limit = (int64) max_memory_kb * 1024;
		q->auto_spill = auto_spill;
		q->spill_threshold = (int64) spill_threshold_kb * 1024;
		q->cleanup.func = forget_query;
		q->cleanup.arg = q;
		MemoryContextRegisterResetCallback(estate->es_query_cxt, &q->cleanup);
		dlist_push_head(&budgets, &q->node);
		current_budget = q;
	}
	if (!q->admitted)
	{
		if (groups[q->pool].mask)
			vexec_cgroup_enter(&groups[q->pool]);
		/* A parallel worker runs under the leader's admission. Its
		 * allocations still compete for the shared pool byte limit. */
		if (!IsParallelWorker())
		{
			take_slot(q->pool, queue);
			q->owns_slot = true;
		}
		q->admitted = true;
	}
	return q;
}

static void
forget_buffers(void *arg)
{
	BufferOwner *owner = arg;
	QueryBudget *q = owner->query;
	int			id = q->pool;

	if (owner == last_owner)
		last_owner = NULL;
	if (!exiting)
	{
		Pool	   *p = &pools[id];

		SpinLockAcquire(&p->mutex);
		p->live -= owner->bytes;
		held[id] -= owner->bytes;
		SpinLockRelease(&p->mutex);
	}
	q->live -= owner->bytes;
	Assert(q->live >= 0);
	if (--q->refs == 0)
		pfree(q);
}

/* Coalesce adjacent allocations in the same context. Never put a
 * callback in a parent context or keep it across a reset. */
static BufferOwner *
buffer_owner(QueryBudget *q, MemoryContext context)
{
	BufferOwner *owner = last_owner;

	if (!owner || owner->context != context || owner->query != q)
	{
		owner = MemoryContextAllocZero(context, sizeof(*owner));
		owner->context = context;
		owner->query = q;
		owner->cleanup.func = forget_buffers;
		owner->cleanup.arg = owner;
		MemoryContextRegisterResetCallback(context, &owner->cleanup);
		q->refs++;
		last_owner = owner;
	}
	return owner;
}

static void *
allocate_buffer(MemoryContext context, Size size, Size alignment, int flags,
				VexecBufferKind kind)
{
	EState	   *estate = managed_query ? managed_query->estate : NULL;
	QueryBudget *q;
	BufferOwner *owner;
	int			id;
	Pool	   *p;
	int64		limit;
	int64		bytes = size;
	bool		query_full;
	void	   *ptr;

	if (!estate || (estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY))
		return alignment ? MemoryContextAllocAligned(context, size, alignment, flags) :
			MemoryContextAllocExtended(context, size, flags);
	if (size > MaxAllocHugeSize || (unsigned) kind >= VEXEC_BUFFER_KINDS)
		elog(ERROR, "invalid vexec buffer request");
	q = query_budget(estate, true);
	id = q->pool;
	p = &pools[id];
	limit = pool_kb[id] ? (int64) pool_kb[id] * 1024 : PG_INT64_MAX;
	owner = buffer_owner(q, context);
	query_full = q->limit && bytes > q->limit - q->live;

	/* Never hold the spinlock across a PostgreSQL allocator call. Include
	 * pending grants so concurrent backends cannot spend the same bytes. */
	SpinLockAcquire(&p->mutex);
	if (query_full || bytes > limit - p->live - p->reserved)
	{
		p->denied++;
		SpinLockRelease(&p->mutex);
		ereport(ERROR,
				(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
				 errmsg("vexec %s memory limit exceeded in pool \"%s\"",
						query_full ? "query" : "pool", pool_names[id].name),
				 errdetail("Requested " INT64_FORMAT " bytes with " INT64_FORMAT
						   " bytes live in this executor.", bytes, q->live)));
	}
	p->reserved += bytes;
	pending[id] += bytes;
	SpinLockRelease(&p->mutex);
	PG_TRY();
	{
		ptr = alignment ? MemoryContextAllocAligned(context, size, alignment, flags) :
			MemoryContextAllocExtended(context, size, flags);
	}
	PG_CATCH();
	{
		SpinLockAcquire(&p->mutex);
		p->reserved -= bytes;
		pending[id] -= bytes;
		SpinLockRelease(&p->mutex);
		PG_RE_THROW();
	}
	PG_END_TRY();
	SpinLockAcquire(&p->mutex);
	p->reserved -= bytes;
	pending[id] -= bytes;
	if (ptr)
	{
		held[id] += bytes;
		owner->bytes += bytes;
		q->live += bytes;
		p->live += bytes;
		p->peak = Max(p->peak, p->live);
		p->allocated[kind] += Min(bytes, PG_INT64_MAX - p->allocated[kind]);
	}
	SpinLockRelease(&p->mutex);
	return ptr;
}

/* This is a soft target for operators that already know how to spill.
 * Leave half the remaining capacity for input/output batches and other
 * operators. Do not change work_mem or retry arbitrary failed allocations. */
static Size
spill_limit(Size normal)
{
	EState	   *estate = managed_query ? managed_query->estate : NULL;
	QueryBudget *q;
	int64		target = normal;
	int64		remaining = PG_INT64_MAX;
	int			id;

	if (!estate || (estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY))
		return normal;
	q = query_budget(estate, true);
	if (!q->auto_spill)
		return normal;
	id = q->pool;
	if (q->spill_threshold)
		target = Min(target, q->spill_threshold);
	if (q->limit)
		remaining = q->limit - q->live;
	if (pool_kb[id])
	{
		Pool	   *p = &pools[id];
		int64		free_bytes;

		SpinLockAcquire(&p->mutex);
		free_bytes = (int64) pool_kb[id] * 1024 - p->reserved - p->live;
		SpinLockRelease(&p->mutex);
		remaining = Min(remaining, free_bytes);
	}
	return (Size) Max(INT64CONST(0), Min(target, remaining / 2));
}

static void
record_spill(VexecSpillKind kind)
{
	EState	   *estate = managed_query ? managed_query->estate : NULL;
	QueryBudget *q;
	Pool	   *p;

	if (!estate || (estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY) ||
		(unsigned) kind >= VEXEC_SPILL_KINDS)
		return;
	q = query_budget(estate, true);
	p = &pools[q->pool];
	SpinLockAcquire(&p->mutex);
	if (p->spills[kind] < PG_INT64_MAX)
		p->spills[kind]++;
	SpinLockRelease(&p->mutex);
}

static const VexecLocalResources local_resources = {
	.size = sizeof(VexecLocalResources),
	.name = "vexec_resource",
	.enter = enter_query,
	.leave = leave_query,
	.allocate = allocate_buffer,
	.spill_limit = spill_limit,
	.spilled = record_spill
};

static const VexecResourceProvider provider = {
	.size = sizeof(VexecResourceProvider),
	.name = "vexec_resource",
	.acquire = acquire_ticket,
	.charge = charge_ticket,
	.release = release_ticket,
	.remaining = remaining_ticket
};

void
_PG_init(void)
{
	if (!process_shared_preload_libraries_in_progress)
		elog(ERROR, "vexec_resource must be in shared_preload_libraries");

	vexec_cgroup_init();
	for (int i = 0; i < NPOOLS; i++)
	{
		vexec_cgroup_pool_init(&groups[i], pool_names[i].name);
		DefineCustomIntVariable(psprintf("vexec_resource.%s_slots", pool_names[i].name),
								"Concurrent admissions in this pool (zero is unlimited).",
								NULL, &slots[i], 0, 0, INT_MAX, PGC_SIGHUP, 0,
								NULL, NULL, NULL);
		DefineCustomIntVariable(psprintf("vexec_resource.%s_memory_kb", pool_names[i].name),
								"Live buffer capacity in this pool (zero is unlimited).",
								NULL, &pool_kb[i], 0, 0, INT_MAX, PGC_SIGHUP, GUC_UNIT_KB,
								NULL, NULL, NULL);
	}

	DefineCustomEnumVariable("vexec_resource.pool", "Pool used for managed work.",
							 NULL, &pool_id, 0, pool_names, PGC_SUSET, 0,
							 NULL, NULL, NULL);
	DefineCustomIntVariable("vexec_resource.max_memory_kb", "Live buffer capacity per executor.",
							NULL, &max_memory_kb, 0, 0, INT_MAX, PGC_SUSET, GUC_UNIT_KB,
							NULL, NULL, NULL);
	DefineCustomBoolVariable("vexec_resource.auto_spill", "Reduce spill thresholds under memory pressure.",
							 NULL, &auto_spill, true, PGC_SUSET, 0, NULL, NULL, NULL);
	DefineCustomIntVariable("vexec_resource.spill_threshold_kb", "Additional per-operator spill target (zero for automatic).",
							NULL, &spill_threshold_kb, 0, 0, INT_MAX, PGC_SUSET, GUC_UNIT_KB,
							NULL, NULL, NULL);
	DefineCustomIntVariable("vexec_resource.max_shards", "Maximum shard fan-out per gather.",
							NULL, &max_shards, 0, 0, 1024, PGC_SUSET, 0, NULL, NULL, NULL);
	DefineCustomIntVariable("vexec_resource.max_exchange_kb", "Maximum IPC payload per call.",
							NULL, &max_exchange_kb, 0, 0, INT_MAX, PGC_SUSET, GUC_UNIT_KB,
							NULL, NULL, NULL);
	DefineCustomIntVariable("vexec_resource.queue_timeout_ms", "Maximum admission wait.",
							NULL, &queue_timeout_ms, 0, 0, 60000, PGC_SUSET, GUC_UNIT_MS,
							NULL, NULL, NULL);
	MarkGUCPrefixReserved("vexec_resource");
	vexec_local_resource_publish(&local_resources);
	vexec_resource_publish(&provider);
}

Datum
vexec_resource_cgroups(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	for (int i = 0; i < NPOOLS; i++)
	{
		int64		stats[4] = {-1, -1, -1, -1};
		Datum		values[6];
		bool		nulls[6] = {false};

		vexec_cgroup_stats(&groups[i], stats);
		values[0] = CStringGetTextDatum(groups[i].name);
		values[1] = CStringGetTextDatum(groups[i].controllers);
		for (int j = 0; j < lengthof(stats); j++)
		{
			nulls[2 + j] = stats[j] < 0;
			values[2 + j] = Int64GetDatum(stats[j]);
		}
		tuplestore_putvalues(rs->setResult, rs->setDesc, values, nulls);
	}
	return (Datum) 0;
}

Datum
vexec_resource_status(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	attach_pools();
	for (int i = 0; i < NPOOLS; i++)
	{
		Pool	   *p = &pools[i];
		Datum		values[8];
		bool		nulls[8] = {false};
		int			active;
		int			waiting;
		int64		rejected;
		int64		completed;
		int64		failed;
		int64		bytes;

		SpinLockAcquire(&p->mutex);
		active = p->active;
		waiting = p->waiting;
		rejected = p->rejected;
		completed = p->completed;
		failed = p->failed;
		bytes = p->ipc_bytes;
		SpinLockRelease(&p->mutex);

		values[0] = CStringGetTextDatum(pool_names[i].name);
		values[1] = Int32GetDatum(slots[i]);
		values[2] = Int32GetDatum(active);
		values[3] = Int32GetDatum(waiting);
		values[4] = Int64GetDatum(rejected);
		values[5] = Int64GetDatum(completed);
		values[6] = Int64GetDatum(failed);
		values[7] = Int64GetDatum(bytes);
		tuplestore_putvalues(rs->setResult, rs->setDesc, values, nulls);
	}
	return (Datum) 0;
}

Datum
vexec_resource_memory(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	attach_pools();
	for (int i = 0; i < NPOOLS; i++)
	{
		Pool	   *p = &pools[i];
		Datum		values[6 + VEXEC_BUFFER_KINDS];
		bool		nulls[6 + VEXEC_BUFFER_KINDS] = {false};
		int64		stats[4 + VEXEC_BUFFER_KINDS];

		SpinLockAcquire(&p->mutex);
		stats[0] = p->reserved;
		stats[1] = p->live;
		stats[2] = p->peak;
		stats[3] = p->denied;
		memcpy(&stats[4], p->allocated, sizeof(p->allocated));
		SpinLockRelease(&p->mutex);

		values[0] = CStringGetTextDatum(pool_names[i].name);
		values[1] = Int64GetDatum((int64) pool_kb[i] * 1024);
		for (int j = 0; j < lengthof(stats); j++)
			values[2 + j] = Int64GetDatum(stats[j]);
		tuplestore_putvalues(rs->setResult, rs->setDesc, values, nulls);
	}
	return (Datum) 0;
}

Datum
vexec_resource_spills(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rs = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	attach_pools();
	for (int i = 0; i < NPOOLS; i++)
	{
		Pool	   *p = &pools[i];
		Datum		values[1 + VEXEC_SPILL_KINDS];
		bool		nulls[1 + VEXEC_SPILL_KINDS] = {false};
		int64		stats[VEXEC_SPILL_KINDS];

		SpinLockAcquire(&p->mutex);
		memcpy(stats, p->spills, sizeof(stats));
		SpinLockRelease(&p->mutex);

		values[0] = CStringGetTextDatum(pool_names[i].name);
		for (int j = 0; j < lengthof(stats); j++)
			values[j + 1] = Int64GetDatum(stats[j]);
		tuplestore_putvalues(rs->setResult, rs->setDesc, values, nulls);
	}
	return (Datum) 0;
}
