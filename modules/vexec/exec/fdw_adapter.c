/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Independent column adapters. Wrapper callbacks still own opening the
 * source, permissions, transaction management, rescan and shutdown. */
#include "postgres.h"

#include "commands/copy.h"
#include "commands/copyfrom_internal.h"
#include "executor/executor.h"
#include "foreign/fdwapi.h"
#include "funcapi.h"
#ifdef VEXEC_HAVE_LIBPQ
#include "libpq/libpq-be-fe-helpers.h"
#endif
#include "miscadmin.h"
#include "utils/guc.h"

#include "vexec.h"
#include "exec/fdw_adapter.h"
#include "vexec_fdw_writer.h"
#include "vexec_fdw_copy.h"

/* These read-only layouts are specific to the PostgreSQL 19.0 contrib
 * modules. Do not infer compatibility from the catalog wrapper name.
 * Check the loaded module's version and callback identity before access.
 * Revalidate these prefixes against contrib before extending this guard. */
#if PG_VERSION_NUM == 190000
typedef struct FileScan19
{
	char	   *filename;
	bool		program;
	List	   *options;
	CopyFromState copy;
} FileScan19;

typedef struct AdapterColumns
{
	TupleDesc	desc;
	int			count;
	const VexecFdwRequest *request;
} AdapterColumns;

static void
allocate_columns(AdapterColumns *cols, int room, VexecSourceBatch *out)
{
	for (int i = 0; i < cols->count; i++)
	{
		const VexecFdwRequest *r = &cols->request[i];

		vexec_fdw_allocate(&out->columns[i], TupleDescAttr(cols->desc, r->attnum - 1),
						   room, r->layouts);
	}
}

typedef struct CopyReader
{
	AdapterColumns cols;
	CopyFromState copy;
	ExprContext *ec;
	bool		defer_decode;
} CopyReader;

static void *
begin_copy(ForeignScanState *scan, int n, const VexecFdwRequest *req)
{
	FileScan19	file;
	CopyReader *reader;

	if (!scan->fdw_state || !scan->ss.ss_currentRelation)
		return NULL;
	memcpy(&file, scan->fdw_state, sizeof(file));
	/* The wrapper implements program execution and soft-error accounting.
	 * Decline these before consuming the first record. */
	if (file.program || !file.copy || file.copy->rel != scan->ss.ss_currentRelation ||
		file.copy->opts.on_error != COPY_ON_ERROR_STOP || file.copy->num_defaults)
		return NULL;
	reader = palloc0(sizeof(*reader));
	reader->cols = (AdapterColumns) {RelationGetDescr(file.copy->rel), n, req};
	reader->copy = file.copy;
	reader->ec = scan->ss.ps.ps_ExprContext;
	return reader;
}

static void
copy_demand(ForeignScanState *scan, void *state, const VexecFdwDemand *demand)
{
	((CopyReader *) state)->defer_decode = demand->defer_decode;
}

static int
read_copy(void *state, int room, VexecSourceBatch *out)
{
	CopyReader *reader = state;
	AdapterColumns *cols = &reader->cols;
	Datum	   *values = palloc_array(Datum, cols->desc->natts);
	bool	   *nulls = palloc_array(bool, cols->desc->natts);
	ErrorContextCallback error;
	int			row;

	allocate_columns(cols, room, out);
	error.callback = CopyFromErrorCallback;
	error.arg = reader->copy;
	error.previous = error_context_stack;
	error_context_stack = &error;
	for (row = 0; row < room; row++)
	{
		MemoryContext old;
		bool		found;

		CHECK_FOR_INTERRUPTS();
		ResetExprContext(reader->ec);
		old = MemoryContextSwitchTo(reader->ec->ecxt_per_tuple_memory);
		found = row > 0 && reader->defer_decode ?
			vexec_copy_try_row(reader->copy, values, nulls) :
			NextCopyFrom(reader->copy, reader->ec, values, nulls);
		MemoryContextSwitchTo(old);
		if (!found)
			break;
		for (int j = 0; j < cols->count; j++)
		{
			int			k = cols->request[j].attnum - 1;

			if (!nulls[k])
				vexec_fdw_write(&out->columns[j], TupleDescAttr(cols->desc, k), row,
								values[k], true);
		}
	}
	error_context_stack = error.previous;
	return row;
}

#ifdef VEXEC_HAVE_LIBPQ
/* Read only the beginning of PgFdwScanState. In particular do not use
 * the wrapper's tuple cache or change its cursor bookkeeping. */
typedef struct RemoteScan19
{
	Relation	rel;
	TupleDesc	desc;
	AttInMetadata *input;
	char	   *query;
	List	   *attrs;
	PGconn	   *conn;
	void	   *connection_state;
	unsigned int number;
	bool		cursor_open;
	int			nparams;
} RemoteScan19;

typedef struct RemoteReader
{
	AdapterColumns cols;
	RemoteScan19 source;
	int			fetch_size;
	int		   *indexes;
	int			fields;
	bool		open;
	bool		done;
} RemoteReader;

static bool
has_pending_request(RemoteScan19 *source)
{
	AsyncRequest *pending;

	/* PgFdwConnState starts with the pending asynchronous request. */
	memcpy(&pending, source->connection_state, sizeof(pending));
	return pending != NULL;
}

static void *
begin_remote(ForeignScanState *scan, int n, const VexecFdwRequest *req)
{
	ForeignScan *plan = castNode(ForeignScan, scan->ss.ps.plan);
	List	   *priv = plan->fdw_private;
	RemoteReader *reader;
	RemoteScan19 source;

	if (!scan->fdw_state || !scan->ss.ss_currentRelation || plan->fdw_exprs ||
		scan->ss.ps.async_capable || list_length(priv) != 3 ||
		!IsA(linitial(priv), String) || !IsA(lthird(priv), Integer))
		return NULL;
	memcpy(&source, scan->fdw_state, sizeof(source));
	if (source.rel != scan->ss.ss_currentRelation || source.desc != RelationGetDescr(source.rel) ||
		source.query != strVal(linitial(priv)) || source.attrs != lsecond(priv) ||
		!source.conn || !source.connection_state || !source.input || source.nparams ||
		source.cursor_open || intVal(lthird(priv)) < 1 || has_pending_request(&source))
		return NULL;
	foreach_int(att, source.attrs)
		if (att <= 0 || att > source.desc->natts)
			return NULL;
	reader = palloc0(sizeof(*reader));
	reader->cols = (AdapterColumns) {source.desc, n, req};
	reader->source = source;
	reader->fetch_size = intVal(lthird(priv));
	reader->fields = list_length(source.attrs);
	reader->indexes = palloc_array(int, Max(n, 1));
	for (int i = 0; i < n; i++)
	{
		int			j = 0;

		foreach_int(att, source.attrs)
		{
			if (att == req[i].attnum)
				break;
			j++;
		}
		if (j == reader->fields)
			return NULL;
		reader->indexes[i] = j;
	}
	return reader;
}

/* Keep all operations on the connection acquired by BeginForeignScan.
 * The extended protocol permits only one command. libpqsrv handles
 * interrupts and attaches PGresult cleanup to the batch context. */
static PGresult *
remote_command(RemoteReader *reader, const char *sql, ExecStatusType expected)
{
	RemoteScan19 *source = &reader->source;
	PGresult   *result;

	if (has_pending_request(source))
		elog(ERROR, "unexpected concurrent request on foreign cursor");
	result = libpqsrv_exec_params(source->conn, sql, 0, NULL, NULL, NULL, NULL,
								 0, PG_WAIT_EXTENSION);
	if (!result || PQresultStatus(result) != expected)
	{
		const char *code = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : NULL;
		const char *msg = result ? PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY) : NULL;

		ereport(ERROR, (errcode(code ? MAKE_SQLSTATE(code[0], code[1], code[2], code[3], code[4]) :
								ERRCODE_CONNECTION_FAILURE),
						errmsg_internal("%s", msg ? msg : PQerrorMessage(source->conn)),
						errcontext("remote SQL command: %s", source->query)));
	}
	return result;
}

static int
read_remote(void *state, int room, VexecSourceBatch *out)
{
	RemoteReader *reader = state;
	RemoteScan19 *s = &reader->source;
	AttInMetadata *meta = s->input;
	int			want = Min(room, reader->fetch_size);
	PGresult   *result;
	int			rows;
	Datum	   *values;
	bool	   *nulls;

	if (reader->done)
		return 0;
	if (!reader->open)
	{
		char	   *sql = psprintf("DECLARE vexec_%u CURSOR FOR %s", s->number, s->query);

		PQclear(remote_command(reader, sql, PGRES_COMMAND_OK));
		reader->open = true;
	}
	result = remote_command(reader, psprintf("FETCH %d FROM vexec_%u", want, s->number),
							PGRES_TUPLES_OK);
	rows = PQntuples(result);
	/* An empty projection can have a dummy remote NULL column. */
	if (rows > want || (reader->fields && PQnfields(result) != reader->fields))
		elog(ERROR, "unexpected shape of foreign cursor result");
	allocate_columns(&reader->cols, rows, out);
	values = palloc_array(Datum, Max(1, reader->fields));
	nulls = palloc_array(bool, Max(1, reader->fields));
	for (int row = 0; row < rows; row++)
	{
		int			j = 0;

		CHECK_FOR_INTERRUPTS();
		/* Preserve conversion order, including checks on unprojected
		 * attributes and domain input functions called for NULLs. */
		foreach_int(att, s->attrs)
		{
			int			k = att - 1;

			nulls[j] = PQgetisnull(result, row, j);
			values[j] = InputFunctionCall(&meta->attinfuncs[k],
										   nulls[j] ? NULL : PQgetvalue(result, row, j),
										   meta->attioparams[k], meta->atttypmods[k]);
			j++;
		}
		for (int i = 0; i < reader->cols.count; i++)
		{
			int			col = reader->indexes[i];
			int			k = reader->cols.request[i].attnum - 1;

			if (!nulls[col])
				vexec_fdw_write(&out->columns[i], TupleDescAttr(s->desc, k), row,
								values[col], false);
		}
	}
	PQclear(result);
	reader->done = rows < want;
	return rows;
}

static void
end_remote(void *state)
{
	RemoteReader *reader = state;

	if (reader->open)
	{
		char	   *sql = psprintf("CLOSE vexec_%u", reader->source.number);

		PQclear(remote_command(reader, sql, PGRES_COMMAND_OK));
		reader->open = false;
	}
}
#endif

static const VexecFdwAdapter *
contrib_adapter(const FdwRoutine *fdw)
{
	static const VexecFdwAdapter file = {
		sizeof(file), "file_fdw", NULL, begin_copy, read_copy, NULL, true
	};
#ifdef VEXEC_HAVE_LIBPQ
	/* A normal postgres_fdw FETCH already converts the entire result
	 * before returning its first row. We never exceed that fetch size. */
	static const VexecFdwAdapter remote = {
		sizeof(remote), "postgres_fdw", NULL, begin_remote, read_remote, end_remote, false
	};
#endif

	for (DynamicFileList *lib = get_first_loaded_module(); lib; lib = get_next_loaded_module(lib))
	{
		const char *path;
		const char *name;
		const char *version;
		const VexecFdwAdapter *adapter;
		PGFunction	handler;
		FdwRoutine *actual;
		bool		match;

		get_loaded_module_details(lib, &path, &name, &version);
		if (!name || !version || strcmp(version, PG_VERSION))
			continue;
		if (!strcmp(name, "file_fdw"))
			adapter = &file;
#ifdef VEXEC_HAVE_LIBPQ
		else if (!strcmp(name, "postgres_fdw"))
			adapter = &remote;
#endif
		else
			continue;
		handler = (PGFunction) load_external_function(path, psprintf("%s_handler", name),
													 false, NULL);
		if (!handler)
			continue;
		actual = (FdwRoutine *) DatumGetPointer(DirectFunctionCall1(handler, (Datum) 0));
		match = actual->IterateForeignScan == fdw->IterateForeignScan &&
			actual->BeginForeignScan == fdw->BeginForeignScan &&
			actual->EndForeignScan == fdw->EndForeignScan;
		pfree(actual);
		if (match)
			return adapter;
	}
	return NULL;
}
#endif

const VexecFdwAdapter *
vexec_fdw_adapter(const FdwRoutine *fdw)
{
	const VexecFdwAdapter *external;

	if (!vexec_enable_fdw_adapters || vexec_fdw_lookup_v2(fdw) || vexec_fdw_lookup(fdw))
		return NULL;
	external = *vexec_fdw_adapter_slot(fdw->IterateForeignScan);
	if (external && external->size >= sizeof(*external) && external->name &&
		external->iterate == fdw->IterateForeignScan && external->begin && external->next)
		return external;
#if PG_VERSION_NUM == 190000
	return contrib_adapter(fdw);
#else
	return NULL;
#endif
}

const VexecFdwCapabilities *
vexec_reader_capabilities(const FdwRoutine *fdw, const VexecFdwAdapter *adapter)
{
	const VexecFdwRoutineV2 *native;

#if PG_VERSION_NUM == 190000
	if (adapter && adapter->next == read_copy)
	{
		static const VexecFdwCapabilities copy = {
			sizeof(copy), NULL, NULL, VEXEC_FDW_SAFE_READAHEAD | VEXEC_FDW_DEFERRED_DECODE |
			VEXEC_FDW_ORDERED_ERRORS | VEXEC_FDW_EXACT_DEMAND, copy_demand
		};

		return &copy;
	}
#endif
	if (adapter)
		return vexec_fdw_lookup_capabilities(fdw, adapter);
	native = vexec_fdw_lookup_v2(fdw);
	return vexec_fdw_lookup_capabilities(fdw, native ? (const void *) native : (const void *) vexec_fdw_lookup(fdw));
}
