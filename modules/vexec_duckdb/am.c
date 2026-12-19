/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include "access/multixact.h"
#include "catalog/index.h"
#include "commands/vacuum.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "utils/builtins.h"
#include "utils/timestamp.h"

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
_PG_init(void)
{
	if (process_shared_preload_libraries_in_progress)
	{
		vd_slot_ops = TTSOpsVirtual;
		vd_slot_ops.base_slot_size = sizeof(VDSlot);
		vd_slot_ops.copy_heap_tuple = vd_copy_heap_tuple;
		vd_storage_init();
		vd_scan_init();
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

	if (persistence != RELPERSISTENCE_PERMANENT)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("vexec_duckdb requires a permanent table")));
	if (!desc->natts)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("vexec_duckdb requires at least one column")));
	for (int i = 0; i < desc->natts; i++)
		(void) vd_type(TupleDescAttr(desc, i));
	*frozen = InvalidTransactionId;
	*multi = InvalidMultiXactId;
	if (rel->rd_locator.relNumber != loc->relNumber)
		vd_truncate(rel);
}

static uint64
relation_size(Relation rel, ForkNumber fork)
{
	if (fork != MAIN_FORKNUM && fork != InvalidForkNumber)
		return 0;
	return vd_list(rel, NULL).bytes;
}

static void
estimate_size(Relation rel, int32 *widths, BlockNumber *pages, double *tuples, double *allvis)
{
	VDList		l = vd_list(rel, NULL);

	*pages = Min((l.bytes + BLCKSZ - 1) / BLCKSZ, (int64) MaxBlockNumber);
	*tuples = l.rows;
	*allvis = 0;
}

static void
vacuum_table(Relation rel, const VacuumParams *params, BufferAccessStrategy strategy)
{
	TimestampTz start = GetCurrentTimestamp();
	BlockNumber pages;
	double		rows;
	double		allvis;

	estimate_size(rel, NULL, &pages, &rows, &allvis);
	vac_update_relstats(rel, pages, rows, 0, 0, false, InvalidTransactionId,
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
	/* Immutable rows have no successor. */
}

pg_noreturn static void
unsupported(const char *op)
{
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("%s is not supported on a vexec_duckdb table", op)));
}

static IndexFetchTableData *
index_begin(Relation rel, uint32 flags)
{
	unsupported("index scan");
}

static void
index_end(IndexFetchTableData *data)
{
	unsupported("index scan");
}

static bool
index_fetch(IndexFetchTableData *data, ItemPointer tid, Snapshot snap, TupleTableSlot *slot,
			bool *again, bool *dead)
{
	unsupported("index scan");
}

static TransactionId
index_delete(Relation rel, TM_IndexDeleteOp *op)
{
	unsupported("index deletion");
}

static double
build_index(Relation rel, Relation idx, IndexInfo *info, bool sync, bool visible, bool progress,
			BlockNumber first, BlockNumber count, IndexBuildCallback callback, void *state,
			TableScanDesc scan)
{
	unsupported("CREATE INDEX");
}

static void
vd_validate_index(Relation rel, Relation idx, IndexInfo *info, Snapshot snap, ValidateIndexState *state)
{
	unsupported("CREATE INDEX CONCURRENTLY");
}

static void
speculative_insert(Relation rel, TupleTableSlot *slot, CommandId cid, uint32 options,
				   BulkInsertStateData *bistate, uint32 token)
{
	unsupported("speculative insertion");
}

static void
speculative_end(Relation rel, TupleTableSlot *slot, uint32 token, bool succeeded)
{
	unsupported("speculative insertion");
}

static TM_Result
delete_tuple(Relation rel, ItemPointer tid, CommandId cid, uint32 options, Snapshot snap,
			 Snapshot crosscheck, bool wait, TM_FailureData *failure)
{
	unsupported("DELETE");
}

static TM_Result
update_tuple(Relation rel, ItemPointer tid, TupleTableSlot *slot, CommandId cid, uint32 options,
			 Snapshot snap, Snapshot crosscheck, bool wait, TM_FailureData *failure,
			 LockTupleMode *mode, TU_UpdateIndexes *indexes)
{
	unsupported("UPDATE");
}

static TM_Result
lock_tuple(Relation rel, ItemPointer tid, Snapshot snap, TupleTableSlot *slot, CommandId cid,
		   LockTupleMode mode, LockWaitPolicy policy, uint8 flags, TM_FailureData *failure)
{
	unsupported("row locking");
}

static void
copy_data(Relation rel, const RelFileLocator *loc)
{
	unsupported("SET TABLESPACE");
}

static void
copy_cluster(Relation old, Relation newrel, Relation idx, bool sort, TransactionId oldest,
			 Snapshot snap, TransactionId *cutoff, MultiXactId *multi, double *tuples,
			 double *vacuumed, double *recent)
{
	unsupported("CLUSTER or VACUUM FULL");
}

static bool
sample_block(TableScanDesc scan, SampleScanState *state)
{
	unsupported("TABLESAMPLE");
}

static bool
sample_tuple(TableScanDesc scan, SampleScanState *state, TupleTableSlot *slot)
{
	unsupported("TABLESAMPLE");
}

const TableAmRoutine vd_am = {
	.type = T_TableAmRoutine,
	.slot_callbacks = slot_callbacks,
	.scan_begin = vd_begin,
	.scan_end = vd_end,
	.scan_rescan = vd_rescan,
	.scan_getnextslot = vd_next_slot,
	.parallelscan_estimate = vd_parallel_size,
	.parallelscan_initialize = vd_parallel_init,
	.parallelscan_reinitialize = vd_parallel_reset,
	.index_fetch_begin = index_begin,
	.index_fetch_reset = index_end,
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
	.relation_nontransactional_truncate = vd_truncate,
	.relation_copy_data = copy_data,
	.relation_copy_for_cluster = copy_cluster,
	.relation_vacuum = vacuum_table,
	.scan_analyze_next_block = vd_analyze_block,
	.scan_analyze_next_tuple = vd_analyze_tuple,
	.index_build_range_scan = build_index,
	.index_validate_scan = vd_validate_index,
	.relation_size = relation_size,
	.relation_needs_toast_table = needs_toast,
	.relation_estimate_size = estimate_size,
	.scan_sample_next_block = sample_block,
	.scan_sample_next_tuple = sample_tuple
};
