/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2027 Igor Suhorukov (pg_vexec) */
/*
 * PostgreSQL v3 extended query bodies carried in FlightData.app_metadata.
 * Use the backend plan cache, type I/O and portals. No SQL interpolation.
 * Each message is a separate RPC. Sync ends the current transaction
 * command, so portal state and parameters must outlive the call context.
 */
#include "postgres.h"

#include "access/printtup.h"
#include "access/xact.h"
#include "commands/prepare.h"
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "libpq/protocol.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "parser/analyze.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/timeout.h"

#include "session.h"

static CachedPlanSource *unnamed;

void
flight_pg_drop_unnamed(void)
{
	if (unnamed)
	{
		DropCachedPlan(unnamed);
		unnamed = NULL;
	}
}

static CachedPlanSource *
lookup_statement(const char *name)
{
	if (*name)
		return FetchPreparedStatement(name, true)->plansource;
	if (!unnamed)
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_PSTATEMENT),
						errmsg("unnamed prepared statement does not exist")));
	return unnamed;
}

static Portal
lookup_portal(const char *name)
{
	Portal		portal = GetPortalByName(name);

	if (!PortalIsValid(portal))
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_CURSOR),
						errmsg("portal \"%s\" does not exist", name)));
	return portal;
}

static void
check_aborted(bool allow)
{
	if (!allow && IsAbortedTransactionBlockState())
		ereport(ERROR, (errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
						errmsg("current transaction is aborted, commands ignored until end of transaction block")));
}

static void
parse_statement(StringInfo msg)
{
	const char *name = pq_getmsgstring(msg);
	const char *sql = pq_getmsgstring(msg);
	int			count = pq_getmsgint(msg, 2);
	Oid		   *types = count ? palloc_array(Oid, count) : NULL;
	List	   *list;
	List	   *trees = NIL;
	CachedPlanSource *source;

	for (int i = 0; i < count; i++)
		types[i] = pq_getmsgint(msg, 4);
	pq_getmsgend(msg);
	flight_statement_begins(sql, 0);
	if (!*name)
		flight_pg_drop_unnamed();
	list = pg_parse_query(sql);
	if (list_length(list) > 1)
		ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
						errmsg("cannot insert multiple commands into a prepared statement")));
	if (list)
	{
		RawStmt    *raw = linitial_node(RawStmt, list);
		bool		snapshot = analyze_requires_snapshot(raw);

		check_aborted(flight_pg_transaction_exit(raw->stmt));
		source = CreateCachedPlan(raw, sql, CreateCommandTag(raw->stmt));
		if (snapshot)
			PushActiveSnapshot(GetTransactionSnapshot());
		trees = pg_analyze_and_rewrite_varparams(raw, sql, &types, &count, NULL);
		if (snapshot)
			PopActiveSnapshot();
	}
	else
		source = CreateCachedPlan(NULL, sql, CMDTAG_UNKNOWN);
	CompleteCachedPlan(source, trees, NULL, types, count, NULL, NULL,
					   CURSOR_OPT_PARALLEL_OK, true);
	if (*name)
		StorePreparedStatement(name, source, false);
	else
	{
		SaveCachedPlan(source);
		unnamed = source;
	}
	CommandCounterIncrement();
	pq_putemptymessage(PqMsg_ParseComplete);
}

static Datum
read_parameter(StringInfo msg, Oid type, int format, bool *isnull)
{
	int32		len = pq_getmsgint(msg, 4);
	Oid			fn;
	Oid			param;
	const char *bytes;

	*isnull = len == -1;
	bytes = *isnull ? NULL : pq_getmsgbytes(msg, len);
	if (format == 0)
	{
		char	   *text = NULL;

		getTypeInputInfo(type, &fn, &param);
		if (bytes)
		{
			if (memchr(bytes, '\0', len))
				ereport(ERROR, (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
								errmsg("zero byte in text parameter")));
			text = pg_client_to_server(pnstrdup(bytes, len), len);
		}
		return OidInputFunctionCall(fn, text, param, -1);
	}
	if (format == 1)
	{
		StringInfoData buf;
		Datum		value;

		getTypeBinaryInputInfo(type, &fn, &param);
		if (bytes)
		{
			initStringInfo(&buf);
			appendBinaryStringInfo(&buf, bytes, len);
		}
		value = OidReceiveFunctionCall(fn, bytes ? &buf : NULL, param, -1);
		if (bytes && buf.cursor != len)
			ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
							errmsg("invalid binary parameter")));
		return value;
	}
	ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					errmsg("unsupported format code: %d", format)));
	pg_unreachable();
}

static void
bind_portal(StringInfo msg)
{
	const char *portal_name = pq_getmsgstring(msg);
	const char *name = pq_getmsgstring(msg);
	CachedPlanSource *source = lookup_statement(name);
	int			nformats = pq_getmsgint(msg, 2);
	int16	   *formats = palloc_array(int16, nformats);
	int			count;
	int			nresults;
	int16	   *results;
	Portal		portal;
	MemoryContext old;
	ParamListInfo params;
	bool		snapshot;
	const char *sql;
	const char *saved_name;
	CachedPlan *plan;

	flight_statement_begins(pstrdup(source->query_string), 0);
	for (int i = 0; i < nformats; i++)
		formats[i] = pq_getmsgint(msg, 2);
	count = pq_getmsgint(msg, 2);
	if (nformats > 1 && nformats != count)
		ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION),
						errmsg("bind message has %d parameter formats but %d parameters", nformats, count)));
	if (count != source->num_params)
		ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION),
						errmsg("bind message supplies %d parameters, but prepared statement \"%s\" requires %d",
							   count, name, source->num_params)));
	check_aborted(!count && source->raw_parse_tree &&
				  flight_pg_transaction_exit(source->raw_parse_tree->stmt));
	portal = CreatePortal(portal_name, !*portal_name, !*portal_name);
	old = MemoryContextSwitchTo(portal->portalContext);
	sql = pstrdup(source->query_string);
	saved_name = *name ? pstrdup(name) : NULL;
	snapshot = count || (source->raw_parse_tree && analyze_requires_snapshot(source->raw_parse_tree));
	if (snapshot)
		PushActiveSnapshot(GetTransactionSnapshot());
	params = count ? makeParamList(count) : NULL;
	for (int i = 0; i < count; i++)
	{
		ParamExternData *p = &params->params[i];
		int			format = nformats ? formats[nformats == 1 ? 0 : i] : 0;

		p->ptype = source->param_types[i];
		p->pflags = PARAM_FLAG_CONST;
		p->value = read_parameter(msg, p->ptype, format, &p->isnull);
	}
	MemoryContextSwitchTo(old);
	nresults = pq_getmsgint(msg, 2);
	results = palloc_array(int16, nresults);
	for (int i = 0; i < nresults; i++)
	{
		results[i] = pq_getmsgint(msg, 2);
		if (results[i] != 0 && results[i] != 1)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("unsupported format code: %d", results[i])));
	}
	pq_getmsgend(msg);
	plan = GetCachedPlan(source, params, NULL, NULL);
	PortalDefineQuery(portal, saved_name, sql, source->commandTag, plan->stmt_list, plan);
	if (snapshot)
		PopActiveSnapshot();
	PortalStart(portal, params, 0, InvalidSnapshot);
	PortalSetResultFormat(portal, nresults, results);
	pq_putemptymessage(PqMsg_BindComplete);
}

static void
describe_or_close(StringInfo msg, bool close)
{
	char		type = pq_getmsgbyte(msg);
	const char *name = pq_getmsgstring(msg);
	TupleDesc	desc;
	List	   *targets = NIL;
	int16	   *formats = NULL;
	StringInfoData buf;

	pq_getmsgend(msg);
	if (type != 'S' && type != 'P')
		ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION),
						errmsg("invalid statement or portal selector")));
	if (close)
	{
		if (type == 'P')
		{
			Portal		portal = GetPortalByName(name);

			if (PortalIsValid(portal))
				PortalDrop(portal, false);
		}
		else if (*name)
			DropPreparedStatement(name, false);
		else
			flight_pg_drop_unnamed();
		pq_putemptymessage(PqMsg_CloseComplete);
		return;
	}

	if (type == 'S')
	{
		CachedPlanSource *source = lookup_statement(name);

		desc = source->resultDesc;
		check_aborted(desc == NULL);
		pq_beginmessage(&buf, PqMsg_ParameterDescription);
		pq_sendint16(&buf, source->num_params);
		for (int i = 0; i < source->num_params; i++)
			pq_sendint32(&buf, source->param_types[i]);
		pq_endmessage(&buf);
		if (desc)
			targets = CachedPlanGetTargetList(source, NULL);
	}
	else
	{
		Portal		portal = lookup_portal(name);

		desc = portal->tupDesc;
		formats = portal->formats;
		check_aborted(desc == NULL);
		if (desc)
			targets = FetchPortalTargetList(portal);
	}
	if (desc)
	{
		initStringInfo(&buf);
		SendRowDescriptionMessage(&buf, desc, targets, formats);
		pfree(buf.data);
	}
	else
		pq_putemptymessage(PqMsg_NoData);
}

static void
execute_portal(FlightCall *call, StringInfo msg)
{
	Portal		portal = lookup_portal(pq_getmsgstring(msg));
	int32		limit = pq_getmsgint(msg, 4);
	Node	   *utility = NULL;
	bool		complete;
	bool		transaction;
	QueryCompletion qc;

	pq_getmsgend(msg);
	if (portal->commandTag == CMDTAG_UNKNOWN)
	{
		NullCommand(DestRemote);
		return;
	}
	if (list_length(portal->stmts) == 1)
		utility = linitial_node(PlannedStmt, portal->stmts)->utilityStmt;
	transaction = utility && IsA(utility, TransactionStmt);
	check_aborted(transaction && flight_pg_transaction_exit(utility));
	flight_statement_begins(pstrdup(portal->sourceText), 0);
	complete = flight_pg_run(call, portal, limit <= 0 ? FETCH_ALL : limit, false, &qc);
	if (complete)
	{
		if (transaction || (MyXactFlags & XACT_FLAGS_NEEDIMMEDIATECOMMIT))
			flight_finish_xact();
		else
		{
			CommandCounterIncrement();
			MyXactFlags |= XACT_FLAGS_PIPELINING;
		}
		EndCommand(&qc, DestRemote, false);
	}
	else
	{
		MyXactFlags |= XACT_FLAGS_PIPELINING;
		pq_putemptymessage(PqMsg_PortalSuspended);
	}
}

void
flight_pg_extended(FlightCall *call, char kind, StringInfo msg)
{
	if (kind == PqMsg_Sync)
	{
		pq_getmsgend(msg);
		flight_session->pg_skip = false;
		EndImplicitTransactionBlock();
		flight_finish_xact();
		return;
	}
	if (flight_session->pg_skip)
		return;
	flight_session->pg_extended = true;
	if (flight_session->xact_started && (MyXactFlags & XACT_FLAGS_PIPELINING))
		BeginImplicitTransactionBlock();
	flight_require_active();
	switch (kind)
	{
		case PqMsg_Parse:
			parse_statement(msg);
			break;
		case PqMsg_Bind:
			bind_portal(msg);
			break;
		case PqMsg_Describe:
		case PqMsg_Close:
			describe_or_close(msg, kind == PqMsg_Close);
			break;
		case PqMsg_Execute:
			execute_portal(call, msg);
			break;
		case PqMsg_Flush:
			pq_getmsgend(msg);
			break;
		default:
			ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION),
							errmsg("unsupported extended query message")));
	}
	if (get_timeout_active(STATEMENT_TIMEOUT))
		disable_timeout(STATEMENT_TIMEOUT, false);
	flight_session->pg_extended = false;
}
