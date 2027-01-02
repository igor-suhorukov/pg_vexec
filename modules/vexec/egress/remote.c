/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Send a large integer projection without allocating a C string and running
 * the encoding conversion for each decimal value. PostgreSQL still owns
 * query execution, RowDescription, message framing, and portal cleanup.
 */
#include "postgres.h"

#include "access/printtup.h"
#include "catalog/pg_proc_d.h"
#include "executor/executor.h"
#include "libpq/pqformat.h"
#include "libpq/protocol.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "pgtime.h"
#include "tcop/pquery.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/datetime.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/timestamp.h"

#include "gp_core_api.h"
#include "motion/motion.h"
#include "egress/egress.h"
#include "expr/kernel.h"

typedef struct IntegerReceiver
{
	DestReceiver pub;
	DestReceiver *native;
	TupleDesc	desc;
	TupleDesc	checked;
	StringInfoData row;
	int			timecol;
	FmgrInfo	time_out;
	TimestampTz last_time;
	pg_tz	   *zone;
	int			style;
	int			order;
	int			length;
	char		formatted[MAXDATELEN + 1];
} IntegerReceiver;

static void
integer_startup(DestReceiver *self, int operation, TupleDesc desc)
{
	IntegerReceiver *r = (IntegerReceiver *) self;

	r->native->rStartup(r->native, operation, desc);
	initStringInfo(&r->row);
	if (r->timecol >= 0)
		fmgr_info(F_TIMESTAMPTZ_OUT, &r->time_out);
}

static void
integer_shutdown(DestReceiver *self)
{
	IntegerReceiver *r = (IntegerReceiver *) self;

	pfree(r->row.data);
	r->native->rShutdown(r->native);
}

/* Use int4out's own conversion directly in the message buffer. pg_ltoa
 * writes at most eleven bytes and a terminator. A following field replaces
 * the terminator, which is never part of the transmitted value. */
static inline void
write_integers(StringInfo row, TupleTableSlot *slot, int start, int end)
{
	enlargeStringInfo(row, (end - start) * (sizeof(uint32) + 12));
	for (int i = start; i < end; i++)
	{
		if (slot->tts_isnull[i])
			pq_writeint32(row, -1);
		else
		{
			int len = pg_ltoa(DatumGetInt32(slot->tts_values[i]),
							  row->data + row->len + sizeof(uint32));

			pq_writeint32(row, len);
			row->len += len;
		}
	}
}

/* Nearby readings often share an instant. Cache only the most recent
 * conversion, including the settings used by timestamptz_out. The cached
 * bytes are in server encoding and live only for this executor run. */
static void
write_time(IntegerReceiver *r, Datum value)
{
	TimestampTz time = DatumGetTimestampTz(value);

	if (!r->length || r->last_time != time || r->zone != session_timezone ||
		r->style != DateStyle || r->order != DateOrder)
	{
		char *text = OutputFunctionCall(&r->time_out, value);

		r->length = strlen(text);
		Assert(r->length <= MAXDATELEN);
		memcpy(r->formatted, text, r->length + 1);
		pfree(text);
		r->last_time = time;
		r->zone = session_timezone;
		r->style = DateStyle;
		r->order = DateOrder;
	}
	pq_sendcountedtext(&r->row, r->formatted, r->length);
}

static bool
integer_receive(TupleTableSlot *slot, DestReceiver *self)
{
	IntegerReceiver *r = (IntegerReceiver *) self;
	StringInfo row = &r->row;
	TupleDesc desc = slot->tts_tupleDescriptor;
	int n = desc->natts;
	int t = r->timecol;

	/* Gather can alternate between worker and leader slots. */
	if (desc != r->checked)
	{
		if (n != r->desc->natts)
			return r->native->receiveSlot(slot, r->native);
		for (int i = 0; i < n; i++)
			if (TupleDescAttr(desc, i)->atttypid != TupleDescAttr(r->desc, i)->atttypid)
				return r->native->receiveSlot(slot, r->native);
		r->checked = desc;
	}

	slot_getallattrs(slot);
	pq_beginmessage_reuse(row, PqMsg_DataRow);
	pq_writeint16(row, n);
	if (t >= 0)
	{
		write_integers(row, slot, 0, t);
		if (slot->tts_isnull[t])
			pq_sendint32(row, -1);
		else
			write_time(r, slot->tts_values[t]);
	}
	write_integers(row, slot, t + 1, n);
	pq_endmessage_reuse(row);
	return true;
}

static bool
standard_output(Oid type, Oid expected)
{
	Oid output;
	bool varlena;

	getTypeOutputInfo(type, &output, &varlena);
	return output == expected && vexec_kernel_permitted(output) &&
		object_aclcheck(ProcedureRelationId, output, GetUserId(), ACL_EXECUTE) == ACLCHECK_OK;
}

DestReceiver *
vexec_remote_receiver(QueryDesc *query)
{
	DestReceiver *dest = query->dest;
	TupleDesc desc = query->tupDesc;
	IntegerReceiver *r;
	DestReceiver *native;
	const GpCoreApi *core;
	int t = -1;
	bool matches;

	/* Only the active unnamed SELECT's own receiver. In particular a FETCH
	 * can use a different portal's formats. Never guess the format of a
	 * binary column or reach into printtup's private receiver structure. */
	if (!vexec_enable_scan || query->operation != CMD_SELECT || query->already_executed ||
		!query->planstate || (!IsA(query->planstate, GatherState) &&
							 !IsA(query->planstate, BitmapHeapScanState)) ||
		query->planstate->plan->plan_rows < vexec_min_rows ||
		!ActivePortal || ActivePortal->queryDesc != query || ActivePortal->name[0] ||
		ActivePortal->strategy != PORTAL_ONE_SELECT || !ActivePortal->formats ||
		ActivePortal->tupDesc != desc || desc->natts < 2 ||
		pg_get_client_encoding() != GetDatabaseEncoding())
		return dest;
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(desc, i);

		if (ActivePortal->formats[i] || attr->attisdropped)
			return dest;
		if (attr->atttypid == TIMESTAMPTZOID && t < 0)
			t = i;
		else if (attr->atttypid != INT4OID)
			return dest;
	}
	core = vexec_gp_core();
	if ((core && !core->is_single_node()) || !standard_output(INT4OID, F_INT4OUT) ||
		(t >= 0 && !standard_output(TIMESTAMPTZOID, F_TIMESTAMPTZ_OUT)))
		return dest;
	native = printtup_create_DR(dest->mydest);
	matches = native->receiveSlot == dest->receiveSlot && native->rStartup == dest->rStartup &&
		native->rShutdown == dest->rShutdown && native->rDestroy == dest->rDestroy;
	native->rDestroy(native);
	if (!matches)
		return dest;

	r = MemoryContextAllocZero(query->estate->es_query_cxt, sizeof(*r));
	r->pub.mydest = dest->mydest;
	r->pub.rStartup = integer_startup;
	r->pub.receiveSlot = integer_receive;
	r->pub.rShutdown = integer_shutdown;
	r->native = dest;
	r->desc = desc;
	r->timecol = t;
	elog(DEBUG1, "vexec: direct integer result output");
	return &r->pub;
}
