/* SPDX-License-Identifier: Apache-2.0 */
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
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "libpq/protocol.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "parser/analyze.h"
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
} exchange;

static int
control_message(char type, const char *data, size_t len)
{
	StringInfo	buf = &exchange.messages;

	if (type == PqMsg_CopyInResponse)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("COPY FROM STDIN is not supported in this exchange")));
	pq_sendbyte(buf, type);
	pq_sendint32(buf, len + 4);
	appendBinaryStringInfo(buf, data, len);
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
	restore_output();
	if (h2_call_gone(call))
		return false;
	control_message(PqMsg_ReadyForQuery, (char[]) {TransactionBlockStatusCode()}, 1);
	send_controls(call);
	return true;
}

static bool
transaction_exit(Node *stmt)
{
	if (IsA(stmt, TransactionStmt))
	{
		TransactionStmtKind kind = ((TransactionStmt *) stmt)->kind;

		return kind == TRANS_STMT_COMMIT || kind == TRANS_STMT_PREPARE ||
			kind == TRANS_STMT_ROLLBACK || kind == TRANS_STMT_ROLLBACK_TO;
	}
	return false;
}

/* Plan after the preceding command has run, as in exec_simple_query. */
static void
execute_one(FlightCall *call, const char *sql, RawStmt *raw, QueryCompletion *qc)
{
	Portal		portal;
	List	   *trees;
	List	   *plans;
	DestReceiver *dest;
	bool		snapshot = analyze_requires_snapshot(raw);
	VexecEgressField *fields = NULL;
	int			natts = 0;

	if (IsAbortedTransactionBlockState() && !transaction_exit(raw->stmt))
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
	PortalSetResultFormat(portal, 0, NULL);
	if (portal->tupDesc)
	{
		StringInfoData buf;

		initStringInfo(&buf);
		SendRowDescriptionMessage(&buf, portal->tupDesc, FetchPortalTargetList(portal), NULL);
		pfree(buf.data);
		natts = portal->tupDesc->natts;
		fields = palloc0(sizeof(*fields) * Max(1, natts));
		for (int i = 0; i < natts; i++)
			fields[i].format = "u";
	}
	dest = flight_session->egress->receiver(send_arrow, call, fields, natts);
	InitializeQueryCompletion(qc);
	(void) PortalRun(portal, FETCH_ALL, true, dest, dest, qc);
	dest->rDestroy(dest);
	PortalDrop(portal, false);
}

void
flight_pg_exchange(FlightCall *call)
{
	static const char command[] = "vexec.postgresql.v1";
	StringInfoData input;
	PgFlightData *frame;
	char	   *sql;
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
	if (!frame || !frame->app_metadata.len || frame->app_metadata.data[0] != 'Q' ||
		memchr(frame->app_metadata.data, 0, frame->app_metadata.len))
		flight_error(GRPC_INVALID_ARGUMENT, ERRCODE_PROTOCOL_VIOLATION, "invalid PostgreSQL query");
	initStringInfo(&exchange.messages);
	appendStringInfoChar(&exchange.messages, 'P');
	exchange.methods = PqCommMethods;
	exchange.dest = whereToSendOutput;
	exchange.active = true;
	PqCommMethods = &exchange_methods;
	whereToSendOutput = DestRemote;

	flight_require_active();
	sql = pnstrdup((char *) frame->app_metadata.data + 1, frame->app_metadata.len - 1);
	pg_verifymbstr(sql, strlen(sql), false);
	flight_statement_begins(sql, 0);
	list = pg_parse_query(sql);
	if (list_length(list) > 1)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected one PostgreSQL query")));
	if (list)
	{
		execute_one(call, sql, linitial_node(RawStmt, list), &qc);
		flight_finish_xact();
		EndCommand(&qc, DestRemote, false);
	}
	else
	{
		flight_finish_xact();
		NullCommand(DestRemote);
	}
	flight_statement_ends();
	ProcessNotifyInterrupt(false);
	ReportChangedGUCOptions();
	ReadyForQuery(DestRemote);
	restore_output();
	send_controls(call);
	h2_call_finish(call, GRPC_OK, NULL, NULL);
}
