/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include "access/amapi.h"
#include "access/multixact.h"
#include "access/sysattr.h"
#include "access/genam.h"
#include "access/xact.h"
#include "catalog/storage.h"
#include "catalog/storage_xlog.h"
#include "executor/executor.h"
#include "storage/lmgr.h"
#include "storage/predicate.h"
#include "storage/smgr.h"
#include "utils/snapmgr.h"
#include "catalog/index.h"
#include "commands/vacuum.h"
#include "commands/progress.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/timestamp.h"
#include "utils/tuplesort.h"

#include "vd.h"

PG_MODULE_MAGIC_EXT(.name = "vexec_duckdb", .version = "1.0");

static bool preloaded;
TupleTableSlotOps vd_slot_ops;

/* ANALYZE sorts sampled heap tuples by TID to recover physical row order. */
static HeapTuple
vd_copy_heap_tuple(TupleTableSlot *slot)
{
	HeapTuple	tuple = TTSOpsVirtual.copy_heap_tuple(slot);

	tuple->t_self = slot->tts_tid;
	tuple->t_tableOid = slot->tts_tableOid;
	return tuple;
}

void
vd_slot_writer(TupleTableSlot *slot, TransactionId xmin, TransactionId raw_xmin,
			   CommandId cmin)
{
	if (slot->tts_ops == &vd_slot_ops)
	{
		VDSlot *vd = (VDSlot *) slot;

		vd->xmin = xmin;
		vd->raw_xmin = raw_xmin;
		vd->cmin = cmin;
	}
}

static void
slot_clear(TupleTableSlot *slot)
{
	vd_slot_writer(slot, InvalidTransactionId, InvalidTransactionId, InvalidCommandId);
	TTSOpsVirtual.clear(slot);
}

static bool
slot_current_xact(TupleTableSlot *slot)
{
	return TransactionIdIsCurrentTransactionId(((VDSlot *) slot)->xmin);
}

static Datum
slot_sysattr(TupleTableSlot *slot, int attnum, bool *isnull)
{
	VDSlot *vd = (VDSlot *) slot;

	*isnull = false;
	switch (attnum)
	{
		case MinTransactionIdAttributeNumber:
			return TransactionIdGetDatum(vd->raw_xmin);
		case MinCommandIdAttributeNumber:
			return CommandIdGetDatum(vd->cmin);
		case MaxTransactionIdAttributeNumber:
		case MaxCommandIdAttributeNumber:
			{
				TransactionId xmax = InvalidTransactionId;
				CommandId cmax = vd->cmin;
				Relation rel = RelationIdGetRelation(slot->tts_tableOid);

				if (RelationIsValid(rel))
				{
					if (!vd_deleted(rel, vd_rowid(&slot->tts_tid), SnapshotSelf, NULL, &xmax, &cmax))
						xmax = vd_row_lock_owner(rel, &slot->tts_tid);
					RelationClose(rel);
				}
				return attnum == MaxTransactionIdAttributeNumber ?
					TransactionIdGetDatum(xmax) : CommandIdGetDatum(cmax);
			}
		default:
			elog(ERROR, "unknown vexec_duckdb system attribute %d", attnum);
	}
	pg_unreachable();
}

void
_PG_init(void)
{
	if (process_shared_preload_libraries_in_progress)
	{
		vd_slot_ops = TTSOpsVirtual;
		vd_slot_ops.base_slot_size = sizeof(VDSlot);
		vd_slot_ops.copy_heap_tuple = vd_copy_heap_tuple;
		vd_slot_ops.clear = slot_clear;
		vd_slot_ops.getsysattr = slot_sysattr;
		vd_slot_ops.is_current_xact_tuple = slot_current_xact;
		vd_storage_init();
		vd_scan_init();
		vd_brin_init();
		preloaded = true;
	}
}

PG_FUNCTION_INFO_V1(vexec_duckdb_handler);

Datum
vexec_duckdb_handler(PG_FUNCTION_ARGS)
{
	if (!preloaded)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("add vexec_duckdb to shared_preload_libraries and restart")));
	PG_RETURN_POINTER(&vd_am);
}

static const TupleTableSlotOps *
slot_callbacks(Relation rel)
{
	return &vd_slot_ops;
}

static void
new_locator(Relation rel, const RelFileLocator *loc, char persistence,
			TransactionId *frozen, MultiXactId *multi)
{
	TupleDesc	desc = RelationGetDescr(rel);
	SMgrRelation smgr;

	if (persistence == RELPERSISTENCE_UNLOGGED)
		vd_check_unlogged();
	if (persistence == RELPERSISTENCE_TEMP)
		vd_temp_cleanup_hook();
	for (int i = 0; i < desc->natts; i++)
		(void) vd_type(TupleDescAttr(desc, i));
	*frozen = InvalidTransactionId;
	*multi = InvalidMultiXactId;
	if (rel->rd_locator.relNumber != loc->relNumber)
	{
		vd_truncate(rel);
		vd_forget_location(rel);
	}
	vd_new_location(rel, loc);
	/* PostgreSQL owns the reservation fork's lifecycle. DuckDB owns data. */
	smgr = RelationCreateStorage(*loc, persistence, true);
	if (persistence == RELPERSISTENCE_UNLOGGED)
	{
		/* Recovery restores the empty reservation fork and the unlogged
		 * manifests together with the table's unlogged PostgreSQL indexes. */
		smgrcreate(smgr, INIT_FORKNUM, false);
		log_smgrcreate(loc, INIT_FORKNUM);
	}
	smgrclose(smgr);
}

static uint64
relation_size(Relation rel, ForkNumber fork)
{
	if (fork != MAIN_FORKNUM && fork != InvalidForkNumber)
		return 0;
	{
		VDList list = vd_list(rel, NULL);
		int64 blocks = (list.end + MaxHeapTuplesPerPage - 1) / MaxHeapTuplesPerPage;

		return fork == MAIN_FORKNUM ? Max(blocks, (int64) vd_reserved_blocks(rel)) * BLCKSZ : list.bytes;
	}
}

static void
estimate_size(Relation rel, int32 *widths, BlockNumber *pages, double *tuples, double *allvis)
{
	VDList		l = vd_list(rel, NULL);

	*pages = Min(Max((l.end + MaxHeapTuplesPerPage - 1) / MaxHeapTuplesPerPage,
					 (int64) vd_reserved_blocks(rel)), (int64) MaxBlockNumber);
	*tuples = Max(l.rows - l.ndead, 0);
	*allvis = 0;
}

static bool
vacuum_dead(ItemPointer tid, void *state)
{
	VDList *list = state;
	ItemPointerData target = *tid;
	int64 row = vd_rowid(tid);

	/* No writer can run during this vacuum. Gaps arise from aborted or
	 * unused TID reservations and never identify a future row. Follow only
	 * HOT links old enough that no snapshot needs their predecessor. */
	if (row >= 0)
	{
		row = vd_hot_latest(list, row);
		vd_tid(&target, row);
	}
	return !vd_list_contains(list, &target) || vd_dead(list, row);
}

static void
vacuum_indexes(Relation rel, const VacuumParams *params, BufferAccessStrategy strategy,
			   double rows)
{
	Relation *indexes;
	int nindexes;
	VDList list = vd_list(rel, SnapshotSelf);

	vd_read_removable(rel, &list);
	vac_open_indexes(rel, RowExclusiveLock, &nindexes, &indexes);
	for (int i = 0; i < nindexes; i++)
	{
		IndexVacuumInfo info = {0};
		IndexBulkDeleteResult *stats = NULL;

		info.index = indexes[i];
		info.heaprel = rel;
		info.estimated_count = true;
		info.message_level = DEBUG2;
		info.num_heap_tuples = rows;
		info.strategy = strategy;
		if (params->index_cleanup != VACOPTVALUE_DISABLED)
			stats = index_bulk_delete(&info, NULL, vacuum_dead, &list);
		stats = index_vacuum_cleanup(&info, stats);
		if (stats)
			pfree(stats);
	}
	vac_close_indexes(nindexes, indexes, NoLock);
}

static void
vacuum_table(Relation rel, const VacuumParams *params, BufferAccessStrategy strategy)
{
	TimestampTz start = GetCurrentTimestamp();
	BlockNumber pages;
	double		rows;
	double		allvis;

	vd_lock_writer(rel, true);
	estimate_size(rel, NULL, &pages, &rows, &allvis);
	if (rel->rd_rel->relhasindex)
		vacuum_indexes(rel, params, strategy, rows);
	if (params->truncate != VACOPTVALUE_DISABLED)
		vd_reclaim_dead_files(rel);
	vac_update_relstats(rel, pages, rows, 0, 0, rel->rd_rel->relhasindex, InvalidTransactionId,
						InvalidMultiXactId, NULL, NULL, false);
	pgstat_report_vacuum(rel, rows, 0, start);
}

static bool
needs_toast(Relation rel)
{
	return false;
}

static void
latest_tid(TableScanDesc scan, ItemPointer tid)
{
	int64 next;

	while (vd_deleted(scan->rs_rd, vd_rowid(tid), scan->rs_snapshot,
					  &next, NULL, NULL) && next >= 0)
		vd_tid(tid, next);
}

pg_noreturn static void
unsupported(const char *op)
{
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("%s is not supported on a vexec_duckdb table", op)));
}

typedef struct VDIndexFetch
{
	IndexFetchTableData base;
	ItemPointerData next;
} VDIndexFetch;

static IndexFetchTableData *
index_begin(Relation rel, uint32 flags)
{
	VDIndexFetch *data = palloc0(sizeof(VDIndexFetch));

	data->base.rel = rel;
	data->base.flags = flags;
	return &data->base;
}

static void
index_reset(IndexFetchTableData *data)
{
}

static void
index_end(IndexFetchTableData *data)
{
	pfree(data);
}

static bool
index_fetch(IndexFetchTableData *data, ItemPointer tid, Snapshot snap, TupleTableSlot *slot,
			bool *again, bool *dead)
{
	VDIndexFetch *fetch = (VDIndexFetch *) data;
	bool continued = *again;
	ItemPointerData key = continued ? fetch->next : *tid;
	bool found;

	if (dead)
		*dead = false;
	found = vd_fetch_index(data->rel, &key, snap, slot, &fetch->next, again);
	if (found)
		*tid = slot->tts_tid;
	else if (dead && !continued && !*again)
		*dead = vd_aborted_index_tid(data->rel, &key);
	return found;
}

static TransactionId
index_delete(Relation rel, TM_IndexDeleteOp *op)
{
	/* No speculative deletion: immutable old versions remain available
	 * until a later VACUUM can determine that no snapshot needs them. */
	if (op->bottomup)
		op->ndeltids = 0;
	return InvalidTransactionId;
}

static double
build_index(Relation rel, Relation idx, IndexInfo *info, bool sync, bool visible, bool progress,
			BlockNumber first, BlockNumber count, IndexBuildCallback callback, void *state,
			TableScanDesc scan)
{
	EState *estate = CreateExecutorState();
	ExprContext *econtext = GetPerTupleExprContext(estate);
	TupleTableSlot *slot = table_slot_create(rel, NULL);
	ExprState *predicate = ExecPrepareQual(info->ii_Predicate, estate);
	Datum values[INDEX_MAX_KEYS];
	bool nulls[INDEX_MAX_KEYS];
	double rows = 0;
	bool own_scan = scan == NULL;
	Snapshot snapshot = NULL;
	ItemPointerData root;

	if (!IsParallelWorker())
	{
		VDList list;

		vd_lock_writer(rel, true);

		vd_bulk_end(rel, 0);
		list = vd_list(rel, SnapshotSelf);
		/* Ensure that even a rolled-back indexed insertion cannot cause
		 * a future row to inherit the same index TID. */
		vd_reserve_blocks(rel, (list.end + MaxHeapTuplesPerPage - 1) / MaxHeapTuplesPerPage);
		/* A concurrent build reads its MVCC snapshot while writers append
		 * newer row versions. Keep the lock during any-visible (BRIN)
		 * summarization, where the callback consumes all current versions. */
		if (!visible)
			vd_unlock_writer(rel);
	}
	if (own_scan)
	{
		snapshot = info->ii_Concurrent ? RegisterSnapshot(GetTransactionSnapshot()) : SnapshotAny;
		scan = table_beginscan(rel, snapshot, 0, NULL, 0);
	}
	if (first != 0 || count != InvalidBlockNumber)
	{
		int64 start = (int64) first * MaxHeapTuplesPerPage;
		int64 end = count == InvalidBlockNumber ? PG_INT64_MAX :
			((int64) first + count) * MaxHeapTuplesPerPage;

		/* BRIN summarizes one logical block range at a time. Seek to
		 * its first row instead of decoding every row in the relation. */
		vd_set_scan_range(scan, start, end);
	}
	/* Older snapshots may see a different value of a column that was
	 * not indexed at the time of a HOT update. Core handles index
	 * visibility for such broken chains, including concurrent builds. */
	if (vd_scan_has_hot(scan))
		info->ii_BrokenHotChain = true;
	econtext->ecxt_scantuple = slot;
	while (vd_next_index_slot(scan, slot, &root, info->ii_Summarizing))
	{
		bool alive = !vd_scan_row_dead(scan, &slot->tts_tid);

		CHECK_FOR_INTERRUPTS();
		ResetExprContext(econtext);
		if (predicate && !ExecQual(predicate, econtext))
			continue;
		FormIndexDatum(info, slot, estate, values, nulls);
		callback(idx, &root, values, nulls, alive, state);
		if (alive)
			rows++;
	}
	/* The index build owns the supplied parallel scan as well. Its end
	 * callback releases the temporary snapshot registered by core. */
	table_endscan(scan);
	if (own_scan && snapshot != SnapshotAny)
		UnregisterSnapshot(snapshot);
	ExecDropSingleTupleTableSlot(slot);
	FreeExecutorState(estate);
	info->ii_ExpressionsState = NIL;
	info->ii_PredicateState = NULL;
	return rows;
}

static void
vd_validate_index(Relation rel, Relation idx, IndexInfo *info, Snapshot snap, ValidateIndexState *state)
{
	EState *estate = CreateExecutorState();
	ExprContext *econtext = GetPerTupleExprContext(estate);
	TupleTableSlot *slot = table_slot_create(rel, NULL);
	ExprState *predicate = ExecPrepareQual(info->ii_Predicate, estate);
	Datum values[INDEX_MAX_KEYS];
	bool nulls[INDEX_MAX_KEYS];
	TableScanDesc scan = table_beginscan(rel, snap, 0, NULL, 0);
	int64 indexed_tid = -1;
	bool exhausted = false;
	ItemPointerData root;

	econtext->ecxt_scantuple = slot;
	/* Index scans visit roots in increasing logical TID order, even when
	 * a HOT successor lies in a later file. Merge the visible root stream
	 * with the sorted index TIDs supplied by core. */
	while (vd_next_index_slot(scan, slot, &root, false))
	{
		int64 tid = itemptr_encode(&root);

		CHECK_FOR_INTERRUPTS();
		state->htups++;
		while (!exhausted && indexed_tid < tid)
		{
			Datum value;
			bool isnull;

			exhausted = !tuplesort_getdatum(state->tuplesort, true, false,
											  &value, &isnull, NULL);
			if (!exhausted)
			{
				Assert(!isnull);
				indexed_tid = DatumGetInt64(value);
			}
		}
		if (!exhausted && indexed_tid == tid)
			continue;
		ResetExprContext(econtext);
		if (predicate && !ExecQual(predicate, econtext))
			continue;
		FormIndexDatum(info, slot, estate, values, nulls);
		/* Acquire before entering the index AM, which may fetch a row
		 * using SnapshotDirty while holding an index page lock. */
		vd_lock_writer(rel, true);
		index_insert(idx, values, nulls, &root, rel,
					 info->ii_Unique ? UNIQUE_CHECK_YES : UNIQUE_CHECK_NO,
					 false, info);
		vd_unlock_writer(rel);
		state->tups_inserted++;
	}
	table_endscan(scan);
	ExecDropSingleTupleTableSlot(slot);
	FreeExecutorState(estate);
	info->ii_ExpressionsState = NIL;
	info->ii_PredicateState = NULL;
}

static void
speculative_insert(Relation rel, TupleTableSlot *slot, CommandId cid, uint32 options,
				   BulkInsertStateData *bistate, uint32 token)
{
	vd_insert(rel, slot, cid, options, bistate);
}

static void
speculative_end(Relation rel, TupleTableSlot *slot, uint32 token, bool succeeded)
{
		if (!succeeded)
		vd_mark_deleted(rel, vd_rowid(&slot->tts_tid), -1, GetCurrentCommandId(true), false);
}

/* Serialize mutations with appends. This is intentionally a table-level
 * writer lock: readers still retain their independent MVCC snapshots. */
static TM_Result
row_state(Relation rel, ItemPointer tid, TM_FailureData *failure)
{
	int64 successor;
	TransactionId xid;
	CommandId cid;

	if (!vd_deleted(rel, vd_rowid(tid), SnapshotSelf, &successor, &xid, &cid))
		return TM_Ok;
	failure->ctid = *tid;
	if (successor >= 0)
		vd_tid(&failure->ctid, successor);
	failure->xmax = xid;
	failure->cmax = InvalidCommandId;
	if (TransactionIdIsCurrentTransactionId(xid))
	{
		failure->cmax = cid;
		return TM_SelfModified;
	}
	return successor >= 0 ? TM_Updated : TM_Deleted;
}

static TM_Result
check_modify(Relation rel, ItemPointer tid, Snapshot crosscheck, bool wait, bool reentrant,
			 TM_FailureData *failure)
{
	TM_Result result;

	if (!reentrant)
		vd_check_write_context();
	/* Never wait for a writer while the caller holds an index page lock. */
	if (!vd_lock_rows(rel, LockTupleExclusive, wait && !reentrant) ||
		!vd_lock_writer(rel, wait && !reentrant))
	{
		if (reentrant)
			ereport(ERROR, (errcode(ERRCODE_LOCK_NOT_AVAILABLE),
							errmsg("could not acquire DuckDB writer locks during an index operator")));
		return TM_BeingModified;
	}
	result = row_state(rel, tid, failure);
	if (result == TM_Ok && crosscheck)
	{
		TupleTableSlot *slot = table_slot_create(rel, NULL);
		bool visible = vd_fetch(rel, tid, crosscheck, slot);

		ExecDropSingleTupleTableSlot(slot);
		if (!visible)
			ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
							errmsg("could not serialize access due to concurrent update")));
	}
	if (result == TM_Ok)
	{
		CheckForSerializableConflictIn(rel, tid, ItemPointerGetBlockNumber(tid));
		if (IsolationIsSerializable())
		{
			VDList list = vd_list(rel, SnapshotSelf);
			int64 row = vd_rowid(tid);
			int64 root = vd_hot_root(&list, row);

			if (root != row)
			{
				ItemPointerData root_tid;

				vd_tid(&root_tid, root);
				CheckForSerializableConflictIn(rel, &root_tid, ItemPointerGetBlockNumber(&root_tid));
			}
		}
	}
	return result;
}

static TM_Result
delete_tuple(Relation rel, ItemPointer tid, CommandId cid, uint32 options, Snapshot snap,
			 Snapshot crosscheck, bool wait, TM_FailureData *failure)
{
	TM_Result result = check_modify(rel, tid, crosscheck, wait, false, failure);

	if (result == TM_Ok)
	{
		vd_mark_deleted(rel, vd_rowid(tid), -1, cid, false);
		pgstat_count_heap_delete(rel);
	}
	return result;
}

/* Compare every index attribute, expression dependency and predicate
 * dependency without invoking user-defined equality functions. Summarizing
 * indexes can be maintained at the chain root when their attributes change. */
static bool
indexed_unchanged(Relation rel, ItemPointer tid, TupleTableSlot *slot, bool *summarize)
{
	Bitmapset *blocking = RelationGetIndexAttrBitmap(rel, INDEX_ATTR_BITMAP_HOT_BLOCKING);
	Bitmapset *summarized = RelationGetIndexAttrBitmap(rel, INDEX_ATTR_BITMAP_SUMMARIZED);
	Bitmapset *attrs = bms_union(blocking, summarized);
	TupleTableSlot *oldslot = table_slot_create(rel, NULL);
	bool same = vd_fetch(rel, tid, SnapshotSelf, oldslot);
	int member = -1;

	while (same && (member = bms_next_member(attrs, member)) >= 0)
	{
		AttrNumber attnum = member + FirstLowInvalidHeapAttributeNumber;
		Form_pg_attribute attr;
		Datum oldvalue, newvalue;
		bool oldnull, newnull;

		if (attnum <= 0)
		{
			same = false;
			break;
		}
		attr = TupleDescAttr(slot->tts_tupleDescriptor, attnum - 1);
		if (!vd_stored_attribute(attr))
		{
			same = false;
			break;
		}
		oldvalue = slot_getattr(oldslot, attnum, &oldnull);
		newvalue = slot_getattr(slot, attnum, &newnull);
		if (oldnull != newnull ||
			(!oldnull && !datum_image_eq(oldvalue, newvalue, attr->attbyval, attr->attlen)))
		{
			if (bms_is_member(member, blocking))
				same = false;
			else
				*summarize = true;
		}
	}
	ExecDropSingleTupleTableSlot(oldslot);
	bms_free(attrs);
	bms_free(blocking);
	bms_free(summarized);
	return same;
}

/* A concurrent build must be able to discover an update during validation.
 * Use ordinary index insertion when a summarizing index is not ready and
 * valid, or when it enforces a constraint that requires executor checks. */
static List *
open_summarizing_indexes(Relation rel, bool *safe)
{
	List *oids = RelationGetIndexList(rel);
	List *indexes = NIL;

	foreach_oid(oid, oids)
	{
		Relation idx = index_open(oid, RowExclusiveLock);

		if (!idx->rd_indam->amsummarizing)
		{
			index_close(idx, RowExclusiveLock);
			continue;
		}
		indexes = lappend(indexes, idx);
		if (!idx->rd_index->indisready || !idx->rd_index->indisvalid ||
			idx->rd_index->indisunique || idx->rd_index->indisexclusion)
			*safe = false;
	}
	list_free(oids);
	return indexes;
}

/* BRIN uses the supplied heap TID's block to choose the summary. DuckDB
 * HOT versions may cross blocks, so summarize the new value at the root,
 * leaving the slot's actual version TID unchanged for the executor. */
static void
summarize_update(Relation rel, List *indexes, ItemPointer root, TupleTableSlot *slot)
{
	EState *estate = CreateExecutorState();
	MemoryContext old = MemoryContextSwitchTo(estate->es_query_cxt);
	ExprContext *econtext = GetPerTupleExprContext(estate);

	econtext->ecxt_scantuple = slot;
	foreach_ptr(RelationData, idx, indexes)
	{
		IndexInfo *info = BuildIndexInfo(idx);
		ExprState *predicate = ExecPrepareQual(info->ii_Predicate, estate);
		Datum values[INDEX_MAX_KEYS];
		bool nulls[INDEX_MAX_KEYS];

		ResetExprContext(econtext);
		if (predicate && !ExecQual(predicate, econtext))
			continue;
		FormIndexDatum(info, slot, estate, values, nulls);
		index_insert(idx, values, nulls, root, rel, UNIQUE_CHECK_NO, false, info);
		index_insert_cleanup(idx, info);
	}
	MemoryContextSwitchTo(old);
	FreeExecutorState(estate);
}

static TM_Result
update_tuple(Relation rel, ItemPointer tid, TupleTableSlot *slot, CommandId cid, uint32 options,
			 Snapshot snap, Snapshot crosscheck, bool wait, TM_FailureData *failure,
			 LockTupleMode *mode, TU_UpdateIndexes *indexes)
{
	int64 old = vd_rowid(tid);
	bool reentrant = InterruptHoldoffCount != 0;
	TM_Result result = check_modify(rel, tid, crosscheck, wait, reentrant, failure);

	*mode = LockTupleExclusive;
	*indexes = TU_None;
	if (result == TM_Ok)
	{
		bool summarize = false;
		bool locked = TransactionIdIsValid(vd_row_lock_owner(rel, tid));
		bool hot = rel->rd_rel->relhasindex && vd_hot_supported(rel) &&
			indexed_unchanged(rel, tid, slot, &summarize);
		List *summaries = NIL;
		ItemPointerData root;

		if (hot && summarize)
		{
			if (reentrant)
				hot = false;
			else
				summaries = open_summarizing_indexes(rel, &hot);
			if (hot)
			{
				VDList list = vd_list(rel, SnapshotSelf);

				vd_tid(&root, vd_hot_root(&list, old));
			}
		}

		if (reentrant && !hot)
			vd_check_write_context();
		vd_insert_replacement(rel, slot, cid, hot);
		vd_mark_deleted(rel, old, vd_rowid(&slot->tts_tid), cid, hot);
		if (hot && summarize)
			summarize_update(rel, summaries, &root, slot);
		foreach_ptr(RelationData, idx, summaries)
			index_close(idx, RowExclusiveLock);
		list_free(summaries);
		if (locked)
			vd_remember_row_lock(rel, &slot->tts_tid);
		*indexes = hot ? TU_None : TU_All;
		pgstat_count_heap_update(rel, hot, false);
	}
	return result;
}

static TM_Result
lock_tuple(Relation rel, ItemPointer tid, Snapshot snap, TupleTableSlot *slot, CommandId cid,
		   LockTupleMode mode, LockWaitPolicy policy, uint8 flags, TM_FailureData *failure)
{
	failure->traversed = false;
	if (!vd_lock_rows(rel, mode, policy == LockWaitBlock))
	{
		if (policy == LockWaitError)
			ereport(ERROR, (errcode(ERRCODE_LOCK_NOT_AVAILABLE),
							errmsg("could not obtain lock on row in relation \"%s\"", RelationGetRelationName(rel))));
		return TM_WouldBlock;
	}
	for (;;)
	{
		TM_Result result = row_state(rel, tid, failure);

		if (result == TM_Ok)
		{
			if (!vd_fetch(rel, tid, SnapshotSelf, slot))
				return TM_Deleted;
			if (slot->tts_ops == &vd_slot_ops && slot_current_xact(slot) &&
				((VDSlot *) slot)->cmin >= cid)
				return TM_Invisible;
			vd_remember_row_lock(rel, tid);
			return TM_Ok;
		}
		if (result != TM_Updated || !(flags & TUPLE_LOCK_FLAG_FIND_LAST_VERSION))
			return result;
		*tid = failure->ctid;
		failure->traversed = true;
	}
}

static void
truncate_nontransactional(Relation rel)
{
	/* ON COMMIT DELETE ROWS can run in the same command that published
	 * a manifest tuple. Make those tuples visible to CatalogTupleDelete. */
	vd_bulk_end(rel, 0);
	CommandCounterIncrement();
	vd_forget_row_locks(rel);
	vd_truncate(rel);
	RelationTruncate(rel, 0);
}

static void
copy_cluster(Relation old, Relation newrel, Relation idx, bool sort, TransactionId oldest,
			 Snapshot snap, TransactionId *cutoff, MultiXactId *multi, double *tuples,
			 double *vacuumed, double *recent)
{
	TableScanDesc scan = NULL;
	IndexScanDesc indexscan = NULL;
	Tuplesortstate *sorting = NULL;
	TupleTableSlot *slot = table_slot_create(old, NULL);
	CommandId cid = GetCurrentCommandId(true);
	VDList list;

	if (snap)
		unsupported("REPACK CONCURRENTLY");

	/* Core holds AccessExclusiveLock and swaps the locators and indexes
	 * after we finish. Use current visibility even in a transaction with
	 * an earlier transaction snapshot, as for other table rewrites. */
	snap = RegisterSnapshot(GetLatestSnapshot());
	list = vd_list(old, snap);
	*tuples = 0;
	*vacuumed = list.ndead;
	*recent = 0;
	*cutoff = InvalidTransactionId;
	*multi = InvalidMultiXactId;
	if (sort)
		sorting = tuplesort_begin_cluster(RelationGetDescr(old), idx,
										 maintenance_work_mem, NULL, TUPLESORT_NONE);
	if (idx && !sort)
	{
		pgstat_progress_update_param(PROGRESS_REPACK_PHASE, PROGRESS_REPACK_PHASE_INDEX_SCAN_HEAP);
		indexscan = index_beginscan(old, idx, snap, NULL, 0, 0, SO_NONE);
		index_rescan(indexscan, NULL, 0, NULL, 0);
	}
	else
	{
		pgstat_progress_update_param(PROGRESS_REPACK_PHASE, PROGRESS_REPACK_PHASE_SEQ_SCAN_HEAP);
		scan = table_beginscan(old, snap, 0, NULL, SO_NONE);
	}
	while (indexscan ? index_getnext_slot(indexscan, ForwardScanDirection, slot) :
		   table_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		CHECK_FOR_INTERRUPTS();
		if (sorting)
		{
			HeapTuple tuple = ExecCopySlotHeapTuple(slot);

			tuplesort_putheaptuple(sorting, tuple);
			heap_freetuple(tuple);
		}
		else
			vd_insert(newrel, slot, cid, 0, NULL);
		(*tuples)++;
	}
	if (indexscan)
		index_endscan(indexscan);
	else
		table_endscan(scan);
	ExecDropSingleTupleTableSlot(slot);
	UnregisterSnapshot(snap);
	if (sorting)
	{
		HeapTuple tuple;

		pgstat_progress_update_param(PROGRESS_REPACK_PHASE, PROGRESS_REPACK_PHASE_SORT_TUPLES);
		tuplesort_performsort(sorting);
		pgstat_progress_update_param(PROGRESS_REPACK_PHASE, PROGRESS_REPACK_PHASE_WRITE_NEW_HEAP);
		slot = MakeSingleTupleTableSlot(RelationGetDescr(newrel), &TTSOpsHeapTuple);
		while ((tuple = tuplesort_getheaptuple(sorting, true)) != NULL)
		{
			CHECK_FOR_INTERRUPTS();
			ExecStoreHeapTuple(tuple, slot, false);
			vd_insert(newrel, slot, cid, 0, NULL);
			ExecClearTuple(slot);
		}
		ExecDropSingleTupleTableSlot(slot);
		tuplesort_end(sorting);
	}
	vd_bulk_end(newrel, 0);
	pgstat_progress_update_param(PROGRESS_REPACK_HEAP_TUPLES_SCANNED, (int64) *tuples);
	pgstat_progress_update_param(PROGRESS_REPACK_HEAP_TUPLES_INSERTED, (int64) *tuples);
}

const TableAmRoutine vd_am = {
	.type = T_TableAmRoutine,
	.slot_callbacks = slot_callbacks,
	.scan_begin = vd_begin,
	.scan_end = vd_end,
	.scan_rescan = vd_rescan,
	.scan_getnextslot = vd_next_slot,
	.scan_set_tidrange = vd_set_tidrange,
	.scan_getnextslot_tidrange = vd_next_slot,
	.parallelscan_estimate = vd_parallel_size,
	.parallelscan_initialize = vd_parallel_init,
	.parallelscan_reinitialize = vd_parallel_reset,
	.index_fetch_begin = index_begin,
	.index_fetch_reset = index_reset,
	.index_fetch_end = index_end,
	.index_fetch_tuple = index_fetch,
	.tuple_fetch_row_version = vd_fetch,
	.tuple_tid_valid = vd_tid_valid,
	.tuple_get_latest_tid = latest_tid,
	.tuple_satisfies_snapshot = vd_visible,
	.index_delete_tuples = index_delete,
	.tuple_insert = vd_insert,
	.tuple_insert_speculative = speculative_insert,
	.tuple_complete_speculative = speculative_end,
	.multi_insert = vd_multi_insert,
	.tuple_delete = delete_tuple,
	.tuple_update = update_tuple,
	.tuple_lock = lock_tuple,
	.finish_bulk_insert = vd_bulk_end,
	.relation_set_new_filelocator = new_locator,
	.relation_nontransactional_truncate = truncate_nontransactional,
	.relation_copy_data = vd_copy_data,
	.relation_copy_for_cluster = copy_cluster,
	.relation_vacuum = vacuum_table,
	.scan_analyze_next_block = vd_analyze_block,
	.scan_analyze_next_tuple = vd_analyze_tuple,
	.index_build_range_scan = build_index,
	.index_validate_scan = vd_validate_index,
	.relation_size = relation_size,
	.relation_needs_toast_table = needs_toast,
	.relation_estimate_size = estimate_size,
	.scan_bitmap_next_tuple = vd_bitmap_next,
	.scan_sample_next_block = vd_sample_block,
	.scan_sample_next_tuple = vd_sample_tuple
};
