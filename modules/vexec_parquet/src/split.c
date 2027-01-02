/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2027 Igor Suhorukov (pg_vexec) */
/* Native columnar COPY provider. A planner sees one object or one committed
 * Iceberg table. An executor opens the assigned data file and keeps the
 * original row numbers for position and equality delete processing. */
#include "postgres.h"

#include "executor/executor.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/memutils.h"

#include "vexec_copy.h"
#include "vexec_parquet.h"

static void
plan_groups(const VexecCopyRequest *req, VpqListing *l, int index, int64 snapshot,
			VpqTable *t)
{
	VpqFileEntry *file = &l->files[index];
	VexecCopySplit part = {snapshot, index, 0, 0};
	int64		weight = 0;
	int64	   *bytes = vpq_split_groups(l, t, file);

	for (int i = 0; i < file->nunits; ++i)
	{
		/* Each group stays whole, even if it exceeds the requested size. */
		if (bytes[i] > PG_INT64_MAX - weight)
			elog(ERROR, "columnar split exceeds size limit");
		weight += bytes[i];
		part.count++;
		if (weight >= req->target_bytes || i + 1 == file->nunits)
		{
			req->emit(req->context, &part, file->path, weight);
			part.first += part.count;
			part.count = 0;
			weight = 0;
		}
	}
	if (file->nunits == 0)
		req->emit(req->context, &part, file->path, 0);
}

static void
scan_groups(const VexecCopyRequest *req, VpqTable *t, VpqListing *l, const VexecCopySplit *part)
{
	VpqFileEntry *file = &l->files[part->file];
	TableScanDesc scan;
	TupleTableSlot *slot;
	TupleTableSlot *batch[256];
	int			n = 0;

	vpq_iceberg_fetch_groups(l, file);
	if (part->first < 0 || part->count < 0 || part->first > file->nunits ||
		part->count > file->nunits - part->first || (!part->count && file->nunits))
		elog(ERROR, "invalid Parquet row group assignment");

	l->nunits = part->count;
	l->units = MemoryContextAlloc(l->cxt, sizeof(VpqUnitRef) * Max(1, part->count));
	for (int g = 0; g < part->count; ++g)
		l->units[g] = (VpqUnitRef) {part->file, part->first + g};

	scan = vpq_split_scan_begin(t, req->desc, l);
	slot = MakeSingleTupleTableSlot(req->desc, &TTSOpsVirtual);
	for (size_t i = 0; i < lengthof(batch); i++)
		batch[i] = MakeSingleTupleTableSlot(req->desc, &TTSOpsMinimalTuple);
	while (vpq_scan_getnextslot(scan, ForwardScanDirection, slot))
	{
		ExecCopySlot(batch[n++], slot);
		if (n == (int) lengthof(batch))
		{
			CHECK_FOR_INTERRUPTS();
			req->batch(req->context, batch, n);
			n = 0;
		}
	}
	if (n)
		req->batch(req->context, batch, n);
	for (size_t i = 0; i < lengthof(batch); i++)
		ExecDropSingleTupleTableSlot(batch[i]);
	ExecDropSingleTupleTableSlot(slot);
	vpq_scan_end(scan);
}

static void
run_split(const VexecCopyRequest *req, const VexecCopySplit *part)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext, "vexec copy split",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext old = MemoryContextSwitchTo(cxt);
	vpq_split_io io = {req->context, req->read_at};
	VpqTable   *t = palloc0_object(VpqTable);
	VpqListing *l;
	int64		snapshot = -1;
	int64		size;
	static bool active;

	if (active || !req->read_at || !req->desc || !req->location ||
		(part ? !req->batch : !req->emit || !req->begin_file || req->target_bytes <= 0))
		elog(ERROR, "invalid or nested columnar split request");
	t->external = true;
	t->utf8 = true;
	t->cxt = cxt;
	t->opts.location = pstrdup(req->location);
	t->opts.iceberg = req->iceberg;
	/* The metadata object is pinned. Re-resolve the same selector: a branch
	 * projects the current schema, while an explicit ID projects history. */
	t->opts.iceberg_snapshot_id = req->snapshot;
	t->opts.iceberg_ref = (char *) req->ref;
	vpq_describe_columns(t, req->desc);
	for (int i = 0; i < t->natts; i++)
	{
		t->cols[i].notnull = false;
		t->cols[i].missing_null = req->iceberg;
	}
	vpq_engine_ready();
	active = true;
	PG_TRY();
	{
		vpq_set_split_io(&io);
		size = req->read_at(req->context, req->location, 0, 0, NULL);
		if (size < 0)
			elog(ERROR, "failed to pin columnar COPY input");
		l = vpq_split_listing(t, size);
		if (t->iceberg)
			snapshot = vpq_snapshot_id(t->iceberg);
		if (part)
		{
			if (part->snapshot != snapshot)
				elog(ERROR, "changed Iceberg snapshot");
			if (part->file == -1 && !l->nfiles && !part->count)
				vpq_listing_release(l);
			else if (part->file < 0 || part->file >= l->nfiles)
				elog(ERROR, "invalid columnar COPY file number");
			else
				scan_groups(req, t, l, part);
		}
		else
		{
			for (int i = 0; i < l->nfiles; ++i)
			{
				CHECK_FOR_INTERRUPTS();
				req->begin_file(req->context);
				if (t->iceberg && vpq_split_deletes(t->iceberg, i, &io) != VPQ_OK)
					elog(ERROR, "cannot pin Iceberg delete file");
				plan_groups(req, l, i, snapshot, t);
			}
			if (!l->nfiles)
			{
				VexecCopySplit empty = {snapshot, -1, 0, 0};

				req->emit(req->context, &empty, "", 0);
			}
			vpq_listing_release(l);
		}
	}
	PG_FINALLY();
	{
		vpq_set_split_io(NULL);
		active = false;
		MemoryContextSwitchTo(old);
		MemoryContextDelete(cxt);
	}
	PG_END_TRY();
}

static void
plan_splits(const VexecCopyRequest *req)
{
	run_split(req, NULL);
}

void
vpq_split_init(void)
{
	static const VexecCopyProvider api = {1, plan_splits, run_split};
	void	  **slot = find_rendezvous_variable(VEXEC_COPY_API);

	if (*slot)
		elog(ERROR, "duplicate columnar COPY provider");
	*slot = (void *) &api;
}
