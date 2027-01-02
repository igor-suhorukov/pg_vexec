/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2027 Igor Suhorukov (pg_vexec) */
/*
 * Optional PostgreSQL simple query exchange. The authenticated Flight worker
 * executes the portal itself. The backend formats the control messages, while
 * query data still goes through vexec's Arrow receiver. Each FlightData carries
 * one tagged application metadata item. A query can have several schemas.
 */
#include "postgres.h"

#include "access/printtup.h"
#include "access/xact.h"
#include "commands/async.h"
#include "commands/event_trigger.h"
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "libpq/protocol.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "parser/analyze.h"
#include "pgstat.h"
#include "tcop/fastpath.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/timeout.h"

#include "session.h"

typedef Arrow__Flight__Protocol__FlightData PgFlightData;

/* Never run HTTP/2 inside EmitErrorReport. Accumulate client-visible
 * fields only, in call memory that survives AbortCurrentTransaction. */
static struct
{
	const PQcommMethods *methods;
	CommandDest dest;
	StringInfoData messages;
	bool		active;
	bool		reporting;
	Port	   *saved_port;
} exchange;

/* Notifications arriving between RPCs wait here for the next exchange. */
static StringInfo pending;

static void send_controls(FlightCall *call);
static void receive_copy(FlightCall *call);
static void finish_copy(void);

static int
control_message(char type, const char *data, size_t len)
{
	StringInfo	buf = exchange.active ? &exchange.messages : pending;

	if (!exchange.active && buf->len + len > 8 * 1024 * 1024)
		ereport(FATAL, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("pending Flight session messages exceed 8 MiB")));

	pq_sendbyte(buf, type);
	pq_sendint32(buf, len + 4);
	appendBinaryStringInfo(buf, data, len);
	if (exchange.active && type == PqMsg_CopyInResponse)
	{
		send_controls(flight_session->call);
		receive_copy(flight_session->call);
	}
	else if (exchange.active && type == PqMsg_CopyData && buf->len >= 65536)
		send_controls(flight_session->call);
	return 0;
}

static void
control_noblock(char type, const char *data, size_t len)
{
	(void) control_message(type, data, len);
}

static void control_reset(void) {}
static int control_flush(void) { return 0; }
static bool control_pending(void) { return false; }

static const PQcommMethods exchange_methods = {
	.comm_reset = control_reset,
	.flush = control_flush,
	.flush_if_writable = control_flush,
	.is_send_pending = control_pending,
	.putmessage = control_message,
	.putmessage_noblock = control_noblock
};

/* The worker can be idle without an open RPC. Keep draining PostgreSQL's
 * shared notification queue on latch wakeups even in that state. */
static void
session_messages(bool login)
{
	const PQcommMethods *saved = PqCommMethods;
	CommandDest dest = whereToSendOutput;
	MemoryContext old = MemoryContextSwitchTo(flight_session->callcxt);

	if (!pending)
	{
		MemoryContextSwitchTo(flight_session->mcxt);
		pending = makeStringInfo();
		MemoryContextSwitchTo(flight_session->callcxt);
	}
	PG_TRY();
	{
		PqCommMethods = &exchange_methods;
		whereToSendOutput = DestRemote;
		if (login)
			EventTriggerOnLogin();
		else
			ProcessNotifyInterrupt(false);
	}
	PG_FINALLY();
	{
		PqCommMethods = saved;
		whereToSendOutput = dest;
		MemoryContextSwitchTo(old);
	}
	PG_END_TRY();
}

void
flight_pg_login(void)
{
	SetCurrentStatementStartTimestamp();
	session_messages(true);
}

void
flight_pg_idle(void)
{
	if (notifyInterruptPending && pending && !IsTransactionOrTransactionBlock())
		session_messages(false);
}

static void
send_item(FlightCall *call, StringInfo buf)
{
	PgFlightData frame = ARROW__FLIGHT__PROTOCOL__FLIGHT_DATA__INIT;
	FlightPiece piece;
	bool		sent;

	frame.app_metadata.data = (uint8_t *) buf->data;
	frame.app_metadata.len = buf->len;
	piece.len = protobuf_c_message_get_packed_size(&frame.base);
	piece.data = palloc(piece.len);
	protobuf_c_message_pack(&frame.base, (uint8_t *) piece.data);
	sent = h2_call_send(call, &piece, 1);
	pfree((void *) piece.data);
	if (!sent)
		flight_error(GRPC_CANCELLED, ERRCODE_CONNECTION_FAILURE, "the client ended the exchange");
}

static void
send_controls(FlightCall *call)
{
	if (exchange.messages.len > 1)
	{
		send_item(call, &exchange.messages);
		resetStringInfo(&exchange.messages);
		appendStringInfoChar(&exchange.messages, 'P');
	}
}

/*
 * COPY FROM reads frontend frames via pq_getmessage. Supply a bounded,
 * already decrypted input buffer on a temporary Port. Never allow PQ to
 * read Flight's HTTP/2 socket, even on malformed or incomplete input.
 * Frame lengths are constructed locally. Retain only the payloads.
 */
#define PG_EXCHANGE_COPY_LIMIT (64 * 1024 * 1024)

static void
receive_copy(FlightCall *call)
{
	StringInfoData input;
	StringInfoData wire;
	MemoryContext old = MemoryContextSwitchTo(flight_session->callcxt);
	Port	   *port;

	initStringInfo(&input);
	initStringInfo(&wire);
	for (;;)
	{
		PgFlightData *frame;
		ProtobufCBinaryData data;
		char		type;

		if (!h2_call_read(call, &input))
			flight_error(GRPC_INVALID_ARGUMENT, ERRCODE_PROTOCOL_VIOLATION, "COPY ended without CopyDone");
		frame = arrow__flight__protocol__flight_data__unpack(flight_pb_allocator(),
														   input.len, (uint8_t *) input.data);
		if (!frame || frame->app_metadata.len == 0)
			flight_error(GRPC_INVALID_ARGUMENT, ERRCODE_PROTOCOL_VIOLATION, "invalid COPY frame");
		data = frame->app_metadata;
		type = data.data[0];
		if (type == PqMsg_CopyFail)
			ereport(ERROR, (errcode(ERRCODE_QUERY_CANCELED), errmsg("COPY from stdin failed: client aborted")));
		if (type != PqMsg_CopyData && (type != PqMsg_CopyDone || data.len != 1))
			flight_error(GRPC_INVALID_ARGUMENT, ERRCODE_PROTOCOL_VIOLATION, "expected CopyData or CopyDone");
		if (data.len + 4 + wire.len > PG_EXCHANGE_COPY_LIMIT)
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("Flight COPY input exceeds 64 MiB")));
		pq_sendbyte(&wire, type);
		pq_sendint32(&wire, data.len + 3);
		appendBinaryStringInfo(&wire, (char *) data.data + 1, data.len - 1);
		arrow__flight__protocol__flight_data__free_unpacked(frame, flight_pb_allocator());
		if (type == PqMsg_CopyDone)
			break;
	}
	pfree(input.data);
	port = palloc(sizeof(Port));
	*port = *MyProcPort;
	port->sock = PGINVALID_SOCKET;
	port->ssl_in_use = false;
	port->raw_buf = wire.data;
	port->raw_buf_remaining = wire.len;
	port->raw_buf_consumed = 0;
	exchange.saved_port = MyProcPort;
	MyProcPort = port;
	MemoryContextSwitchTo(old);
}

/* An early type conversion error can leave a partial COPY in pqcomm's
 * read-ahead buffer. Drain only bytes already there before the next call. */
static void
finish_copy(void)
{
	if (exchange.saved_port)
	{
		char		discard[1024];

		pfree(MyProcPort->raw_buf);
		pfree(MyProcPort);
		MyProcPort = exchange.saved_port;
		exchange.saved_port = NULL;
		if (!pq_is_reading_msg())
			pq_startmsgread();
		while (pq_buffer_remaining_data() > 0)
			pq_getbytes(discard, Min(pq_buffer_remaining_data(), sizeof(discard)));
		pq_endmsgread();
	}
}

static void
send_arrow(void *arg, const VexecEgressMessage *msg)
{
	StringInfoData buf;

	send_controls(arg);
	initStringInfo(&buf);
	appendStringInfoChar(&buf, 'A');
	appendBinaryStringInfo(&buf, msg->prefix, 8);
	appendBinaryStringInfo(&buf, msg->metadata, msg->metadata_len);
	for (int i = 0; i < msg->npieces; i++)
		appendBinaryStringInfo(&buf, msg->pieces[i].data, msg->pieces[i].len);
	send_item(arg, &buf);
	pfree(buf.data);
	CHECK_FOR_INTERRUPTS();
}

static void
restore_output(void)
{
	finish_copy();
	PqCommMethods = exchange.methods;
	whereToSendOutput = exchange.dest;
	exchange.active = false;
}

/* Called after the session loop has emitted the error and aborted. A
 * PostgreSQL SQL error is part of the exchange. A transport error is not. */
bool
flight_pg_error(FlightCall *call)
{
	if (!exchange.active)
		return false;
	if (flight_session->pg_extended)
	{
		flight_session->pg_extended = false;
		flight_session->pg_skip = true;
	}
	control_message(PqMsg_ReadyForQuery, (char[]) {TransactionBlockStatusCode()}, 1);
	restore_output();
	if (h2_call_gone(call))
		return false;
	send_controls(call);
	return true;
}

bool
flight_pg_transaction_exit(Node *stmt)
{
	if (IsA(stmt, TransactionStmt))
	{
		TransactionStmtKind kind = ((TransactionStmt *) stmt)->kind;

		return kind == TRANS_STMT_COMMIT || kind == TRANS_STMT_PREPARE ||
			kind == TRANS_STMT_ROLLBACK || kind == TRANS_STMT_ROLLBACK_TO;
	}
	return false;
}

/* A rewrite rule can return rows even for a portal without a known
 * descriptor. In that case the executor supplies it at receiver startup.
 * Use a fresh Arrow schema for each such result. */
typedef struct
{
	DestReceiver pub;
	DestReceiver *inner;
	FlightCall *call;
} LateReceiver;

static DestReceiver *
result_receiver(FlightCall *call, TupleDesc desc, List *targetlist, int16 *formats, bool describe)
{
	VexecEgressField *fields;
	DestReceiver *dest;

	if (describe)
	{
		StringInfoData buf;

		initStringInfo(&buf);
		SendRowDescriptionMessage(&buf, desc, targetlist, formats);
		pfree(buf.data);
	}
	/* RowDescription reports PostgreSQL wire formats. Use native Arrow
	 * columns for ordinary results, preserving explicit binary Bind/FETCH
	 * requests even when the session asks for PostgreSQL display text. */
	fields = palloc0(sizeof(*fields) * Max(1, desc->natts));
	for (int i = 0; i < desc->natts; i++)
	{
		if (formats && formats[i])
		{
			/* Native bytea and binary Bind both use Arrow binary. An
			 * Execute can arrive without a Describe in this RPC. */
			static const char *const keys[] = {"pg_format"};
			static const char *const values[] = {"binary"};

			fields[i].format = "z";
			fields[i].nmetadata = 1;
			fields[i].keys = keys;
			fields[i].values = values;
		}
		else if (flight_result_format)
			fields[i].format = "u";
	}
	if (VEXEC_EGRESS_HAS(flight_session->egress, bind_formats))
		flight_session->egress->bind_formats(desc, fields, false);
	dest = flight_session->egress->receiver(send_arrow, call, fields, desc->natts);
	pfree(fields);
	return dest;
}

static void
late_start(DestReceiver *self, int operation, TupleDesc desc)
{
	LateReceiver *r = (LateReceiver *) self;

	r->inner = result_receiver(r->call, desc, NIL, NULL, true);
	r->inner->rStartup(r->inner, operation, desc);
}

static bool
late_slot(TupleTableSlot *slot, DestReceiver *self)
{
	LateReceiver *r = (LateReceiver *) self;

	return r->inner->receiveSlot(slot, r->inner);
}

static void
late_shutdown(DestReceiver *self)
{
	LateReceiver *r = (LateReceiver *) self;

	r->inner->rShutdown(r->inner);
	r->inner->rDestroy(r->inner);
	r->inner = NULL;
}

static void
late_destroy(DestReceiver *self)
{
	pfree(self);
}

static DestReceiver *
flight_pg_receiver(FlightCall *call, Portal portal, bool describe)
{
	LateReceiver *r;

	if (portal->tupDesc)
		return result_receiver(call, portal->tupDesc, FetchPortalTargetList(portal),
							   portal->formats, describe);
	r = palloc0(sizeof(*r));
	r->pub.receiveSlot = late_slot;
	r->pub.rStartup = late_start;
	r->pub.rShutdown = late_shutdown;
	r->pub.rDestroy = late_destroy;
	r->pub.mydest = DestNone;
	r->call = call;
	return &r->pub;
}

/* PostgreSQL deliberately leaves LISTEN to custom background workers
 * that can drain the notification queue. See T_ListenStmt in utility.c.
 * Only handle top-level exchange commands and apply the same restrictions. */
bool
flight_pg_run(FlightCall *call, Portal portal, long limit, bool describe, QueryCompletion *qc)
{
	DestReceiver *dest;
	bool		complete;

	InitializeQueryCompletion(qc);
	if (portal->commandTag == CMDTAG_LISTEN && list_length(portal->stmts) == 1)
	{
		Node	   *stmt = linitial_node(PlannedStmt, portal->stmts)->utilityStmt;

		if (stmt && IsA(stmt, ListenStmt))
		{
			PreventCommandIfParallelMode("LISTEN");
			PreventCommandDuringRecovery("LISTEN");
			if (InSecurityRestrictedOperation())
				ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
								errmsg("cannot execute %s within security-restricted operation", "LISTEN")));
			Async_Listen(((ListenStmt *) stmt)->conditionname);
			SetQueryCompletion(qc, CMDTAG_LISTEN, 0);
			return true;
		}
	}
	dest = flight_pg_receiver(call, portal, describe);
	complete = PortalRun(portal, limit, true, dest, dest, qc);
	dest->rDestroy(dest);
	finish_copy();
	return complete;
}

/* Plan after the preceding command has run, as in exec_simple_query. */
static void
execute_one(FlightCall *call, const char *sql, RawStmt *raw, QueryCompletion *qc)
{
	Portal		portal;
	List	   *trees;
	List	   *plans;
	bool		snapshot = analyze_requires_snapshot(raw);
	int16		format = 0;

	if (IsAbortedTransactionBlockState() && !flight_pg_transaction_exit(raw->stmt))
		ereport(ERROR, (errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
						errmsg("current transaction is aborted, commands ignored until end of transaction block")));
	if (snapshot)
		PushActiveSnapshot(GetTransactionSnapshot());
	trees = pg_analyze_and_rewrite_fixedparams(raw, sql, NULL, 0, NULL);
	plans = pg_plan_queries(trees, sql, CURSOR_OPT_PARALLEL_OK, NULL);
	if (snapshot)
		PopActiveSnapshot();
	CHECK_FOR_INTERRUPTS();
	portal = CreatePortal("", true, true);
	portal->visible = false;
	PortalDefineQuery(portal, NULL, sql, CreateCommandTag(raw->stmt), plans, NULL);
	PortalStart(portal, NULL, 0, InvalidSnapshot);
	/* Simple FETCH inherits the format of a DECLARE BINARY cursor. */
	if (IsA(raw->stmt, FetchStmt))
	{
		FetchStmt  *fetch = (FetchStmt *) raw->stmt;
		Portal		cursor = GetPortalByName(fetch->portalname);

		if (!fetch->ismove && PortalIsValid(cursor) && (cursor->cursorOptions & CURSOR_OPT_BINARY))
			format = 1;
	}
	PortalSetResultFormat(portal, 1, &format);
	(void) flight_pg_run(call, portal, FETCH_ALL, true, qc);
	PortalDrop(portal, false);
}

void
flight_pg_exchange(FlightCall *call)
{
	static const char command[] = "vexec.postgresql.v1";
	StringInfoData input;
	PgFlightData *frame;
	char	   *sql;
	char		kind;
	List	   *list;
	QueryCompletion qc;

	initStringInfo(&input);
	if (!h2_call_read(call, &input))
		flight_error(GRPC_INVALID_ARGUMENT, ERRCODE_PROTOCOL_VIOLATION, "missing exchange descriptor");
	frame = arrow__flight__protocol__flight_data__unpack(flight_pb_allocator(),
													   input.len, (uint8_t *) input.data);
	if (!frame || !frame->flight_descriptor ||
		frame->flight_descriptor->type != ARROW__FLIGHT__PROTOCOL__FLIGHT_DESCRIPTOR__DESCRIPTOR_TYPE__CMD ||
		frame->flight_descriptor->cmd.len != sizeof(command) - 1 ||
		memcmp(frame->flight_descriptor->cmd.data, command, sizeof(command) - 1))
		flight_error(GRPC_UNIMPLEMENTED, ERRCODE_FEATURE_NOT_SUPPORTED, "unknown Flight exchange");
	flight_check_transaction(false, NULL);
	if (!h2_call_read(call, &input))
		flight_error(GRPC_INVALID_ARGUMENT, ERRCODE_PROTOCOL_VIOLATION, "missing PostgreSQL query");
	frame = arrow__flight__protocol__flight_data__unpack(flight_pb_allocator(),
													   input.len, (uint8_t *) input.data);
	if (!frame || !frame->app_metadata.len ||
		(frame->app_metadata.data[0] == 'Q' && memchr(frame->app_metadata.data, 0, frame->app_metadata.len)))
		flight_error(GRPC_INVALID_ARGUMENT, ERRCODE_PROTOCOL_VIOLATION, "invalid PostgreSQL query");
	initStringInfo(&exchange.messages);
	appendStringInfoChar(&exchange.messages, 'P');
	if (pending && pending->len)
	{
		appendBinaryStringInfo(&exchange.messages, pending->data, pending->len);
		resetStringInfo(pending);
	}
	exchange.methods = PqCommMethods;
	exchange.dest = whereToSendOutput;
	exchange.active = true;
	PqCommMethods = &exchange_methods;
	whereToSendOutput = DestRemote;
	if (!exchange.reporting)
	{
		BeginReportingGUCOptions();
		exchange.reporting = true;
	}

	SetCurrentStatementStartTimestamp();
	kind = frame->app_metadata.data[0];
	if ((kind == PqMsg_Query || kind == PqMsg_FunctionCall) &&
		(flight_session->xact_started || flight_session->pg_skip))
		ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION), errmsg("expected Sync")));
	if (kind != PqMsg_Query)
	{
		StringInfoData args;

		initStringInfo(&args);
		appendBinaryStringInfo(&args, (char *) frame->app_metadata.data + 1, frame->app_metadata.len - 1);
		if (kind == PqMsg_FunctionCall)
		{
			flight_require_active();
			HandleFunctionRequest(&args);
			flight_finish_xact();
		}
		else
			flight_pg_extended(call, kind, &args);
	}
	else
	{
		ListCell   *lc;
		bool		implicit;

		flight_require_active();
		flight_pg_drop_unnamed();
		sql = pnstrdup((char *) frame->app_metadata.data + 1, frame->app_metadata.len - 1);
		sql = pg_client_to_server(sql, strlen(sql));
		flight_statement_begins(sql, 0);
		list = pg_parse_query(sql);
		implicit = list_length(list) > 1;
		foreach(lc, list)
		{
			RawStmt    *raw = lfirst_node(RawStmt, lc);
			bool		last = lnext(list, lc) == NULL;

			/* An explicit transaction boundary can start another implicit
			 * block inside the same simple query. */
			flight_require_active();
			if (implicit)
				BeginImplicitTransactionBlock();
			execute_one(call, sql, raw, &qc);
			if (last || IsA(raw->stmt, TransactionStmt))
			{
				if (last && implicit)
					EndImplicitTransactionBlock();
				flight_finish_xact();
			}
			else
			{
				CommandCounterIncrement();
				if (get_timeout_active(STATEMENT_TIMEOUT))
					disable_timeout(STATEMENT_TIMEOUT, false);
			}
			EndCommand(&qc, DestRemote, false);
			send_controls(call);
		}
		if (list == NIL)
		{
			flight_finish_xact();
			NullCommand(DestRemote);
		}
	}
	flight_statement_ends();
	if (!IsTransactionOrTransactionBlock())
	{
		ProcessNotifyInterrupt(false);
		(void) pgstat_report_stat(false);
	}
	ReportChangedGUCOptions();
	ReadyForQuery(DestRemote);
	restore_output();
	send_controls(call);
	h2_call_finish(call, GRPC_OK, NULL, NULL);
}
