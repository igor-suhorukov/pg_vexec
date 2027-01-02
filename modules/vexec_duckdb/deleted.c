/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Row versions remain in immutable DuckDB files. A PostgreSQL heap tuple
 * records the deletion or the TID of a replacement, with the modifying
 * command ID. Readers apply the same snapshot to files and deletions.
 * Writers serialize on the table's DuckDB writer lock.
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/table.h"
#include "access/transam.h"
#include "access/xact.h"
#include "storage/procarray.h"
#include "catalog/indexing.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "miscadmin.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/snapmgr.h"

#include "vd.h"

static Relation
deleted_catalog(Relation rel, LOCKMODE mode, bool required)
{
	Oid nsp = get_namespace_oid("vexec_duckdb", false);
	Oid oid = get_relname_relid(rel->rd_rel->relpersistence == RELPERSISTENCE_UNLOGGED ?
								"deleted_unlogged" : "deleted", nsp);

	if (!OidIsValid(oid))
	{
		if (required)
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("vexec_duckdb needs its row version catalog"),
							errhint("Run ALTER EXTENSION vexec_duckdb UPDATE.")));
		return NULL;
	}
	return table_open(oid, mode);
}

static SysScanDesc
scan_deleted(Relation cat, Relation rel, Snapshot snap, int64 row)
{
	RelFileLocator loc = vd_metadata_locator(rel);
	ScanKeyData keys[4];

	ScanKeyInit(&keys[0], 1, BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(loc.spcOid));
	ScanKeyInit(&keys[1], 2, BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(loc.relNumber));
	ScanKeyInit(&keys[2], 5, BTEqualStrategyNumber, F_INT4EQ, Int32GetDatum(rel->rd_backend));
	if (row >= 0)
		ScanKeyInit(&keys[3], 3, BTEqualStrategyNumber, F_INT8EQ, Int64GetDatum(row));
	return systable_beginscan(cat, RelationGetPrimaryKeyIndex(cat, false), true,
							snap, row >= 0 ? 4 : 3, keys);
}

static int
compare_row(const void *a, const void *b)
{
	int64 x = *(const int64 *) a;
	int64 y = *(const int64 *) b;

	return (x > y) - (x < y);
}

static int
compare_hot_row(const void *a, const void *b)
{
	return compare_row(&((const VDHotLink *) a)->row, &((const VDHotLink *) b)->row);
}

static int
compare_hot_successor(const void *a, const void *b)
{
	return compare_row(&((const VDHotLink *) a)->successor, &((const VDHotLink *) b)->successor);
}

bool
vd_hot_supported(Relation rel)
{
	Relation cat = deleted_catalog(rel, AccessShareLock, false);
	bool supported = cat && RelationGetDescr(cat)->natts >= 6;

	if (cat)
		table_close(cat, AccessShareLock);
	return supported;
}

static void
read_deleted(Relation rel, Snapshot snap, VDList *list, TransactionId oldest)
{
	Relation cat = deleted_catalog(rel, AccessShareLock, false);
	SysScanDesc scan;
	HeapTuple tuple;
	int capacity = 0;
	int hot_capacity = 0;
	bool has_hot;

	if (!cat)
		return;
	has_hot = RelationGetDescr(cat)->natts >= 6;
	scan = scan_deleted(cat, rel, snap, -1);
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		bool isnull;
		int64 row = DatumGetInt64(heap_getattr(tuple, 3, RelationGetDescr(cat), &isnull));
		TransactionId xmin = HeapTupleHeaderGetXmin(tuple->t_data);

		if (TransactionIdIsValid(oldest) &&
			(TransactionIdIsCurrentTransactionId(xmin) ||
			 !TransactionIdPrecedes(xmin, oldest)))
			continue;
		if (list->ndead == capacity)
		{
			capacity = capacity ? capacity * 2 : 16;
			list->dead = list->dead ? repalloc_array(list->dead, int64, capacity) :
				palloc_array(int64, capacity);
		}
		list->dead[list->ndead++] = row;
		if (has_hot && DatumGetBool(heap_getattr(tuple, 6, RelationGetDescr(cat), &isnull)))
		{
			VDHotLink *link;

			if (list->nhot == hot_capacity)
			{
				hot_capacity = hot_capacity ? hot_capacity * 2 : 16;
				list->hot = list->hot ? repalloc_array(list->hot, VDHotLink, hot_capacity) :
					palloc_array(VDHotLink, hot_capacity);
			}
			link = &list->hot[list->nhot++];
			link->row = row;
			link->successor = DatumGetInt64(heap_getattr(tuple, 4, RelationGetDescr(cat), &isnull));
			if (link->successor <= row)
				elog(ERROR, "invalid DuckDB HOT successor");
		}
	}
	systable_endscan(scan);
	table_close(cat, AccessShareLock);
	if (list->ndead > 1)
		qsort(list->dead, list->ndead, sizeof(int64), compare_row);
	if (list->nhot)
	{
		list->hot_by_successor = palloc_array(VDHotLink, list->nhot);
		memcpy(list->hot_by_successor, list->hot, list->nhot * sizeof(VDHotLink));
		qsort(list->hot, list->nhot, sizeof(VDHotLink), compare_hot_row);
		qsort(list->hot_by_successor, list->nhot, sizeof(VDHotLink), compare_hot_successor);
	}
}

void
vd_read_deleted(Relation rel, Snapshot snap, VDList *list)
{
	read_deleted(rel, snap, list, InvalidTransactionId);
}

void
vd_read_removable(Relation rel, VDList *list)
{
	if (list->dead)
		pfree(list->dead);
	if (list->hot)
		pfree(list->hot);
	if (list->hot_by_successor)
		pfree(list->hot_by_successor);
	list->ndead = 0;
	list->dead = NULL;
	list->nhot = 0;
	list->hot = list->hot_by_successor = NULL;
	read_deleted(rel, SnapshotSelf, list, GetOldestNonRemovableTransactionId(rel));
}

bool
vd_dead(const VDList *list, int64 row)
{
	return list->ndead &&
		bsearch(&row, list->dead, list->ndead, sizeof(int64), compare_row) != NULL;
}

bool
vd_file_all_dead(const VDList *list, const VDFile *file)
{
	const int64 *first;

	if (!file->rows)
		return true;
	if (file->rows > list->ndead)
		return false;
	first = bsearch(&file->first, list->dead, list->ndead, sizeof(int64), compare_row);
	/* The deletion catalog has unique row IDs, sorted in ascending order. */
	return first && list->ndead - (first - list->dead) >= file->rows &&
		first[file->rows - 1] == file->first + file->rows - 1;
}

int64
vd_hot_next(const VDList *list, int64 row)
{
	VDHotLink key = {.row = row};
	const VDHotLink *link;

	if (!list->nhot)
		return -1;
	link = bsearch(&key, list->hot, list->nhot, sizeof(VDHotLink), compare_hot_row);
	return link ? link->successor : -1;
}

int64
vd_hot_latest(const VDList *list, int64 row)
{
	int64 next;

	while ((next = vd_hot_next(list, row)) >= 0)
	{
		CHECK_FOR_INTERRUPTS();
		row = next;
	}
	return row;
}

bool
vd_hot_child(const VDList *list, int64 row)
{
	VDHotLink key = {.successor = row};

	return list->nhot &&
		bsearch(&key, list->hot_by_successor, list->nhot, sizeof(VDHotLink),
				compare_hot_successor) != NULL;
}

int64
vd_hot_root(const VDList *list, int64 row)
{
	while (list->nhot)
	{
		VDHotLink key = {.successor = row};
		const VDHotLink *link = bsearch(&key, list->hot_by_successor, list->nhot,
									   sizeof(VDHotLink), compare_hot_successor);

		if (!link)
			break;
		row = link->row;
		CHECK_FOR_INTERRUPTS();
	}
	return row;
}

bool
vd_deleted(Relation rel, int64 row, Snapshot snap, int64 *successor,
		   TransactionId *xid, CommandId *cid)
{
	Relation cat;
	SysScanDesc scan;
	HeapTuple tuple;
	bool found;

	if (row < 0)
		return false;
	cat = deleted_catalog(rel, AccessShareLock, false);
	if (!cat)
		return false;
	scan = scan_deleted(cat, rel, snap, row);
	tuple = systable_getnext(scan);
	found = HeapTupleIsValid(tuple);
	if (found)
	{
		bool isnull;
		TransactionId xmin = HeapTupleHeaderGetXmin(tuple->t_data);

		if (successor)
			*successor = DatumGetInt64(heap_getattr(tuple, 4, RelationGetDescr(cat), &isnull));
		if (xid)
			*xid = xmin;
		if (cid)
			*cid = TransactionIdIsCurrentTransactionId(xmin) ?
				HeapTupleHeaderGetCmin(tuple->t_data) : HeapTupleHeaderGetRawCommandId(tuple->t_data);
	}
	systable_endscan(scan);
	table_close(cat, AccessShareLock);
	return found;
}

void
vd_mark_deleted(Relation rel, int64 row, int64 successor, CommandId cid, bool hot)
{
	RelFileLocator loc = vd_metadata_locator(rel);
	Relation cat = deleted_catalog(rel, RowExclusiveLock, true);
	Relation index = index_open(RelationGetPrimaryKeyIndex(cat, false), RowExclusiveLock);
	Datum values[6] = {ObjectIdGetDatum(loc.spcOid),
		ObjectIdGetDatum(loc.relNumber), Int64GetDatum(row),
		Int64GetDatum(successor), Int32GetDatum(rel->rd_backend), BoolGetDatum(hot)};
	Datum index_values[4] = {values[0], values[1], values[4], values[2]};
	bool nulls[6] = {false};
	HeapTuple tuple = heap_form_tuple(RelationGetDescr(cat), values, nulls);

	heap_insert(cat, tuple, cid, 0, NULL);
	(void) GetCurrentCommandId(true);
	index_insert(index, index_values, nulls, &tuple->t_self, cat, UNIQUE_CHECK_YES,
				 false, BuildIndexInfo(index));
	heap_freetuple(tuple);
	index_close(index, RowExclusiveLock);
	table_close(cat, RowExclusiveLock);
}

void
vd_clear_deleted(Relation rel)
{
	Relation cat = deleted_catalog(rel, RowExclusiveLock, false);
	SysScanDesc scan;
	HeapTuple tuple;

	if (!cat)
		return;
	scan = scan_deleted(cat, rel, SnapshotSelf, -1);
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
		CatalogTupleDelete(cat, &tuple->t_self);
	systable_endscan(scan);
	table_close(cat, RowExclusiveLock);
}

void
vd_clear_reclaimed_deleted(Relation rel, const VDList *list, const bool *reclaim)
{
	Relation cat = deleted_catalog(rel, RowExclusiveLock, false);
	SysScanDesc scan;
	HeapTuple tuple;

	if (!cat)
		return;
	scan = scan_deleted(cat, rel, SnapshotSelf, -1);
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		bool isnull;
		int64 row = DatumGetInt64(heap_getattr(tuple, 3, RelationGetDescr(cat), &isnull));
		int file = vd_file_index(list, row);

		if (file >= 0 && reclaim[file])
			CatalogTupleDelete(cat, &tuple->t_self);
	}
	systable_endscan(scan);
	table_close(cat, RowExclusiveLock);
}
