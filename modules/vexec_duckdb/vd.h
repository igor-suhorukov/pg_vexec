/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_DUCKDB_H
#define VEXEC_DUCKDB_H

#include "access/heapam.h"
#include "access/tableam.h"
#include "storage/read_stream.h"
#include "utils/rel.h"
#include "engine.h"
#include "vexec_sink.h"

typedef struct VDFile
{
	int64		first;			/* first stable row id, used by TIDs */
	int64		start;			/* first position in this snapshot */
	int64		rows;
	int64		bytes;
	int64		id;
	int64		unit;
	TransactionId xmin;		/* manifest tuple creator */
	TransactionId raw_xmin;	/* SQL-visible creator, including frozen tuples */
	CommandId cmin;
	bool		all_dead;		/* every row invisible in this scan */
	bool	   *skip;			/* excluded physical groups for this scan */
} VDFile;

typedef struct VDHotLink
{
	int64 row;
	int64 successor;
} VDHotLink;

typedef struct VDList
{
	int			count;
	VDFile	   *files;
	int64		rows;
	int64		bytes;
	int64		units;
	int64		end;		/* exclusive highest stable row id */
	int			ndead;
	int64	   *dead;
	int			nhot;
	VDHotLink  *hot;
	VDHotLink  *hot_by_successor;
} VDList;

static inline void
vd_check(const char *err)
{
	if (err)
		ereport(ERROR, (errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
						errmsg("vexec_duckdb: %s", err)));
}

static inline void
vd_tid(ItemPointer tid, int64 row)
{
	ItemPointerSet(tid, row / MaxHeapTuplesPerPage, row % MaxHeapTuplesPerPage + 1);
}

typedef struct VDSlot
{
	VirtualTupleTableSlot base;
	AttrNumber *attrs;
	int nattrs;
	TransactionId xmin;
	TransactionId raw_xmin;
	CommandId cmin;
} VDSlot;

extern TupleTableSlotOps vd_slot_ops;
extern const TableAmRoutine vd_am;
extern void vd_storage_init(void);
extern void vd_scan_init(void);
extern void vd_brin_init(void);
extern VDType vd_type(Form_pg_attribute attr);
static inline bool
vd_stored_attribute(Form_pg_attribute attr)
{
	return !attr->attisdropped && attr->attgenerated != ATTRIBUTE_GENERATED_VIRTUAL;
}

static inline bool
vd_spatial(VDType type)
{
	return type == VD_GEOMETRY || type == VD_GEOGRAPHY;
}

static inline bool
vd_binary(VDType type)
{
	return vd_spatial(type) || type == VD_NUMERIC || type == VD_JSONB;
}

static inline int64
vd_rowid(ItemPointer tid)
{
	OffsetNumber off = ItemPointerGetOffsetNumberNoCheck(tid);

	if (!ItemPointerIsValid(tid) || off > MaxHeapTuplesPerPage)
		return -1;
	return (int64) ItemPointerGetBlockNumberNoCheck(tid) * MaxHeapTuplesPerPage + off - 1;
}

extern bool vd_dead(const VDList *list, int64 id);
extern bool vd_file_all_dead(const VDList *list, const VDFile *file);
extern int vd_file_index(const VDList *list, int64 row);
extern int64 vd_hot_next(const VDList *list, int64 id);
extern int64 vd_hot_latest(const VDList *list, int64 id);
extern int64 vd_hot_root(const VDList *list, int64 id);
extern bool vd_hot_child(const VDList *list, int64 id);
extern bool vd_hot_supported(Relation rel);
extern void vd_read_deleted(Relation rel, Snapshot snap, VDList *list);
extern bool vd_deleted(Relation rel, int64 row, Snapshot snap, int64 *successor,
					   TransactionId *xid, CommandId *cid);
extern void vd_mark_deleted(Relation rel, int64 row, int64 successor, CommandId cid, bool hot);
extern void vd_clear_deleted(Relation rel);
extern void vd_clear_reclaimed_deleted(Relation rel, const VDList *list,
									  const bool *reclaim);
extern void vd_read_removable(Relation rel, VDList *list);
extern void vd_slot_writer(TupleTableSlot *slot, TransactionId xmin, TransactionId raw_xmin,
						   CommandId cmin);
extern bool vd_list_contains(const VDList *list, ItemPointer tid);
extern void vd_temp_cleanup_hook(void);
extern void vd_check_unlogged(void);
extern BlockNumber vd_reserved_blocks(Relation rel);
extern void vd_reserve_blocks(Relation rel, BlockNumber blocks);
extern bool vd_bitmap_next(TableScanDesc scan, TupleTableSlot *slot, bool *recheck,
						   uint64 *lossy, uint64 *exact);
extern bool vd_scan_row_dead(TableScanDesc scan, ItemPointer tid);
extern VDList vd_list(Relation rel, Snapshot snapshot);
extern char *vd_path(Relation rel, int64 id);
extern RelFileLocator vd_metadata_locator(Relation rel);
extern void vd_new_location(Relation rel, const RelFileLocator *loc);
extern void vd_forget_location(Relation rel);
extern void vd_copy_data(Relation rel, const RelFileLocator *loc);
extern void vd_truncate(Relation rel);
extern void vd_reclaim_dead_files(Relation rel);
extern void vd_check_write_context(void);
extern bool vd_lock_writer(Relation rel, bool wait);
extern void vd_unlock_writer(Relation rel);
extern bool vd_aborted_index_tid(Relation rel, ItemPointer tid);
extern bool vd_lock_rows(Relation rel, LockTupleMode mode, bool wait);
extern TransactionId vd_row_lock_owner(Relation rel, ItemPointer tid);
extern void vd_remember_row_lock(Relation rel, ItemPointer tid);
extern void vd_forget_row_locks(Relation rel);
extern void vd_insert_replacement(Relation rel, TupleTableSlot *slot, CommandId cid, bool hot);
extern void vd_insert(Relation rel, TupleTableSlot *slot, CommandId cid, uint32 options,
					  BulkInsertStateData *bistate);
extern void vd_multi_insert(Relation rel, TupleTableSlot **slots, int n, CommandId cid, uint32 options,
							BulkInsertStateData *bistate);
extern void vd_bulk_end(Relation rel, uint32 options);

extern TableScanDesc vd_begin(Relation rel, Snapshot snap, int nkeys, ScanKey key,
							  ParallelTableScanDesc parallel, uint32 flags);
extern void vd_end(TableScanDesc scan);
extern void vd_rescan(TableScanDesc scan, ScanKey key, bool params, bool strat, bool sync, bool page);
extern bool vd_next_slot(TableScanDesc scan, ScanDirection dir, TupleTableSlot *slot);
extern bool vd_next_index_slot(TableScanDesc scan, TupleTableSlot *slot, ItemPointer root,
							   bool summarize);
extern bool vd_scan_has_hot(TableScanDesc scan);
extern void vd_set_scan_range(TableScanDesc scan, int64 first, int64 end);
extern void vd_set_tidrange(TableScanDesc scan, ItemPointer min, ItemPointer max);
extern bool vd_sample_block(TableScanDesc scan, SampleScanState *state);
extern bool vd_sample_tuple(TableScanDesc scan, SampleScanState *state, TupleTableSlot *slot);
extern Size vd_parallel_size(Relation rel);
extern Size vd_parallel_init(Relation rel, ParallelTableScanDesc parallel);
extern void vd_parallel_reset(Relation rel, ParallelTableScanDesc parallel);
extern bool vd_analyze_block(TableScanDesc scan, ReadStream *stream);
extern bool vd_analyze_tuple(TableScanDesc scan, double *live, double *dead, TupleTableSlot *slot);
extern bool vd_fetch(Relation rel, ItemPointer tid, Snapshot snap, TupleTableSlot *slot);
extern bool vd_fetch_index(Relation rel, ItemPointer tid, Snapshot snap, TupleTableSlot *slot,
						   ItemPointer next, bool *again);
extern bool vd_tid_valid(TableScanDesc scan, ItemPointer tid);
extern bool vd_visible(Relation rel, TupleTableSlot *slot, Snapshot snap);
#endif
