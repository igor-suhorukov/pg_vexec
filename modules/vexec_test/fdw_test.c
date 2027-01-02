/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* A deterministic test wrapper. Short batches, NULLs and pass-by-reference
 * values exercise the optional foreign reader independently of any server. */
#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "executor/executor.h"
#include "optimizer/pathnode.h"
#include "optimizer/planmain.h"
#include "optimizer/restrictinfo.h"
#include "utils/builtins.h"

#include "vexec_fdw_writer.h"

PG_FUNCTION_INFO_V1(vexec_test_fdw_handler);

#define TEST_ROWS 10007

static void
estimate(PlannerInfo *root, RelOptInfo *rel, Oid id)
{
	rel->rows = TEST_ROWS;
}

static void
paths(PlannerInfo *root, RelOptInfo *rel, Oid id)
{
	add_path(rel, (Path *) create_foreignscan_path(root, rel, NULL, rel->rows,
												   0, 0, rel->rows, NIL, NULL, NULL, NIL, NIL));
}

static ForeignScan *
plan_scan(PlannerInfo *root, RelOptInfo *rel, Oid id, ForeignPath *path,
		  List *tlist, List *clauses, Plan *outer)
{
	return make_foreignscan(tlist, extract_actual_clauses(clauses, false),
							rel->relid, NIL, NIL, NIL, NIL, outer);
}

static void
begin_scan(ForeignScanState *scan, int flags)
{
	TupleDesc	desc = scan->ss.ss_ScanTupleSlot->tts_tupleDescriptor;

	if (desc->natts != 3 || TupleDescAttr(desc, 0)->atttypid != INT4OID ||
		TupleDescAttr(desc, 1)->atttypid != INT4OID || TupleDescAttr(desc, 2)->atttypid != TEXTOID)
		elog(ERROR, "expected test columns (integer, integer, text)");
	scan->fdw_state = palloc0(sizeof(int));
}

static Datum
test_value(int row, AttrNumber att, bool *isnull)
{
	*isnull = att != 1 && row % 7 == 0;
	if (*isnull)
		return (Datum) 0;
	if (att == 3)
		return CStringGetTextDatum(psprintf("row-%d", row));
	return Int32GetDatum(att == 1 ? row % 11 : row);
}

static TupleTableSlot *
iterate(ForeignScanState *scan)
{
	TupleTableSlot *slot = scan->ss.ss_ScanTupleSlot;
	int		   *pos = scan->fdw_state;

	ExecClearTuple(slot);
	if (*pos == TEST_ROWS)
		return slot;
	++*pos;
	for (int i = 0; i < 3; ++i)
		slot->tts_values[i] = test_value(*pos, i + 1, &slot->tts_isnull[i]);
	return ExecStoreVirtualTuple(slot);
}

static int
next_columns(ForeignScanState *scan, int room, int ncols, VexecFdwColumn *cols)
{
	int		   *pos = scan->fdw_state;
	int			n = Min(137, Min(room, TEST_ROWS - *pos));

	/* Exercise the decline protocol on a single text column. */
	if (ncols == 1 && cols[0].attnum == 3)
		return -1;
	for (int i = 0; i < ncols; ++i)
		for (int j = 0; j < n; ++j)
			cols[i].values[j] = test_value(*pos + j + 1, cols[i].attnum, &cols[i].nulls[j]);
	*pos += n;
	return n;
}

static void
rescan(ForeignScanState *scan)
{
	*(int *) scan->fdw_state = 0;
}

static void
end_scan(ForeignScanState *scan)
{
	pfree(scan->fdw_state);
}

Datum
vexec_test_fdw_handler(PG_FUNCTION_ARGS)
{
	static const VexecFdwRoutine batch = {sizeof(batch), iterate, next_columns};
	FdwRoutine *fdw = makeNode(FdwRoutine);

	fdw->GetForeignRelSize = estimate;
	fdw->GetForeignPaths = paths;
	fdw->GetForeignPlan = plan_scan;
	fdw->BeginForeignScan = begin_scan;
	fdw->IterateForeignScan = iterate;
	fdw->ReScanForeignScan = rescan;
	fdw->EndForeignScan = end_scan;
	vexec_fdw_publish(&batch);
	PG_RETURN_POINTER(fdw);
}

PG_FUNCTION_INFO_V1(vexec_test_native_handler);

static TupleTableSlot *
iterate_native(ForeignScanState *scan)
{
	return iterate(scan);
}

typedef struct TestLoan
{
	bool		held;
	int			demand;
	int32		values[137];
} TestLoan;

static void
release_test_loan(void *arg)
{
	TestLoan   *loan = arg;

	Assert(loan->held);
	loan->held = false;
	memset(loan->values, 0, sizeof(loan->values));
}

static void
begin_native(ForeignScanState *scan, int flags)
{
	begin_scan(scan, flags);
	pfree(scan->fdw_state);
	scan->fdw_state = palloc0(MAXALIGN(sizeof(int)) + sizeof(TestLoan));
}

static void
end_native(ForeignScanState *scan)
{
	TestLoan   *loan = (TestLoan *) ((char *) scan->fdw_state + MAXALIGN(sizeof(int)));

	if (loan->held)
		elog(ERROR, "batch still held at end of scan");
	end_scan(scan);
}

static void
native_demand(ForeignScanState *scan, void *state, const VexecFdwDemand *demand)
{
	TestLoan   *loan = (TestLoan *) ((char *) scan->fdw_state + MAXALIGN(sizeof(int)));

	if (state || demand->room > Max(INT64CONST(1), demand->remaining) || demand->defer_decode)
		elog(ERROR, "invalid native demand");
	loan->demand = demand->room;
}

static int
native_next(ForeignScanState *scan, int room, int ncols,
			const VexecFdwRequest *req, VexecSourceBatch *out)
{
	int		   *pos = scan->fdw_state;
	int			n = Min(137, Min(room, TEST_ROWS - *pos));
	int			physical = n;
	TestLoan   *loan = (TestLoan *) ((char *) pos + MAXALIGN(sizeof(int)));

	if (loan->held)
		elog(ERROR, "previous batch still held");
	if (loan->demand != room)
		elog(ERROR, "native demand did not match request");
	loan->demand = 0;
	if (!n)
		return 0;
	if (ncols == 1 && req[0].attnum == 3 && room > n)
	{
		uint64	   *visible = palloc0_array(uint64, (n + 64) / 64);

		for (int i = 0; i < n; i++)
			visible[i / 64] |= UINT64CONST(1) << (i % 64);
		out->visible = visible;
		physical++;
	}
	loan->held = true;
	vexec_fdw_borrow(out, loan, release_test_loan);
	for (int j = 0; j < ncols; j++)
	{
		VexecColumn *c = &out->columns[j];
		uint64	   *valid = palloc0_array(uint64, (physical + 63) / 64);

		c->validity = valid;
		c->layout = req[j].attnum == 3 ? VEXEC_OFFSETS : VEXEC_FIXED;
		if (!(req[j].layouts & (1U << c->layout)))
			elog(ERROR, "missing native layout");
		if (c->layout == VEXEC_FIXED)
			c->width = c->stride = 4;
		if (req[j].attnum == 1)
		{
			VexecColumn *dict = palloc0(sizeof(*dict));
			int32	   *values = palloc_array(int32, 11);
			int32	   *codes = palloc_array(int32, n);

			dict->layout = VEXEC_FIXED;
			dict->width = dict->stride = 4;
			dict->values = values;
			for (int i = 0; i < 11; i++)
				values[i] = i;
			for (int i = 0; i < n; i++)
				codes[i] = (*pos + i + 1) % 11;
			c->validity = NULL;
			c->encoding = VEXEC_DICT;
			c->dictionary = dict;
			c->ndictionary = 11;
			c->codes = codes;
			continue;
		}
		if (req[j].attnum == 3)
		{
			int32	   *offsets = palloc0_array(int32, physical + 1);
			char	  **buffers = palloc_array(char *, 1);
			int64	   *sizes = palloc0_array(int64, 1);

			buffers[0] = palloc(physical * 16);
			for (int i = 0; i < physical; i++)
			{
				int			index = *pos + i + 1;

				if (index % 7)
				{
					valid[i / 64] |= UINT64CONST(1) << (i % 64);
					sizes[0] += sprintf(buffers[0] + offsets[i], "row-%d", index);
				}
				offsets[i + 1] = sizes[0];
			}
			c->values = offsets;
			c->buffers = (const void *const *) buffers;
			c->buffer_sizes = sizes;
			c->nbuffers = 1;
			continue;
		}
		c->values = loan->values;
		for (int i = 0; i < n; i++)
		{
			bool		null;
			Datum		d = test_value(*pos + i + 1, req[j].attnum, &null);

			if (!null)
				valid[i / 64] |= UINT64CONST(1) << (i % 64);
			loan->values[i] = DatumGetInt32(d);
		}
	}
	*pos += n;
	return physical;
}

Datum
vexec_test_native_handler(PG_FUNCTION_ARGS)
{
	static const VexecFdwRoutineV2 batch = {sizeof(batch), iterate_native, native_next, false};
	static const VexecFdwCapabilities caps = {
		sizeof(caps), iterate_native, &batch, VEXEC_FDW_SAFE_READAHEAD | VEXEC_FDW_EXACT_DEMAND, native_demand
	};
	FdwRoutine *fdw = (FdwRoutine *) DatumGetPointer(vexec_test_fdw_handler(fcinfo));

	fdw->BeginForeignScan = begin_native;
	fdw->EndForeignScan = end_native;
	fdw->IterateForeignScan = iterate_native;
	vexec_fdw_publish_v2(&batch);
	vexec_fdw_publish_capabilities(&caps);
	PG_RETURN_POINTER(fdw);
}

/* A row-only handler and an independently installed adapter. The scan
 * state contains only the original row cursor. */
PG_FUNCTION_INFO_V1(vexec_test_row_handler);
PG_FUNCTION_INFO_V1(vexec_test_attach_reader);

static TupleTableSlot *
iterate_plain(ForeignScanState *scan)
{
	return iterate(scan);
}

Datum
vexec_test_row_handler(PG_FUNCTION_ARGS)
{
	FdwRoutine *fdw = (FdwRoutine *) DatumGetPointer(vexec_test_fdw_handler(fcinfo));

	fdw->IterateForeignScan = iterate_plain;
	PG_RETURN_POINTER(fdw);
}

typedef struct AttachedReader
{
	int		   *pos;
	int			count;
	const VexecFdwRequest *request;
	TupleDesc	desc;
} AttachedReader;

static void *
open_attached(ForeignScanState *scan, int count, const VexecFdwRequest *req)
{
	AttachedReader *s = palloc(sizeof(*s));

	s->pos = scan->fdw_state;
	s->count = count;
	s->request = req;
	s->desc = scan->ss.ss_ScanTupleSlot->tts_tupleDescriptor;
	return s;
}

static int
read_attached(void *state, int room, VexecSourceBatch *out)
{
	AttachedReader *s = state;
	int			rows = Min(room, TEST_ROWS - *s->pos);

	for (int j = 0; j < s->count; j++)
	{
		const VexecFdwRequest *req = &s->request[j];
		Form_pg_attribute att = TupleDescAttr(s->desc, req->attnum - 1);
		VexecColumn *col = &out->columns[j];

		vexec_fdw_allocate(col, att, room, req->layouts);
		for (int i = 0; i < rows; i++)
		{
			bool		null;
			Datum		d = test_value(*s->pos + i + 1, req->attnum, &null);

			if (!null)
				vexec_fdw_write(col, att, i, d, false);
		}
	}
	*s->pos += rows;
	return rows;
}

Datum
vexec_test_attach_reader(PG_FUNCTION_ARGS)
{
	static const VexecFdwAdapter adapter = {
		sizeof(adapter), "test external reader", iterate_plain, open_attached, read_attached, NULL, false
	};

	vexec_fdw_publish_adapter(&adapter);
	PG_RETURN_VOID();
}
