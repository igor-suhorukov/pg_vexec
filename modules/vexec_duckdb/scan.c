/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
/*
 * Both PostgreSQL and vexec scan the same manifest. Parallel participants
 * claim disjoint, vector-aligned ranges within each file.
 */
#include "postgres.h"

#include <math.h>

#include "access/xact.h"
#include "access/tsmapi.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "optimizer/optimizer.h"
#include "pgstat.h"
#include "portability/instr_time.h"
#include "storage/predicate.h"
#include "storage/ipc.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"

#include "vd.h"
#include "vexec_geo_bounds.h"
#include "vexec_resource.h"

typedef struct VDParallel
{
	ParallelTableScanDescData base;
	pg_atomic_uint64 next;
} VDParallel;

typedef struct VDBatch
{
	MemoryContext context;
	MemoryContextCallback cleanup;
	VDReader   *pins[VEXEC_SRC_MAX_STEPS];
	int			refs;
} VDBatch;

/* Reuse only a header returned and validated by this column's receiver.
 * For a PostGIS v2 XY point with no box the last two doubles are the
 * coordinates. See vexec_postgis/src/reader.c for the serialized layout. */
typedef struct VDPoint
{
	int32		srid;			/* 0 until the receiver validates a point */
	char		header[16];		/* varlena header through point count */
} VDPoint;

/* One record per profiled source scan, shared by all projection steps. */
typedef struct VDReaderProfile
{
	int64		opens;
	instr_time	elapsed;
} VDReaderProfile;

typedef struct VDScan
{
	TableScanDescData base;
	MemoryContext context;
	MemoryContext row_context;
	MemoryContextCallback cleanup;
	VDList		list;
	int			range_rows;
	int64		scan_first;
	int64		scan_end;
	int64		index_next;
	ItemPointerData index_root;
	int64		next_unit;
	int64		pos;
	int64		stop;
	bool		positioned;
	int			ncols;
	AttrNumber *attrs;
	VDType	   *types;
	FmgrInfo   *receive;
	FmgrInfo   *input;
	Oid		   *ioparams;
	int32	   *typmods;
	VDPoint    *points;
	VDColumn   *cols;
	VDFile	   *file;
	VDReader   *reader;
	VDReaderProfile *profile;
	int64		vector_start;
	int			vector_rows;
	int			nsteps;
	struct VDScan *steps[VEXEC_SRC_MAX_STEPS];
	int			first_col[VEXEC_SRC_MAX_STEPS];
	int			total_cols;
	VDBatch    *batch;
	bool		tids;
	int			max_rows;
	BlockNumber bitmap_block;
	int			bitmap_next;
	int			bitmap_count;
	OffsetNumber bitmap_offsets[TBM_MAX_TUPLES_PER_PAGE];
	bool		bitmap_recheck;
	BlockNumber sample_block;
	BlockNumber sample_blocks;
} VDScan;

static bool exit_registered;
static int64 tid_position(const VDList *list, ItemPointer tid);

static void
close_files(int code, Datum arg)
{
	vd_forget(NULL);
}

static void
register_cleanup(void)
{
	if (!exit_registered)
	{
		on_proc_exit(close_files, (Datum) 0);
		exit_registered = true;
	}
}

static void
cleanup_reader(void *arg)
{
	VDScan	   *s = arg;

	vd_close(s->reader);
	s->reader = NULL;
}

/*
 * On small inputs a single row group can monopolize an entire join's outer
 * side. Allow each vector to be claimed independently until there are enough
 * groups for two rounds on 16 workers. Keep long contiguous reads on larger
 * scans. Use only snapshot data so every participant gets the same mapping.
 * Serial scans and their aggregate estimates still use whole groups.
 */
static int
parallel_ranges(VDList *list)
{
	if (list->units >= 32)
		return VD_GROUP;
	list->units = 0;
	for (int i = 0; i < list->count; i++)
	{
		VDFile	   *file = &list->files[i];

		file->unit = list->units;
		list->units += (file->rows + VD_VECTOR - 1) / VD_VECTOR;
	}
	return VD_VECTOR;
}

TableScanDesc
vd_begin(Relation rel, Snapshot snap, int nkeys, ScanKey keys, ParallelTableScanDesc parallel, uint32 flags)
{
	MemoryContext ctx = AllocSetContextCreate(CurrentMemoryContext, "vexec_duckdb scan",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext old = MemoryContextSwitchTo(ctx);
	VDScan	   *s = palloc0(sizeof(VDScan));

	if (nkeys)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("vexec_duckdb does not support keyed table scans")));
	s->base.rs_rd = rel;
	s->base.rs_snapshot = snap;
	s->base.rs_parallel = parallel;
	s->base.rs_flags = flags;
	s->context = ctx;
	s->row_context = AllocSetContextCreate(ctx, "vexec_duckdb row", ALLOCSET_SMALL_SIZES);
	s->cleanup.func = cleanup_reader;
	s->cleanup.arg = s;
	MemoryContextRegisterResetCallback(ctx, &s->cleanup);
	/* Exact TID and bounded TID-range scans acquire their logical locks
	 * when the bounds are known. Whole-table and bitmap scans retain a
	 * conservative relation predicate lock. The underlying manifest and
	 * deletion heap scans also retain PostgreSQL's SSI conflict checks. */
	if (snap && IsMVCCSnapshot(snap) && IsolationIsSerializable() &&
		!(flags & (SO_TYPE_TIDSCAN | SO_TYPE_TIDRANGESCAN)))
		PredicateLockRelation(rel, snap);
	s->list = vd_list(rel, snap);
	s->scan_end = s->list.rows;
	s->index_next = -1;
	s->range_rows = parallel ? parallel_ranges(&s->list) : VD_GROUP;
	if (flags & SO_TYPE_SAMPLESCAN)
		s->sample_blocks = Max((s->list.end + MaxHeapTuplesPerPage - 1) /
							   MaxHeapTuplesPerPage, (int64) vd_reserved_blocks(rel));
	if (flags & SO_TYPE_SEQSCAN)
		pgstat_count_heap_scan(rel);
	MemoryContextSwitchTo(old);
	return &s->base;
}

void
vd_end(TableScanDesc scan)
{
	if (scan->rs_flags & SO_TEMP_SNAPSHOT)
		UnregisterSnapshot(scan->rs_snapshot);
	MemoryContextDelete(((VDScan *) scan)->context);
}

void
vd_rescan(TableScanDesc scan, ScanKey key, bool params, bool strat, bool sync, bool page)
{
	VDScan	   *s = (VDScan *) scan;

	s->next_unit = s->pos = s->stop = 0;
	s->index_next = -1;
	s->positioned = false;
	s->bitmap_next = s->bitmap_count = 0;
	if (scan->rs_flags & SO_TYPE_SEQSCAN)
		pgstat_count_heap_scan(scan->rs_rd);
}

Size
vd_parallel_size(Relation rel)
{
	return MAXALIGN(sizeof(VDParallel));
}

Size
vd_parallel_init(Relation rel, ParallelTableScanDesc parallel)
{
	parallel->phs_locator = rel->rd_locator;
	parallel->phs_syncscan = false;
	pg_atomic_init_u64(&((VDParallel *) parallel)->next, 0);
	return vd_parallel_size(rel);
}

void
vd_parallel_reset(Relation rel, ParallelTableScanDesc parallel)
{
	pg_atomic_write_u64(&((VDParallel *) parallel)->next, 0);
}

static VDFile *
find_file(VDList *list, int64 key, bool by_unit)
{
	int			lo = 0;
	int			hi = list->count;

	while (lo < hi)
	{
		int			mid = lo + (hi - lo) / 2;
		VDFile	   *f = &list->files[mid];

		if ((by_unit ? f->unit : f->start) <= key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo ? &list->files[lo - 1] : NULL;
}

static bool
claim(VDScan *s)
{
	VDParallel *p = (VDParallel *) s->base.rs_parallel;

	for (;;)
	{
		int64		unit = p ? pg_atomic_fetch_add_u64(&p->next, 1) : s->next_unit++;
		VDFile	   *f;
		int64		offset;

		if (unit >= s->list.units)
			return false;
		f = find_file(&s->list, unit, true);
		offset = (unit - f->unit) * s->range_rows;
		if (f->all_dead || (f->skip && f->skip[offset / VD_GROUP]))
			continue;
		s->pos = f->start + offset;
		s->stop = Min(s->pos + s->range_rows, f->start + f->rows);
		if (s->pos >= s->scan_end)
		{
			s->pos = s->stop = s->scan_end;
			return false;
		}
		s->pos = Max(s->pos, s->scan_first);
		s->stop = Min(s->stop, s->scan_end);
		if (s->pos >= s->stop)
			continue;
		return true;
	}
}

static void
projection(VDScan *s, TupleDesc desc, int n, const AttrNumber *attrs)
{
	MemoryContext old = MemoryContextSwitchTo(s->context);

	s->attrs = palloc_array(AttrNumber, Max(n, 1));
	s->cols = palloc0_array(VDColumn, n);
	s->types = palloc_array(VDType, n);
	for (int i = 0; i < n; i++)
	{
		AttrNumber	att = attrs ? attrs[i] : i + 1;
		Form_pg_attribute a;

		if (att <= 0 || att > desc->natts)
			elog(ERROR, "vexec_duckdb projection attribute %d is outside the tuple descriptor", att);
		a = TupleDescAttr(desc, att - 1);
		/* Virtual generated columns have no stored datum. Their declared
		 * type can change without rewriting any of the existing files. */
		if (!vd_stored_attribute(a))
			continue;
		s->attrs[s->ncols] = att;
		s->types[s->ncols] = vd_type(a);
		if (vd_binary(s->types[s->ncols]))
		{
			Oid			receive;
			int32		typmod = a->atttypmod;
			Oid			type = getBaseTypeAndTypmod(a->atttypid, &typmod);

			if (!s->receive)
			{
				s->receive = palloc0_array(FmgrInfo, n);
				s->input = palloc0_array(FmgrInfo, n);
				s->ioparams = palloc_array(Oid, n);
				s->typmods = palloc_array(int32, n);
				s->points = palloc0_array(VDPoint, n);
			}
			/* Read the stored base value, without reapplying domain checks.
			 * A NOT VALID domain constraint can exclude existing rows. */
			s->typmods[s->ncols] = typmod;
			getTypeBinaryInputInfo(type, &receive, &s->ioparams[s->ncols]);
			fmgr_info(receive, &s->receive[s->ncols]);
			if (s->types[s->ncols] == VD_GEOMETRY)
			{
				Oid input;
				Oid ioparam;

				getTypeInputInfo(type, &input, &ioparam);
				fmgr_info(input, &s->input[s->ncols]);
			}
		}
		s->ncols++;
	}
	MemoryContextSwitchTo(old);
}

static void
load_vector(VDScan *s, int64 pos, bool point)
{
	VDFile	   *f = s->file;
	int64		offset;

	if (pos >= s->vector_start && pos < s->vector_start + s->vector_rows)
		return;
	CHECK_FOR_INTERRUPTS();
	if (!f || pos < f->start || pos >= f->start + f->rows)
	{
		char	   *path;

		cleanup_reader(s);
		f = s->file = find_file(&s->list, pos, false);
		if (!f || pos >= f->start + f->rows)
			elog(ERROR, "missing vexec_duckdb file for row " INT64_FORMAT, pos);
		if (s->ncols)
		{
			VDReaderProfile *profile = s->profile;
			instr_time	start;

			register_cleanup();
			path = vd_path(s->base.rs_rd, f->id);
			if (profile)
				INSTR_TIME_SET_CURRENT(start);
			vd_check(vd_open(&s->reader, path, f->rows, s->ncols, s->attrs, s->types));
			if (profile)
			{
				instr_time	end;

				INSTR_TIME_SET_CURRENT(end);
				INSTR_TIME_ACCUM_DIFF(profile->elapsed, end, start);
				profile->opens++;
			}
			pfree(path);
		}
	}
	offset = pos - f->start;
	if (!point)
		offset -= offset % VD_VECTOR;
	s->vector_start = f->start + offset;
	s->vector_rows = point ? 1 : Min(VD_VECTOR, f->rows - offset);
	if (s->ncols)
	{
		if (point)
			vd_check(vd_point(s->reader, offset, s->cols));
		else
			vd_check(vd_read(s->reader, offset, s->vector_rows, s->cols));
	}
}

/* As for COPY BINARY, pass a writable, zero-terminated field and the
 * declared typmod. Never expose WKB as a PostGIS in-memory datum. */
static Datum
binary_datum(VDScan *s, int i, int row)
{
	const VDColumn *c = &s->cols[i];
	const char *wire;
	int32		len;
	int32		typmod = s->typmods[i];
	int32		srid = 0;
	VDPoint    *point = NULL;
	StringInfoData buf;
	Datum		value;

	if (s->types[i] == VD_GEOMETRY)
	{
		const VDGeometry *g = (const VDGeometry *) c->data + row;

		wire = g->data;
		len = g->length;
		srid = g->srid;
	}
	else
	{
		const int32 *offsets = c->data;

		wire = c->bytes + offsets[row];
		len = offsets[row + 1] - offsets[row];
	}
	/* A nonzero SRID here implies native WKB. Empty points use NaN and
	 * must go through PostGIS, as must geography and Z/M values. */
	if (srid && len == 21 && memcmp(wire, "\001\001\000\000\000", 5) == 0)
	{
		double		xy[2];

		memcpy(xy, wire + 5, sizeof(xy));
		if (isfinite(xy[0]) && isfinite(xy[1]))
		{
			point = &s->points[i];
			if (point->srid == srid)
			{
				char	   *result = palloc(32);

				memcpy(result, point->header, sizeof(point->header));
				memcpy(result + 16, xy, sizeof(xy));
				return PointerGetDatum(result);
			}
		}
	}
	buf.len = len + (srid ? 4 : 0);
	buf.maxlen = buf.len + 1;
	buf.data = palloc(buf.maxlen);
	if (srid)
	{
		/* ISO WKB is little endian. Set the EWKB root SRID flag and keep
		 * the ISO Z/M codes, which PostGIS accepts. */
		memcpy(buf.data, wire, 5);
		buf.data[4] |= 0x20;
		memcpy(buf.data + 5, &srid, sizeof(srid));
		memcpy(buf.data + 9, wire + 5, len - 5);
	}
	else
		memcpy(buf.data, wire, len);
	buf.data[buf.len] = '\0';
	buf.cursor = 0;
	/*
	 * PostGIS accepts hex EWKB with unchecked ring closure and point counts.
	 * Its binary receive function validates those shapes. Preserve accepted
	 * geometry values too, using the same hex input path that created them.
	 * Ordinary XY points keep the fast receive/header path.
	 */
	if (s->types[i] == VD_GEOMETRY &&
		!(len == 21 && memcmp(wire, "\001\001\000\000\000", 5) == 0))
	{
		char *hex;

		if (buf.len > (MaxAllocSize - 1) / 2)
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("DuckDB geometry too large to decode")));
		hex = palloc((Size) buf.len * 2 + 1);
		hex_encode(buf.data, buf.len, hex);
		hex[buf.len * 2] = '\0';
		value = InputFunctionCall(&s->input[i], hex, s->ioparams[i], typmod);
		pfree(hex);
	}
	else
	{
		value = ReceiveFunctionCall(&s->receive[i], &buf, s->ioparams[i], typmod);
		if (buf.cursor != buf.len)
			ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
							errmsg("incorrect binary data format for DuckDB column")));
	}
	pfree(buf.data);
	if (point)
	{
		const char *p = DatumGetPointer(value);

		if (VARATT_IS_4B_U(p) && VARSIZE(p) == 32 && p[7] == 0x40 &&
			memcmp(p + 8, "\001\000\000\000\001\000\000\000", 8) == 0 &&
			memcmp(p + 16, wire + 5, 16) == 0)
		{
			memcpy(point->header, p, sizeof(point->header));
			point->srid = srid;
		}
	}
	return value;
}

static void
copy_fixed_blob(const VDColumn *c, int row, int width, void *dest)
{
	const int32 *offsets = c->data;

	if (offsets[row + 1] - offsets[row] != width)
		ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
						errmsg("incorrect fixed-width data length for DuckDB column")));
	memcpy(dest, c->bytes + offsets[row], width);
}

static Datum
fixed_blob_datum(const VDColumn *c, int row, Form_pg_attribute a)
{
	if (a->attbyval)
	{
		Datum bytes;

		copy_fixed_blob(c, row, a->attlen, &bytes);
		return fetch_att(&bytes, true, a->attlen);
	}
	else
	{
		void *data = palloc(a->attlen);

		copy_fixed_blob(c, row, a->attlen, data);
		return PointerGetDatum(data);
	}
}

static void
store_slot(VDScan *s, int64 pos, TupleTableSlot *slot, bool point)
{
	Relation	rel = s->base.rs_rd;
	/* During a table rewrite, rd_att already describes the new schema,
	 * while PostgreSQL supplies a slot with the old tuple descriptor.
	 * Decode the stored rows using that descriptor, and write only its
	 * attributes. */
	TupleDesc	desc = slot->tts_tupleDescriptor;
	MemoryContext old;
	int			row;

	ExecClearTuple(slot);
	MemoryContextReset(s->row_context);
	old = MemoryContextSwitchTo(s->row_context);
	if (!s->attrs)
		projection(s, desc, desc->natts, NULL);
	load_vector(s, pos, point);
	row = pos - s->vector_start;
	memset(slot->tts_isnull, true, sizeof(bool) * desc->natts);
	for (int i = 0; i < s->ncols; i++)
	{
		VDColumn   *c = &s->cols[i];
		int			j = s->attrs[i] - 1;
		Form_pg_attribute a;
		int			width;

		/* Even if a caller reuses a scan with a narrower slot, never write
		 * beyond the slot's attribute arrays. */
		if (unlikely(j >= desc->natts))
			elog(ERROR, "vexec_duckdb scan attribute %d is outside the tuple slot", j + 1);
		a = TupleDescAttr(desc, j);
		width = a->attlen;
		if (c->missing)
		{
			slot->tts_values[j] = getmissingattr(desc, j + 1, &slot->tts_isnull[j]);
			continue;
		}
		if (c->valid && !(c->valid[row >> 6] & (UINT64CONST(1) << (row & 63))))
			continue;
		slot->tts_isnull[j] = false;
		if (vd_binary(s->types[i]))
			slot->tts_values[j] = binary_datum(s, i, row);
		else if (s->types[i] == VD_BLOB && width > 0)
			slot->tts_values[j] = fixed_blob_datum(c, row, a);
		else if (width < 0)
		{
			const int32 *offsets = c->data;

			slot->tts_values[j] = PointerGetDatum(cstring_to_text_with_len(c->bytes + offsets[row],
												offsets[row + 1] - offsets[row]));
		}
		else
			slot->tts_values[j] = fetch_att((const char *) c->data + row * width, true, width);
	}
	ExecStoreVirtualTuple(slot);
	vd_tid(&slot->tts_tid, s->file->first + (pos - s->file->start));
	slot->tts_tableOid = RelationGetRelid(rel);
	vd_slot_writer(slot, s->file->xmin, s->file->raw_xmin, s->file->cmin);
	MemoryContextSwitchTo(old);
}

static bool
next_slot(TableScanDesc scan, ScanDirection dir, TupleTableSlot *slot, ItemPointer root,
		  bool summarize)
{
	VDScan	   *s = (VDScan *) scan;
	int64		pos;

	/* A BRIN summary covers every version that could be needed by any
	 * snapshot. Emit the rest of the root's HOT chain in the same range. */
	if (summarize && s->index_next >= 0)
	{
		ItemPointerData target;

		vd_tid(&target, s->index_next);
		pos = tid_position(&s->list, &target);
		if (pos < 0)
			elog(ERROR, "missing DuckDB HOT successor");
		s->index_next = vd_hot_next(&s->list, s->index_next);
		*root = s->index_root;
		store_slot(s, pos, slot, false);
		pgstat_count_heap_getnext(scan->rs_rd);
		return true;
	}
	for (;;)
	{
		if (scan->rs_parallel)
		{
			if (!ScanDirectionIsForward(dir))
				elog(ERROR, "backward parallel DuckDB scan");
			if (s->pos >= s->stop && !claim(s))
				return false;
			pos = s->pos++;
		}
		else
		{
			bool		back = ScanDirectionIsBackward(dir);

			if (!s->positioned)
				s->pos = back ? s->scan_end : s->scan_first - 1;
			s->positioned = true;
			pos = s->pos += back ? -1 : 1;
			if (pos < s->scan_first || pos >= s->scan_end)
			{
				s->pos = back ? s->scan_first - 1 : s->scan_end;
				ExecClearTuple(slot);
				return false;
			}
		}
		{
			VDFile *f = find_file(&s->list, pos, false);
			int64 row = f->first + pos - f->start;

			if (root)
			{
				ItemPointerData target;
				int64 latest;

				/* Index entries refer to the chain root, even when the
				 * replacement lies in a different logical block. */
				if (vd_hot_child(&s->list, row))
					continue;
				vd_tid(root, row);
				if (summarize)
				{
					s->index_root = *root;
					s->index_next = vd_hot_next(&s->list, row);
				}
				else if ((latest = vd_hot_latest(&s->list, row)) != row)
				{
					vd_tid(&target, latest);
					pos = tid_position(&s->list, &target);
					if (pos < 0)
						elog(ERROR, "missing DuckDB HOT successor");
					row = latest;
				}
			}
			if (scan->rs_snapshot != SnapshotAny && vd_dead(&s->list, row))
				continue;
		}
		store_slot(s, pos, slot, false);
		pgstat_count_heap_getnext(scan->rs_rd);
		return true;
	}
}

bool
vd_next_slot(TableScanDesc scan, ScanDirection dir, TupleTableSlot *slot)
{
	return next_slot(scan, dir, slot, NULL, false);
}

bool
vd_next_index_slot(TableScanDesc scan, TupleTableSlot *slot, ItemPointer root,
				   bool summarize)
{
	return next_slot(scan, ForwardScanDirection, slot, root,
					 summarize && scan->rs_snapshot == SnapshotAny);
}

bool
vd_scan_has_hot(TableScanDesc scan)
{
	return ((VDScan *) scan)->list.nhot > 0;
}

/* Translate a logical row-ID boundary to a position in the visible
 * manifest. Gaps from aborted writes or TID reservations contain no rows. */
static int64
position_at_or_after(VDList *list, int64 row)
{
	int lo = 0;
	int hi = list->count;

	while (lo < hi)
	{
		int mid = lo + (hi - lo) / 2;
		VDFile *f = &list->files[mid];

		if (f->first + f->rows <= row)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == list->count)
		return list->rows;
	return list->files[lo].start + Max(row - list->files[lo].first, 0);
}

void
vd_set_scan_range(TableScanDesc scan, int64 first, int64 end)
{
	VDScan *s = (VDScan *) scan;

	s->scan_first = position_at_or_after(&s->list, first);
	s->scan_end = Max(s->scan_first, position_at_or_after(&s->list, end));
	s->positioned = false;
	s->pos = s->stop = 0;
	s->index_next = -1;
}

/* The SQL TID bounds are inclusive. Offset zero and offsets past the
 * maximum are valid comparison operands, even though no row has them. */
void
vd_set_tidrange(TableScanDesc scan, ItemPointer min, ItemPointer max)
{
	int64 first = (int64) ItemPointerGetBlockNumberNoCheck(min) * MaxHeapTuplesPerPage +
		Min(Max((int) ItemPointerGetOffsetNumberNoCheck(min) - 1, 0), MaxHeapTuplesPerPage);
	int64 end = (int64) ItemPointerGetBlockNumberNoCheck(max) * MaxHeapTuplesPerPage +
		Min((int) ItemPointerGetOffsetNumberNoCheck(max), MaxHeapTuplesPerPage);

	if (scan->rs_snapshot && IsMVCCSnapshot(scan->rs_snapshot) && IsolationIsSerializable())
	{
		Relation rel = scan->rs_rd;
		int64 last = Min(end, (int64) MaxBlockNumber * MaxHeapTuplesPerPage);
		int limit = max_predicate_locks_per_relation;

		if (limit < 0)
			limit = max_predicate_locks_per_xact / -limit - 1;
		if (last > first)
		{
			BlockNumber lo = first / MaxHeapTuplesPerPage;
			BlockNumber hi = (last - 1) / MaxHeapTuplesPerPage;

			/* Lock gaps and currently unallocated blocks too: future
			 * appends can satisfy the TID range. Use core's promotion
			 * threshold for large or open-ended ranges. */
			if ((int64) hi - lo + 1 > limit)
				PredicateLockRelation(rel, scan->rs_snapshot);
			else
				for (BlockNumber block = lo; block <= hi; block++)
					PredicateLockPage(rel, block, scan->rs_snapshot);
		}
	}
	vd_set_scan_range(scan, first, end);
}

/* Divide the logical rows evenly over the blocks reported to ANALYZE. */
bool
vd_analyze_block(TableScanDesc scan, ReadStream *stream)
{
	VDScan	   *s = (VDScan *) scan;
	BufferAccessStrategy strategy;
	BlockNumber block = read_stream_next_block(stream, &strategy);
	int64		pages = Max(1, Max((s->list.end + MaxHeapTuplesPerPage - 1) /
							MaxHeapTuplesPerPage, (int64) vd_reserved_blocks(scan->rs_rd)));

	if (!BlockNumberIsValid(block))
		return false;
	s->pos = (int64) ((double) block * s->list.rows / pages);
	s->stop = Min((int64) ((double) (block + 1) * s->list.rows / pages), s->list.rows);
	return true;
}

bool
vd_analyze_tuple(TableScanDesc scan, double *live, double *dead, TupleTableSlot *slot)
{
	VDScan	   *s = (VDScan *) scan;

	while (s->pos < s->stop)
	{
		int64 pos = s->pos++;
		VDFile *f = find_file(&s->list, pos, false);

		if (vd_dead(&s->list, f->first + pos - f->start))
		{
			*dead += 1;
			continue;
		}
		store_slot(s, pos, slot, false);
		*live += 1;
		return true;
	}
	ExecClearTuple(slot);
	return false;
}

int
vd_file_index(const VDList *list, int64 id)
{
	int			lo = 0;
	int			hi = list->count;

	while (lo < hi)
	{
		int			mid = lo + (hi - lo) / 2;
		VDFile	   *f = &list->files[mid];

		if (id < f->first)
			hi = mid;
		else if (id >= f->first + f->rows)
			lo = mid + 1;
		else
			return mid;
	}
	return -1;
}

/* A repeatable-read transaction can see its own append after a gap
 * occupied by another writer's committed, snapshot-invisible rows. */
static int64
tid_position(const VDList *list, ItemPointer tid)
{
	int64 row = vd_rowid(tid);
	int file = vd_file_index(list, row);

	return file < 0 ? -1 : list->files[file].start + row - list->files[file].first;
}

bool
vd_sample_block(TableScanDesc scan, SampleScanState *state)
{
	VDScan *s = (VDScan *) scan;
	TsmRoutine *tsm = state->tsmroutine;

	if (!s->sample_blocks)
		return false;
	/* The sampler operates on the same logical blocks as index TIDs.
	 * Reserve gaps and deleted versions retain their original offsets. */
	if (tsm->NextSampleBlock)
		s->sample_block = tsm->NextSampleBlock(state, s->sample_blocks);
	else if (s->next_unit < s->sample_blocks)
		s->sample_block = s->next_unit++;
	else
		s->sample_block = InvalidBlockNumber;
	CHECK_FOR_INTERRUPTS();
	return BlockNumberIsValid(s->sample_block);
}

bool
vd_sample_tuple(TableScanDesc scan, SampleScanState *state, TupleTableSlot *slot)
{
	VDScan *s = (VDScan *) scan;
	TsmRoutine *tsm = state->tsmroutine;
	int64 first = (int64) s->sample_block * MaxHeapTuplesPerPage;
	OffsetNumber maxoff = Min((int64) MaxHeapTuplesPerPage, Max(s->list.end - first, 0));

	for (;;)
	{
		ItemPointerData tid;
		OffsetNumber off;
		int64 pos;

		CHECK_FOR_INTERRUPTS();
		off = tsm->NextSampleTuple(state, s->sample_block, maxoff);
		if (!OffsetNumberIsValid(off))
			break;
		ItemPointerSet(&tid, s->sample_block, off);
		pos = tid_position(&s->list, &tid);
		if (pos < 0 || vd_dead(&s->list, vd_rowid(&tid)))
			continue;
		store_slot(s, pos, slot, false);
		pgstat_count_heap_getnext(scan->rs_rd);
		return true;
	}
	ExecClearTuple(slot);
	return false;
}

bool
vd_list_contains(const VDList *list, ItemPointer tid)
{
	return tid_position(list, tid) >= 0;
}

static void
predicate_lock_tid(Relation rel, Snapshot snap, ItemPointer tid)
{
	if (snap && IsMVCCSnapshot(snap) && IsolationIsSerializable() &&
		vd_rowid(tid) >= 0 && ItemPointerGetBlockNumberNoCheck(tid) < MaxBlockNumber)
		PredicateLockTID(rel, tid, snap, InvalidTransactionId);
}

bool
vd_tid_valid(TableScanDesc scan, ItemPointer tid)
{
	/* Core discards nonexistent TIDs here without calling the fetch
	 * callback. Lock these logical coordinates before checking existence. */
	predicate_lock_tid(scan->rs_rd, scan->rs_snapshot, tid);
	return tid_position(&((VDScan *) scan)->list, tid) >= 0;
}

bool
vd_visible(Relation rel, TupleTableSlot *slot, Snapshot snap)
{
	VDList		list = vd_list(rel, snap);

	return tid_position(&list, &slot->tts_tid) >= 0 &&
		(snap == SnapshotAny || !vd_dead(&list, vd_rowid(&slot->tts_tid)));
}

static void
fetch_columns(Relation rel, TupleTableSlot *slot, int n, const AttrNumber *attrs)
{
	VDSlot	   *vs = (VDSlot *) slot;

	if (slot->tts_ops != &vd_slot_ops)
		return;
	vs->attrs = MemoryContextAlloc(slot->tts_mcxt, Max(1, n) * sizeof(AttrNumber));
	vs->nattrs = n;
	if (n > 0)
		memcpy(vs->attrs, attrs, n * sizeof(AttrNumber));
}

static bool
fetch_row(Relation rel, ItemPointer tid, Snapshot snap, TupleTableSlot *slot,
		  ItemPointer next, bool *again)
{
	TableScanDesc scan;
	VDScan *s;
	int64 pos;
	int64 row = vd_rowid(tid);
	ItemPointerData target = *tid;

	/* Unique and exclusion probes use a dirty snapshot. Writers hold the
	 * relation writer lock until commit, so no other uncommitted version
	 * can be relevant once we acquire it. See the current command's rows. */
	if (snap && snap->snapshot_type == SNAPSHOT_DIRTY)
	{
		vd_lock_writer(rel, true);
		snap->xmin = snap->xmax = InvalidTransactionId;
		snap->speculativeToken = 0;
		snap = SnapshotSelf;
	}
	predicate_lock_tid(rel, snap, tid);
	scan = vd_begin(rel, snap, 0, NULL, NULL, SO_TYPE_TIDSCAN);
	s = (VDScan *) scan;
	if (again)
	{
		*again = false;
		if (snap == SnapshotAny)
		{
			int64 successor = vd_hot_next(&s->list, row);

			if (successor >= 0)
			{
				vd_tid(next, successor);
				*again = true;
			}
		}
		else if (row >= 0)
		{
			row = vd_hot_latest(&s->list, row);
			vd_tid(&target, row);
			if (!ItemPointerEquals(tid, &target))
				predicate_lock_tid(rel, snap, &target);
		}
	}
	pos = tid_position(&s->list, &target);
	if (pos >= 0 && snap != SnapshotAny && vd_dead(&s->list, row))
		pos = -1;

	if (pos >= 0)
	{
		VDSlot	   *vs = (VDSlot *) slot;

		if (slot->tts_ops == &vd_slot_ops && vs->attrs)
			projection(s, slot->tts_tupleDescriptor, vs->nattrs, vs->attrs);
		store_slot(s, pos, slot, true);
		ExecMaterializeSlot(slot);
	}
	vd_end(scan);
	return pos >= 0;
}

bool
vd_fetch(Relation rel, ItemPointer tid, Snapshot snap, TupleTableSlot *slot)
{
	return fetch_row(rel, tid, snap, slot, NULL, NULL);
}

bool
vd_fetch_index(Relation rel, ItemPointer tid, Snapshot snap, TupleTableSlot *slot,
			   ItemPointer next, bool *again)
{
	return fetch_row(rel, tid, snap, slot, next, again);
}

bool
vd_scan_row_dead(TableScanDesc scan, ItemPointer tid)
{
	return vd_dead(&((VDScan *) scan)->list, vd_rowid(tid));
}

bool
vd_bitmap_next(TableScanDesc scan, TupleTableSlot *slot, bool *recheck,
			   uint64 *lossy, uint64 *exact)
{
	VDScan *s = (VDScan *) scan;

	for (;;)
	{
		ItemPointerData tid;
		int64 pos;
		int64 row;

		while (s->bitmap_next >= s->bitmap_count)
		{
			TBMIterateResult result;

			CHECK_FOR_INTERRUPTS();
			if (!tbm_iterate(&scan->st.rs_tbmiterator, &result))
				return false;
			s->bitmap_block = result.blockno;
			s->bitmap_next = 0;
			s->bitmap_recheck = result.lossy || result.recheck;
			if (result.lossy)
			{
				s->bitmap_count = MaxHeapTuplesPerPage;
				for (int i = 0; i < s->bitmap_count; i++)
					s->bitmap_offsets[i] = i + 1;
				(*lossy)++;
			}
			else
			{
				s->bitmap_count = tbm_extract_page_tuple(&result, s->bitmap_offsets,
														TBM_MAX_TUPLES_PER_PAGE);
				(*exact)++;
			}
		}
		ItemPointerSet(&tid, s->bitmap_block, s->bitmap_offsets[s->bitmap_next++]);
		row = vd_rowid(&tid);
		/* Lossy bitmaps enumerate every offset in a block, including
		 * HOT children. Only the root can produce the visible row. */
		if (row < 0 || vd_hot_child(&s->list, row))
			continue;
		row = vd_hot_latest(&s->list, row);
		vd_tid(&tid, row);
		pos = tid_position(&s->list, &tid);
		if (pos < 0 || vd_dead(&s->list, row))
			continue;
		store_slot(s, pos, slot, false);
		*recheck = s->bitmap_recheck;
		pgstat_count_heap_fetch(scan->rs_rd);
		return true;
	}
}

static bool
supports(Relation rel, AttrNumber att)
{
	return att > 0 && att <= RelationGetDescr(rel)->natts &&
		vd_stored_attribute(TupleDescAttr(RelationGetDescr(rel), att - 1));
}

/* A single, immutable spatial restriction on a declared geometry. The
 * executor retains the original expression for the exact test. */
static AttrNumber
spatial_box(Relation rel, List *quals, double box[4])
{
	Node	   *expr;
	List	   *args;
	Oid			fn;
	Var		   *var;
	Const	   *c;
	Form_pg_attribute a;
	Oid			types[2];

	if (list_length(quals) != 1)
		return 0;
	expr = linitial(quals);
	if (IsA(expr, FuncExpr))
	{
		args = ((FuncExpr *) expr)->args;
		fn = ((FuncExpr *) expr)->funcid;
	}
	else if (IsA(expr, OpExpr))
	{
		args = ((OpExpr *) expr)->args;
		fn = get_opcode(((OpExpr *) expr)->opno);
	}
	else
		return 0;
	if (list_length(args) != 2 && list_length(args) != 3)
		return 0;
	if (IsA(linitial(args), Var) && IsA(lsecond(args), Const))
	{
		var = linitial(args);
		c = lsecond(args);
	}
	else if (IsA(lsecond(args), Var) && IsA(linitial(args), Const))
	{
		var = lsecond(args);
		c = linitial(args);
	}
	else
		return 0;
	if (var->varlevelsup || var->varattno <= 0 || var->varattno > RelationGetDescr(rel)->natts ||
		c->constisnull || c->consttype != var->vartype || var->vartype < FirstNormalObjectId)
		return 0;
	a = TupleDescAttr(RelationGetDescr(rel), var->varattno - 1);
	if (!vd_stored_attribute(a) || a->atttypid != var->vartype || vd_type(a) != VD_GEOMETRY ||
		check_enable_rls(RelationGetRelid(rel), InvalidOid, true) != RLS_NONE)
		return 0;
	if (list_length(args) == 3)
	{
		Const	   *r = lthird(args);

		if (!IsA(r, Const) || r->constisnull || r->consttype != FLOAT8OID ||
			!vexec_geo_dwithin_box(fn, a->atttypid, a->atttypmod, c->constvalue,
								  DatumGetFloat8(r->constvalue), box))
			return 0;
		return var->varattno;
	}
	types[0] = types[1] = a->atttypid;
	if (fn != vexec_geo_postgis_function("geometry_overlaps", 2, types) &&
		!vexec_geo_intersects_literal(fn, a->atttypid, a->atttypmod, c->constvalue))
		return 0;
	return vexec_geo_const_box(c->constvalue, a->atttypid, box) ? var->varattno : 0;
}

typedef struct VDPruned
{
	int64		rows;
	int64		groups;
	int64		vectors;
} VDPruned;

static VDPruned
prune_groups(Relation rel, VDList *list, List *quals)
{
	double		box[4];
	AttrNumber	att = spatial_box(rel, quals, box);
	VDPruned	pruned = {0};

	if (!att)
		return pruned;
	register_cleanup();
	for (int i = 0; i < list->count; i++)
	{
		VDFile	   *f = &list->files[i];
		int64		n = (f->rows + VD_GROUP - 1) / VD_GROUP;
		VDExtent   *extents;
		char	   *path;

		if (vd_file_all_dead(list, f))
			continue;
		extents = palloc0_array(VDExtent, n);
		path = vd_path(rel, f->id);
		vd_check(vd_extents(path, f->rows, att, extents));
		f->skip = palloc0_array(bool, n);
		for (int64 j = 0; j < n; j++)
		{
			if (extents[j].known && !vexec_geo_boxes_overlap(box, extents[j].box))
			{
				int64		rows = Min(VD_GROUP, f->rows - j * VD_GROUP);

				f->skip[j] = true;
				pruned.rows += rows;
				pruned.groups++;
				pruned.vectors += (rows + VD_VECTOR - 1) / VD_VECTOR;
			}
		}
		pfree(path);
		pfree(extents);
	}
	return pruned;
}

static void *
src_begin(TableScanDesc scan, const VexecSourceSpec *spec)
{
	VDScan	   *s = (VDScan *) scan;
	MemoryContext old = MemoryContextSwitchTo(s->context);
	const char *profile = GetConfigOption("vexec.profile_work", true, false);

	/* An old snapshot may still see a reclaimed manifest entry. Its
	 * deletion records hide all rows, so never open the corresponding file. */
	for (int i = 0; i < s->list.count; i++)
		s->list.files[i].all_dead = vd_file_all_dead(&s->list, &s->list.files[i]);
	prune_groups(scan->rs_rd, &s->list, spec->quals);
	if (profile && strcmp(profile, "on") == 0)
		s->profile = palloc0(sizeof(VDReaderProfile));
	MemoryContextSwitchTo(old);
	s->total_cols = spec->ncolumns;
	s->nsteps = (spec->flags & VEXEC_SRC_STEPS) ? spec->nsteps : 1;
	for (int i = 0; i < s->nsteps; i++)
	{
		VDScan	   *step = s;
		int			first = i ? spec->step_ends[i - 1] : 0;
		int			end = s->nsteps == 1 ? spec->ncolumns : spec->step_ends[i];

		if (i)
		{
			step = MemoryContextAllocZero(s->context, sizeof(VDScan));
			step->context = s->context;
			step->profile = s->profile;
			step->base.rs_rd = scan->rs_rd;
			step->list = s->list;
			step->cleanup.func = cleanup_reader;
			step->cleanup.arg = step;
			MemoryContextRegisterResetCallback(s->context, &step->cleanup);
		}
		s->steps[i] = step;
		s->first_col[i] = first;
		projection(step, RelationGetDescr(scan->rs_rd), end - first,
				   spec->attnums ? spec->attnums + first : NULL);
	}
	s->tids = (spec->flags & VEXEC_SRC_TIDS) != 0;
	s->max_rows = spec->max_rows > 0 ? spec->max_rows : VD_VECTOR;
	return s;
}

static bool
text_payload(Oid type)
{
	type = getBaseType(type);
	return type == TEXTOID || type == VARCHAROID || type == BPCHAROID ||
		type == JSONOID || type == XMLOID;
}

/* Only PostgreSQL copies in the output batch context. DuckDB owns the
 * original chunk and any vectors borrowed directly from it. */
static inline void *
source_buffer(Size size, bool zero)
{
	return vexec_buffer_alloc(CurrentMemoryContext, size, 0, zero ? MCXT_ALLOC_ZERO : 0,
							  VEXEC_BUFFER_DUCKDB);
}

/* A retained batch can outlive the DuckDB chunk, including across rescans. */
static void
expose_column(VDScan *s, int i, int start, int n, VexecColumn *out)
{
	VDColumn   *in = &s->cols[i];
	Form_pg_attribute a = TupleDescAttr(RelationGetDescr(s->base.rs_rd), s->attrs[i] - 1);

	if (in->missing)
	{
		bool isnull;
		Datum value = getmissingattr(RelationGetDescr(s->base.rs_rd), s->attrs[i], &isnull);

		if (isnull)
			out->validity = source_buffer(sizeof(uint64) * ((n + 63) / 64), true);
		if (vd_binary(s->types[i]))
		{
			Datum *values = source_buffer(sizeof(Datum) * n, false);

			for (int j = 0; j < n; j++)
				values[j] = value;
			out->layout = VEXEC_DATUM;
			out->values = values;
		}
		else if (a->attlen < 0)
		{
			struct varlena *vl = isnull ? NULL : PG_DETOAST_DATUM_PACKED(value);
			int len = vl ? VARSIZE_ANY_EXHDR(vl) : 0;
			int32 *offsets = source_buffer(sizeof(int32) * (n + 1), true);
			char *bytes;
			int64 *size = source_buffer(sizeof(int64), false);
			const void **buf = source_buffer(sizeof(void *), false);

			if (len > INT_MAX / n)
				ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
								errmsg("DuckDB missing column vector exceeds 2 GB")));
			bytes = source_buffer(Max(1, len * n), false);
			for (int j = 0; j < n; j++)
			{
				if (len)
					memcpy(bytes + j * len, VARDATA_ANY(vl), len);
				offsets[j + 1] = (j + 1) * len;
			}
			*size = len * n;
			*buf = bytes;
			out->layout = VEXEC_OFFSETS;
			out->values = offsets;
			out->buffers = buf;
			out->buffer_sizes = size;
			out->nbuffers = 1;
			if (text_payload(a->atttypid))
				out->flags = VEXEC_COL_TEXT_WHOLE;
		}
		else
		{
			int stride = att_align_nominal(a->attlen, a->attalign);
			char *values = source_buffer((Size) n * stride, true);

			if (!isnull)
				for (int j = 0; j < n; j++)
				{
					if (a->attbyval)
						store_att_byval(values + j * stride, value, a->attlen);
					else
						memcpy(values + j * stride, DatumGetPointer(value), a->attlen);
				}
			out->layout = s->types[i] == VD_BOOL ? VEXEC_BYTE_BOOL : VEXEC_FIXED;
			out->width = a->attlen;
			out->stride = stride;
			out->values = values;
		}
		return;
	}
	if (in->valid)
	{
		if (!(start & 63))
			out->validity = in->valid + start / 64;
		else
		{
			uint64	   *valid = source_buffer(sizeof(uint64) * ((n + 63) / 64), true);

			for (int j = 0; j < n; j++)
				if (in->valid[(j + start) >> 6] & (UINT64CONST(1) << ((j + start) & 63)))
					valid[j >> 6] |= UINT64CONST(1) << (j & 63);
			out->validity = valid;
		}
	}
	if (vd_binary(s->types[i]))
	{
		Datum	   *values = source_buffer(sizeof(Datum) * n, true);

		for (int j = 0; j < n; j++)
			if (!out->validity || (out->validity[j / 64] & (UINT64CONST(1) << (j % 64))))
				values[j] = binary_datum(s, i, start + j);
		out->layout = VEXEC_DATUM;
		out->values = values;
	}
	else if (s->types[i] == VD_BLOB && a->attlen > 0)
	{
		int stride = att_align_nominal(a->attlen, a->attalign);
		char *values = source_buffer((Size) n * stride, true);

		for (int j = 0; j < n; j++)
			if (!out->validity || (out->validity[j / 64] & (UINT64CONST(1) << (j % 64))))
				copy_fixed_blob(in, start + j, a->attlen, values + j * stride);
		out->layout = VEXEC_FIXED;
		out->width = a->attlen;
		out->stride = stride;
		out->values = values;
	}
	else if (a->attlen < 0)
	{
		const int32 *off = (const int32 *) in->data + start;
		int64	   *size = source_buffer(sizeof(int64), false);
		const void **buf = source_buffer(sizeof(void *), false);

		*size = off[n];
		*buf = in->bytes;
		out->values = off;
		out->buffers = buf;
		out->buffer_sizes = size;
		out->nbuffers = 1;
		out->layout = VEXEC_OFFSETS;
		if (text_payload(a->atttypid))
			out->flags = VEXEC_COL_TEXT_WHOLE;
	}
	else
	{
		out->layout = s->types[i] == VD_BOOL ? VEXEC_BYTE_BOOL : VEXEC_FIXED;
		out->width = out->stride = a->attlen;
		out->values = (const char *) in->data + start * a->attlen;
	}
}

static void
release_pin(void *arg)
{
	VDBatch    *batch = arg;

	for (int i = 0; i < VEXEC_SRC_MAX_STEPS; i++)
		vd_close(batch->pins[i]);
}

static void
count_rows(VDScan *s, int64 rows)
{
	Relation	rel = s->base.rs_rd;

	if (pgstat_should_count_relation(rel))
		rel->pgstat_info->counts.tuples_returned += rows;
}

static bool
src_next(void *state, VexecSourceBatch *batch)
{
	VDScan	   *s = state;
	MemoryContext ctx;
	MemoryContext old;
	VDBatch    *owner;
	int			start;
	int			n;

	if (s->pos >= s->stop && !claim(s))
		return false;
	load_vector(s, s->pos, false);
	start = s->pos - s->vector_start;
	n = Min(s->vector_rows - start, s->max_rows);
	if (s->batch)
	{
		ctx = s->batch->context;
		MemoryContextReset(ctx);
	}
	else
		ctx = AllocSetContextCreate(s->context, "vexec_duckdb batch", ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(ctx);
	s->batch = owner = source_buffer(sizeof(VDBatch), true);
	owner->context = ctx;
	batch->owner = owner;
	batch->nrows = n;
	batch->visible = NULL;
	if (s->list.ndead)
	{
		uint64 *visible = source_buffer(sizeof(uint64) * ((n + 63) / 64), true);
		int64 first = s->file->first + s->pos - s->file->start;

		for (int j = 0; j < n; j++)
			if (!vd_dead(&s->list, first + j))
				visible[j / 64] |= UINT64CONST(1) << (j % 64);
		batch->visible = visible;
	}
	batch->columns = source_buffer(sizeof(VexecColumn) * s->total_cols, true);
	for (int i = 0; i < s->ncols; i++)
		expose_column(s, i, start, n, &batch->columns[i]);
	if (s->tids)
	{
		ItemPointerData *tids = source_buffer(sizeof(ItemPointerData) * n, false);

		for (int j = 0; j < n; j++)
			vd_tid(&tids[j], s->file->first + (s->pos - s->file->start) + j);
		batch->tids = tids;
	}
	MemoryContextSwitchTo(old);
	s->pos += n;
	if (batch->visible)
	{
		int live = 0;

		for (int j = 0; j < n; j++)
			if (batch->visible[j / 64] & (UINT64CONST(1) << (j % 64)))
				live++;
		count_rows(s, live);
	}
	else
		count_rows(s, n);
	return true;
}

/* Each step can seek directly to its vector. An empty selection never
 * opens that step's reader, even for the first vector in a row group. */
static void
src_rest(void *state, VexecSourceBatch *batch, int index, const uint64 *selected)
{
	VDScan	   *s = state;
	VDScan	   *step = s->steps[index];
	VDBatch    *owner = batch->owner;
	int64		pos = s->pos - batch->nrows;
	MemoryContext old = MemoryContextSwitchTo(owner->context);

	load_vector(step, pos, false);
	for (int i = 0; i < step->ncols; i++)
		expose_column(step, i, pos - step->vector_start, batch->nrows,
					  &batch->columns[s->first_col[index] + i]);
	MemoryContextSwitchTo(old);
}

static void
src_retain(void *state, void *owner)
{
	VDScan	   *s = state;
	VDBatch    *batch = owner;

	if (batch->refs++ == 0)
	{
		for (int i = 0; i < s->nsteps; i++)
		{
			VDScan	   *step = s->steps[i];

			batch->pins[i] = step->reader;
			step->reader = NULL;
			step->file = NULL;
			step->vector_rows = 0;
		}
		batch->cleanup.func = release_pin;
		batch->cleanup.arg = batch;
		MemoryContextRegisterResetCallback(batch->context, &batch->cleanup);
		s->batch = NULL;
	}
}

static void
src_release(void *state, void *owner)
{
	VDBatch    *batch = owner;

	if (batch->refs && --batch->refs == 0)
		MemoryContextDelete(batch->context);
}

static void
src_rescan(void *state)
{
	vd_rescan((TableScanDesc) state, NULL, false, false, false, false);
}

static void
src_end(void *state)
{
	/* table_endscan owns the reader and any outstanding batches. */
}

static int
src_scan_figures(void *state, VexecSourceFigure *figures)
{
	const VDReaderProfile *p = ((VDScan *) state)->profile;

	if (!p)
		return 0;
	figures[0] = (VexecSourceFigure) {"vexec_duckdb.reader_opens", p->opens};
	figures[1] = (VexecSourceFigure) {"vexec_duckdb.reader_init_us", INSTR_TIME_GET_MICROSEC(p->elapsed)};
	return 2;
}

static bool
aggregate(void *state, int n, const VexecSourceAgg *reqs, VexecSourceAggAnswer *answers, int64 *rows)
{
	VDScan	   *s = state;

	for (int i = 0; i < n; i++)
		if (reqs[i].kind != VEXEC_SRC_AGG_ROWS)
			return false;
	if (s->list.ndead || s->pos < s->stop || !claim(s))
		return false;
	*rows = s->stop - s->pos;
	for (int i = 0; i < n; i++)
	{
		answers[i].isnull = false;
		answers[i].value = Int64GetDatum(*rows);
	}
	s->pos = s->stop;
	count_rows(s, *rows);
	return true;
}

static void
estimate(Relation rel, Snapshot snap, const VexecSourceSpec *spec, VexecSourceEstimate *est)
{
	VDList		l = vd_list(rel, snap);
	VDPruned	pruned = prune_groups(rel, &l, spec->quals);
	double		width = 0;

	for (int i = 0; i < spec->ncolumns; i++)
	{
		AttrNumber	att = spec->attnums[i];
		Form_pg_attribute a = TupleDescAttr(RelationGetDescr(rel), att - 1);
		int			w = a->attlen > 0 ? a->attlen : get_attavgwidth(RelationGetRelid(rel), att);

		width += w > 0 ? w : 32;
	}
	est->rows = Max(l.rows - pruned.rows - l.ndead, 0);
	est->bytes = Min(width * est->rows, (double) l.bytes);
	est->units = l.units - pruned.groups;
	est->flags = !l.ndead && spec->ncolumns == 0 && !(spec->flags & VEXEC_SRC_TIDS) ? VEXEC_EST_AGG_EXACT : 0;
	est->fetch = random_page_cost * Max(1, spec->ncolumns);
	if (est->size >= offsetof(VexecSourceEstimate, parallel_units) + sizeof(est->parallel_units))
	{
		int			range = parallel_ranges(&l);

		est->raw = width * est->rows;
		est->parallel_units = l.units - (range == VD_VECTOR ? pruned.vectors : pruned.groups);
	}
}

static void
estimate_basic(Relation rel, Snapshot snap, const VexecSourceSpec *spec, double *rows, double *bytes)
{
	VexecSourceEstimate est = {.size = sizeof(est)};

	estimate(rel, snap, spec, &est);
	*rows = est.rows;
	*bytes = est.bytes;
}

void
vd_scan_init(void)
{
	static const VexecSourceRoutine source = {
		.size = sizeof(VexecSourceRoutine),
		.minor = VEXEC_SOURCE_MINOR,
		.name = "vexec_duckdb",
		.am = &vd_am,
		.supports = supports,
		.begin = src_begin,
		.next = src_next,
		.next_rest = src_rest,
		.retain = src_retain,
		.release = src_release,
		.rescan = src_rescan,
		.end = src_end,
		.scan_figures = src_scan_figures,
		.estimate = estimate_basic,
		.estimate_ex = estimate,
		.aggregate = aggregate,
		.fetch_columns = fetch_columns,
		.tid_fetch_locality = true
	};

	vexec_register_source(&source);
}
