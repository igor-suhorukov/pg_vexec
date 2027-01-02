/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Incremental external maintenance without source-specific change metadata.
 * Merge exact row images with multiplicity. The old image carries its TID.
 * Stage unmatched new rows until every delete is visible to unique indexes. */
#include "postgres.h"

#include "access/tableam.h"
#include "catalog/namespace.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "utils/fmgroids.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/tuplesort.h"

#include "matview.h"

typedef struct DeltaReceiver
{
	DestReceiver dest;
	TupleDesc	desc;
	TupleTableSlot *pair;
	MemoryContext scratch;
	Tuplesortstate *sort;
	bool		old;
} DeltaReceiver;

/* Both sides carry the named row type of the view, even if the plan's
 * descriptor is anonymous. Inline external TOAST references before sorting. */
static bool
collect_row(TupleTableSlot *input, DestReceiver *dest)
{
	DeltaReceiver *r = (DeltaReceiver *) dest;
	TupleTableSlot *pair = r->pair;
	MemoryContext save;
	HeapTuple	tuple;

	CHECK_FOR_INTERRUPTS();
	MemoryContextReset(r->scratch);
	save = MemoryContextSwitchTo(r->scratch);
	ExecClearTuple(pair);
	slot_getallattrs(input);
	tuple = heap_form_tuple(r->desc, input->tts_values, input->tts_isnull);
	pair->tts_values[0] = heap_copy_tuple_as_datum(tuple, r->desc);
	pair->tts_isnull[0] = false;
	pair->tts_values[1] = PointerGetDatum(&input->tts_tid);
	pair->tts_isnull[1] = !r->old;
	ExecStoreVirtualTuple(pair);
	tuplesort_puttupleslot(r->sort, pair);
	MemoryContextSwitchTo(save);
	return true;
}

static void
stage_row(Tuplestorestate *pending, TupleDesc desc, Datum image, Datum *values, bool *nulls)
{
	HeapTupleData tuple = {0};

	tuple.t_data = DatumGetHeapTupleHeader(image);
	tuple.t_len = HeapTupleHeaderGetDatumLength(tuple.t_data);
	heap_deform_tuple(&tuple, desc, values, nulls);
	tuplestore_putvalues(pending, desc, values, nulls);
}

Tuplestorestate *
vexec_matview_delta(Relation view, PlannedStmt *plan, const char *sql)
{
	TupleDesc	desc = RelationGetDescr(view);
	TupleDesc	pair = CreateTemplateTupleDesc(2);
	DeltaReceiver r = {0};
	AttrNumber	column = 1;
	Oid			op = OpernameGetOprid(list_make2(makeString("pg_catalog"), makeString("*<")),
									   RECORDOID, RECORDOID);
	Oid			coll = InvalidOid;
	bool		nulls_first = false;
	Tuplesortstate *sorts[2];
	TupleTableSlot *slots[2];
	TupleTableSlot *old = table_slot_create(view, NULL);
	TableScanDesc scan;
	QueryDesc  *qd;
	Tuplestorestate *pending = tuplestore_begin_heap(false, false, work_mem);
	Datum	   *values = palloc_array(Datum, desc->natts);
	bool	   *nulls = palloc_array(bool, desc->natts);
	FmgrInfo	compare;
	bool		left;
	bool		right;

	TupleDescInitEntry(pair, 1, "image", desc->tdtypeid, -1, 0);
	TupleDescInitEntry(pair, 2, "tid", TIDOID, -1, 0);
	TupleDescFinalize(pair);
	for (int i = 0; i < 2; i++)
	{
		sorts[i] = tuplesort_begin_heap(pair, 1, &column, &op, &coll, &nulls_first,
										work_mem / 2, NULL, TUPLESORT_NONE);
		slots[i] = MakeSingleTupleTableSlot(pair, &TTSOpsMinimalTuple);
	}
	r.dest = *None_Receiver;
	r.dest.receiveSlot = collect_row;
	r.dest.mydest = DestTransientRel;
	r.desc = desc;
	r.pair = MakeSingleTupleTableSlot(pair, &TTSOpsVirtual);
	r.scratch = AllocSetContextCreate(CurrentMemoryContext, "external row image", ALLOCSET_SMALL_SIZES);
	r.old = true;
	r.sort = sorts[0];
	scan = table_beginscan(view, GetActiveSnapshot(), 0, NULL, 0);
	while (table_scan_getnextslot(scan, ForwardScanDirection, old))
		collect_row(old, &r.dest);
	ExecDropSingleTupleTableSlot(old);
	table_endscan(scan);
	tuplesort_performsort(sorts[0]);

	r.old = false;
	r.sort = sorts[1];
	qd = CreateQueryDesc(plan, sql, GetActiveSnapshot(), InvalidSnapshot, &r.dest, NULL, NULL, 0);
	ExecutorStart(qd, 0);
	ExecutorRun(qd, ForwardScanDirection, 0);
	ExecutorFinish(qd);
	ExecutorEnd(qd);
	FreeQueryDesc(qd);
	tuplesort_performsort(sorts[1]);

	fmgr_info(F_BTRECORDIMAGECMP, &compare);
	left = tuplesort_gettupleslot(sorts[0], true, false, slots[0], NULL);
	right = tuplesort_gettupleslot(sorts[1], true, false, slots[1], NULL);
	while (left || right)
	{
		MemoryContext save;
		bool		isnull;
		Datum		a = left ? slot_getattr(slots[0], 1, &isnull) : 0;
		Datum		b = right ? slot_getattr(slots[1], 1, &isnull) : 0;
		int			order;

		CHECK_FOR_INTERRUPTS();
		MemoryContextReset(r.scratch);
		save = MemoryContextSwitchTo(r.scratch);
		order = !left ? 1 : !right ? -1 : DatumGetInt32(FunctionCall2(&compare, a, b));
		if (order < 0)
		{
			Datum		tid = slot_getattr(slots[0], 2, &isnull);

			simple_table_tuple_delete(view, (ItemPointer) DatumGetPointer(tid), GetActiveSnapshot());
		}
		else if (order > 0)
			stage_row(pending, desc, b, values, nulls);
		MemoryContextSwitchTo(save);
		if (order <= 0)
			left = tuplesort_gettupleslot(sorts[0], true, false, slots[0], NULL);
		if (order >= 0)
			right = tuplesort_gettupleslot(sorts[1], true, false, slots[1], NULL);
	}
	for (int i = 0; i < 2; i++)
	{
		ExecDropSingleTupleTableSlot(slots[i]);
		tuplesort_end(sorts[i]);
	}
	ExecDropSingleTupleTableSlot(r.pair);
	MemoryContextDelete(r.scratch);
	FreeTupleDesc(pair);
	return pending;
}
