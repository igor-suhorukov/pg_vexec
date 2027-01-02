/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Explicit COPY formats for PostgreSQL 19. Only the optional storage module
 * handles these statements. The source and destination use the table AM's
 * column mappings, without creating any temporary relations.
 */
#include "postgres.h"

#include "access/sysattr.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/pg_authid.h"
#include "commands/copyapi.h"
#include "commands/copyfrom_internal.h"
#include "commands/defrem.h"
#include "commands/extension.h"
#include "commands/progress.h"
#include "common/string.h"
#include "executor/executor.h"
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_clause.h"
#include "parser/parse_collate.h"
#include "parser/parse_relation.h"
#include "parser/scansup.h"
#include "pgstat.h"
#include "storage/fd.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "utils/varlena.h"
#include "utils/wait_event.h"

#include "vpq_copy.h"

bool
vpq_handles_copy(const CopyStmt *stmt)
{
	if (!vpq_preloaded)
		return false;
	/* Distributed COPY owns discovery and the destination transaction.
	 * The marker can follow FORMAT in the shared parse tree. */
	foreach_ptr(DefElem, opt, stmt->options)
		if (strcmp(opt->defname, "distributed") == 0)
			return false;
	foreach_ptr(DefElem, def, stmt->options)
	{
		if (strcmp(def->defname, "format") == 0 && def->arg && IsA(def->arg, String) &&
			(pg_strcasecmp(strVal(def->arg), "parquet") == 0 ||
			 pg_strcasecmp(strVal(def->arg), "iceberg") == 0))
			return OidIsValid(get_extension_oid("vexec_parquet", true));
	}
	return false;
}

static int64
copy_size(DefElem *def, int64 max)
{
	int64 size = DatumGetInt64(DirectFunctionCall1(pg_size_bytes, CStringGetTextDatum(defGetString(def))));

	if (size <= 0 || size > max)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("COPY option \"%s\" must be between 1 and " INT64_FORMAT " bytes", def->defname, max)));
	return size;
}

static void
copy_options(const CopyStmt *stmt, VpqCopyOptions *opts)
{
	VpqOptions *o = &opts->table;
	List	   *seen = NIL;
	bool		level = false;

	o->location = stmt->filename;
	o->compression_level = INT32_MIN;
	o->iceberg_snapshot_id = -1;
	foreach_ptr(DefElem, def, stmt->options)
		if (strcmp(def->defname, "format") == 0)
			o->iceberg = pg_strcasecmp(defGetString(def), "iceberg") == 0;
	if (stmt->is_program || (!stmt->filename && o->iceberg))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("COPY with this format requires %s",
							   o->iceberg ? "an Iceberg location" : "a Parquet location or STDIN/STDOUT")));
	if (!stmt->filename && whereToSendOutput != DestRemote)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Parquet STDIN/STDOUT requires a client connection")));
	if (stmt->filename)
	{
		if ((stmt->is_from || o->iceberg) && !has_privs_of_role(GetUserId(), ROLE_PG_READ_SERVER_FILES))
			ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							errmsg("COPY requires pg_read_server_files")));
		if (!stmt->is_from && !has_privs_of_role(GetUserId(), ROLE_PG_WRITE_SERVER_FILES))
			ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							errmsg("COPY TO requires pg_write_server_files")));
		if (!is_absolute_path(stmt->filename) && strncmp(stmt->filename, "file:///", 8) != 0 &&
			strncmp(stmt->filename, "s3://", 5) != 0)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("COPY requires an absolute path, file:// URI or s3:// URI")));
		if (strncmp(stmt->filename, "file:///", 8) == 0)
			o->location += 7;
		if (o->iceberg && stmt->is_from)
			o->iceberg_location = !pg_str_endswith(stmt->filename, ".json") &&
				!pg_str_endswith(stmt->filename, ".json.gz");
	}
	foreach_ptr(DefElem, def, stmt->options)
	{
		const char *name = def->defname;

		if (strcmp(name, "codec") == 0 || strcmp(name, "compress") == 0)
			name = "compression";
		else if (strcmp(name, "page_bytes") == 0 || strcmp(name, "parquet_page_size") == 0)
			name = "page_size";
		else if (strcmp(name, "parquet_row_group_size") == 0)
			name = "row_group_size";
		else if (strcmp(name, "parquet_dictionary") == 0)
			name = "dictionary";
		else if (strcmp(name, "parquet_bloom_filter") == 0)
			name = "bloom_filter";
		else if (strcmp(name, "iceberg_partition_by") == 0)
			name = "partition_by";
		else if (strcmp(name, "iceberg_snapshot_id") == 0)
			name = "snapshot_id";
		if (strcmp(name, "bloom_filter") != 0)
		{
			String *key = makeString(pstrdup(name));

			if (list_member(seen, key))
				ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
								errmsg("conflicting or redundant COPY option \"%s\"", name)));
			seen = lappend(seen, key);
		}
		if (strcmp(name, "format") == 0)
			continue;
		if (stmt->is_from && o->iceberg && strcmp(name, "snapshot_id") == 0)
		{
			o->iceberg_snapshot_id = pg_strtoint64(defGetString(def));
			if (o->iceberg_snapshot_id < 0)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("snapshot_id must be nonnegative")));
		}
		else if (stmt->is_from && o->iceberg && strcmp(name, "iceberg_ref") == 0)
			o->iceberg_ref = defGetString(def);
		else if (!stmt->is_from && o->iceberg && strcmp(name, "partition_by") == 0)
			opts->partition = defGetString(def);
		else if (!stmt->is_from && strcmp(name, "compression") == 0)
		{
			char *value = defGetString(def);
			char *spec = downcase_identifier(value, strlen(value), false, false);
			char *sep = strchr(spec, ':');

			if (sep)
			{
				if (level)
					ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("compression level specified twice")));
				*sep++ = '\0';
				o->compression_level = pg_strtoint32(sep);
				level = true;
			}
			vpq_check_codec(spec);
			o->codec = spec;
		}
		else if (!stmt->is_from && strcmp(name, "compression_level") == 0)
		{
			if (level)
				ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("compression level specified twice")));
			o->compression_level = pg_strtoint32(defGetString(def));
			level = true;
		}
		else if (!stmt->is_from && strcmp(name, "row_group_rows") == 0)
		{
			o->row_group_rows = pg_strtoint32(defGetString(def));
			if (o->row_group_rows <= 0 || o->row_group_rows > 64 * 1024 * 1024)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("row_group_rows must be between 1 and 67108864")));
		}
		else if (!stmt->is_from && strcmp(name, "row_group_size") == 0)
			opts->group_bytes = copy_size(def, PG_INT64_MAX);
		else if (!stmt->is_from && strcmp(name, "page_size") == 0)
			o->page_bytes = copy_size(def, PG_INT32_MAX);
		else if (!stmt->is_from && strcmp(name, "target_file_size") == 0 && stmt->filename)
			opts->file_bytes = copy_size(def, PG_INT64_MAX);
		else if (!stmt->is_from && strcmp(name, "dictionary") == 0)
			opts->dictionary = defGetBoolean(def);
		else if (!stmt->is_from && strcmp(name, "bloom_filter") == 0)
		{
			List *names;

			if (!SplitIdentifierString(pstrdup(defGetString(def)), ',', &names) || !names)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("bloom_filter requires a list of column names")));
			opts->bloom = list_concat(opts->bloom, names);
		}
		else
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("option \"%s\" is not supported for COPY %s with FORMAT %s",
								   name, stmt->is_from ? "FROM" : "TO", o->iceberg ? "iceberg" : "parquet")));
	}
	if (o->iceberg_ref && (!*o->iceberg_ref || o->iceberg_snapshot_id >= 0))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("specify either a nonempty iceberg_ref or snapshot_id")));
	if (opts->group_bytes && o->row_group_rows)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("specify either row_group_size or row_group_rows")));
	if (!o->codec)
		o->codec = "zstd";
	if (!level && strcmp(o->codec, "zstd") == 0)
		o->compression_level = 1;
	if (level)
	{
		int n = o->compression_level;

		if (!((strcmp(o->codec, "zstd") == 0 && n >= -131072 && n <= 22) ||
			  (strcmp(o->codec, "gzip") == 0 && n >= 1 && n <= 9) ||
			  (strcmp(o->codec, "brotli") == 0 && n >= 0 && n <= 11)))
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("invalid compression level %d for %s", n, o->codec)));
	}
}

/*
 * Parquet input needs random access to its footer. Spool the binary COPY
 * messages to a PostgreSQL temporary file, subject to temp_file_limit and
 * resource owner cleanup even on cancellation. There is no PGCOPY header.
 */
static File
copy_stdin(CopyFromState state)
{
	File		file = OpenTemporaryFile(false);
	pgoff_t		offset = 0;
	StringInfo	msg;

	ReceiveCopyBegin(state);
	msg = state->fe_msgbuf;
	for (;;)
	{
		int type;

		CHECK_FOR_INTERRUPTS();
		HOLD_CANCEL_INTERRUPTS();
		pq_startmsgread();
		type = pq_getbyte();
		if (type == EOF || pq_getmessage(msg, type == PqMsg_CopyData ?
										 PQ_LARGE_MESSAGE_LIMIT : PQ_SMALL_MESSAGE_LIMIT))
			ereport(ERROR, (errcode(ERRCODE_CONNECTION_FAILURE),
							errmsg("unexpected EOF during COPY FROM STDIN")));
		RESUME_CANCEL_INTERRUPTS();
		if (type == PqMsg_CopyDone)
			break;
		if (type == PqMsg_Flush || type == PqMsg_Sync)
			continue;
		if (type == PqMsg_CopyFail)
			ereport(ERROR, (errcode(ERRCODE_QUERY_CANCELED),
							errmsg("COPY from stdin failed: %s", pq_getmsgstring(msg))));
		if (type != PqMsg_CopyData)
			ereport(ERROR, (errcode(ERRCODE_PROTOCOL_VIOLATION),
							errmsg("unexpected message type 0x%02X during COPY from stdin", type)));
		if (FileWrite(file, msg->data, msg->len, offset, WAIT_EVENT_BUFFILE_WRITE) != msg->len)
			ereport(ERROR, (errcode_for_file_access(), errmsg("could not spool Parquet input: %m")));
		offset += msg->len;
		pgstat_progress_update_param(PROGRESS_COPY_BYTES_PROCESSED, offset);
	}
	return file;
}

/* PostgreSQL 19 exposes CopyFromRoutine but selects only built-in formats.
 * Keep the row callback and its state together, private to this COPY, so
 * nested COPY commands in triggers have independent scans. */
typedef struct CopyInput
{
	CopyFromRoutine routine;
	TableScanDesc scan;
	TupleTableSlot *slot;
	VpqColumn  *cols;
	void	  **domains;
} CopyInput;

static bool
copy_read_row(CopyFromState state, ExprContext *econtext, Datum *values, bool *nulls)
{
	const CopyInput *input = (const CopyInput *) state->routine;
	TupleTableSlot *slot = input->slot;

	state->cur_lineno++;
	if (!vpq_scan_getnextslot(input->scan, ForwardScanDirection, slot))
		return false;
	foreach_int(attnum, state->attnumlist)
	{
		int i = attnum - 1;
		Form_pg_attribute att = TupleDescAttr(slot->tts_tupleDescriptor, i);

		values[i] = slot->tts_values[i];
		nulls[i] = slot->tts_isnull[i];
		/* Native Arrow times are microseconds. Coerce to the destination
		 * precision before checking a domain over that base type. */
		if (!nulls[i] && input->cols[i].typmod >= 0)
		{
			Datum typmod = Int32GetDatum(input->cols[i].typmod);

			switch (input->cols[i].kind)
			{
				case VPQ_K_TIMESTAMP:
				case VPQ_K_TIMESTAMPTZ:
					values[i] = DirectFunctionCall2(timestamp_scale, values[i], typmod);
					break;
				case VPQ_K_TIME:
					values[i] = DirectFunctionCall2(time_scale, values[i], typmod);
					break;
				default:
					break;
			}
		}
		if (att->atttypid != input->cols[i].basetype)
			domain_check(values[i], nulls[i], att->atttypid, &input->domains[i], state->copycontext);
	}
	return true;
}

static int
unused_source(void *buf, int minread, int maxread)
{
	elog(ERROR, "unexpected byte read from Parquet row source");
	return 0;
}

/* Apply the same restrictions as DoCopy before passing the qual to CopyFrom. */
static Node *
copy_filter(ParseState *ps, ParseNamespaceItem *ns, Relation rel, Node *raw)
{
	Node *qual;
	Bitmapset *attrs = NULL;
	int i = -1;

	if (!raw)
		return NULL;
	addNSItemToQuery(ps, ns, false, true, true);
	qual = transformWhereClause(ps, copyObject(raw), EXPR_KIND_COPY_WHERE, "WHERE");
	assign_expr_collations(ps, qual);
	pull_varattnos(qual, 1, &attrs);
	if (bms_is_member(-FirstLowInvalidHeapAttributeNumber, attrs))
	{
		attrs = bms_del_member(attrs, -FirstLowInvalidHeapAttributeNumber);
		attrs = bms_add_range(attrs, 1 - FirstLowInvalidHeapAttributeNumber,
							  RelationGetNumberOfAttributes(rel) - FirstLowInvalidHeapAttributeNumber);
	}
	while ((i = bms_next_member(attrs, i)) >= 0)
	{
		int attno = i + FirstLowInvalidHeapAttributeNumber;

		if (attno <= 0 || TupleDescAttr(RelationGetDescr(rel), attno - 1)->attgenerated)
			ereport(ERROR, (errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
							errmsg("system and generated columns are not supported in COPY FROM WHERE")));
	}
	qual = eval_const_expressions(NULL, qual);
	qual = (Node *) make_ands_implicit((Expr *) canonicalize_qual((Expr *) qual, false));
	fix_opfuncids(qual);
	return qual;
}

static uint64
copy_from(const CopyStmt *stmt, const char *sql, QueryEnvironment *env, VpqCopyOptions *opts)
{
	Relation rel = table_openrv(stmt->relation, RowExclusiveLock);
	TupleDesc desc = RelationGetDescr(rel);
	ParseState *ps = make_parsestate(NULL);
	ParseNamespaceItem *ns;
	List *attrs = CopyGetAttnums(desc, rel, stmt->attlist);
	Node *qual;
	CopyFromState state;
	CopyInput input = {0};
	VpqTable *t;
	File file = -1;
	uint64 rows;

	ps->p_sourcetext = sql;
	ps->p_queryEnv = env;
	ns = addRangeTableEntryForRelation(ps, rel, RowExclusiveLock, NULL, false, false);
	ns->p_perminfo->requiredPerms = ACL_INSERT;
	foreach_int(attnum, attrs)
		ns->p_perminfo->insertedCols = bms_add_member(ns->p_perminfo->insertedCols,
													 attnum - FirstLowInvalidHeapAttributeNumber);
	qual = copy_filter(ps, ns, rel, stmt->whereClause);
	ExecCheckPermissions(ps->p_rtable, ps->p_rteperminfos, true);
	if (check_enable_rls(RelationGetRelid(rel), InvalidOid, false) == RLS_ENABLED)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("COPY FROM not supported with row-level security")));
	if (XactReadOnly && !rel->rd_islocaltemp)
		PreventCommandIfReadOnly("COPY FROM");

	state = BeginCopyFrom(ps, rel, qual, NULL, false, unused_source, stmt->attlist, NIL);
	state->opts.format = COPY_FORMAT_BINARY;
	input.routine = *state->routine;
	input.routine.CopyFromOneRow = copy_read_row;
	state->routine = &input.routine;
	t = MemoryContextAllocZero(state->copycontext, sizeof(VpqTable));
	t->external = true;
	t->opts = opts->table;
	t->cxt = state->copycontext;
	t->utf8 = GetDatabaseEncoding() == PG_UTF8;
	if (!stmt->filename)
	{
		file = copy_stdin(state);
		t->opts.location = psprintf("%s/%s", DataDir, FilePathName(file));
	}
	vpq_describe_columns(t, desc);
	for (int i = 0; i < t->natts; i++)
	{
		VpqColumn *col = &t->cols[i];

		if (!t->utf8)
			col->name = pg_server_to_any(col->name, strlen(col->name), PG_UTF8);
		if (!list_member_int(attrs, i + 1))
			col->kind = VPQ_K_DROPPED;
		else if (col->typid != col->basetype)
		{
			if (!input.domains)
				input.domains = palloc0_array(void *, t->natts);
			col->typid = col->basetype;
		}
		/* The executor checks NOT NULL after filtering and BEFORE triggers. */
		col->notnull = false;
		col->missing_null = true;
	}
	input.cols = t->cols;
	input.scan = vpq_copy_scan_begin(t, desc);
	pgstat_progress_update_param(PROGRESS_COPY_TYPE, stmt->filename ? PROGRESS_COPY_TYPE_FILE : PROGRESS_COPY_TYPE_PIPE);
	pgstat_progress_update_param(PROGRESS_COPY_BYTES_TOTAL, vpq_scan_listing(input.scan)->bytes);
	input.slot = MakeSingleTupleTableSlot(desc, &TTSOpsVirtual);
	rows = CopyFrom(state);
	ExecDropSingleTupleTableSlot(input.slot);
	vpq_scan_end(input.scan);
	EndCopyFrom(state);
	if (file >= 0)
		FileClose(file);
	table_close(rel, NoLock);
	free_parsestate(ps);
	return rows;
}

typedef struct CopyOutput
{
	DestReceiver dest;
	VpqCopyOptions *opts;
	WriteBuffer *buffer;
	MemoryContext row;
	uint64 rows;
} CopyOutput;

static void
copy_start(DestReceiver *dest, int operation, TupleDesc desc)
{
	CopyOutput *out = (CopyOutput *) dest;

	out->row = AllocSetContextCreate(CurrentMemoryContext, "Parquet COPY row", ALLOCSET_SMALL_SIZES);
	out->buffer = vpq_export_begin(desc, out->opts);
	if (!out->opts->table.location)
	{
		StringInfoData msg;

		pq_beginmessage(&msg, PqMsg_CopyOutResponse);
		pq_sendbyte(&msg, 1);
		pq_sendint16(&msg, desc->natts);
		for (int i = 0; i < desc->natts; i++)
			pq_sendint16(&msg, 1);
		pq_endmessage(&msg);
	}
}

void
vpq_copy_send(vpq_writer *writer)
{
	size_t len;
	const char *bytes = vpq_writer_output(writer, &len);

	while (len)
	{
		size_t n = Min(len, 65536);

		CHECK_FOR_INTERRUPTS();
		pq_putmessage(PqMsg_CopyData, bytes, n);
		pgstat_progress_incr_param(PROGRESS_COPY_BYTES_PROCESSED, n);
		bytes += n;
		len -= n;
	}
}

static bool
copy_receive(TupleTableSlot *slot, DestReceiver *dest)
{
	CopyOutput *out = (CopyOutput *) dest;
	MemoryContext old = MemoryContextSwitchTo(out->row);

	vpq_export_row(out->buffer, slot);
	MemoryContextSwitchTo(old);
	MemoryContextReset(out->row);
	pgstat_progress_update_param(PROGRESS_COPY_TUPLES_PROCESSED, ++out->rows);
	return true;
}

static void
copy_noop(DestReceiver *dest)
{
}

/* A qualified SELECT lets the rewriter enforce column ACLs and RLS. As in
 * core COPY, include partitions, exclude ordinary inheritance children. */
static Node *
copy_select(const CopyStmt *stmt, Oid *relid)
{
	Relation rel = table_openrv(stmt->relation, AccessShareLock);
	TupleDesc desc = RelationGetDescr(rel);
	SelectStmt *select = makeNode(SelectStmt);
	RangeVar *from;
	List *attrs = CopyGetAttnums(desc, rel, stmt->attlist);

	if (rel->rd_rel->relkind != RELKIND_RELATION && rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE &&
		rel->rd_rel->relkind != RELKIND_MATVIEW)
		ereport(ERROR, (errcode(ERRCODE_WRONG_OBJECT_TYPE),
						errmsg("cannot copy from relation \"%s\"", RelationGetRelationName(rel)),
						errhint("Try the COPY (SELECT ...) TO variant.")));
	*relid = RelationGetRelid(rel);
	from = makeRangeVar(get_namespace_name(RelationGetNamespace(rel)),
						pstrdup(RelationGetRelationName(rel)), -1);
	from->inh = rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE;
	select->fromClause = list_make1(from);
	foreach_int(attnum, attrs)
	{
		const char *name = NameStr(TupleDescAttr(desc, attnum - 1)->attname);

		select->targetList = lappend(select->targetList, vpq_column_target(name));
	}
	table_close(rel, NoLock);
	return (Node *) select;
}

static uint64
copy_to(PlannedStmt *pstmt, const char *sql, QueryEnvironment *env, VpqCopyOptions *opts)
{
	CopyStmt *stmt = castNode(CopyStmt, pstmt->utilityStmt);
	Oid relid = InvalidOid;
	RawStmt *raw = makeNode(RawStmt);
	List *queries;
	Query *query;
	PlannedStmt *plan;
	QueryDesc *qd;
	CopyOutput out = {0};

	raw->stmt = stmt->query ? copyObject(stmt->query) : copy_select(stmt, &relid);
	raw->stmt_location = pstmt->stmt_location;
	raw->stmt_len = pstmt->stmt_len;
	queries = pg_analyze_and_rewrite_fixedparams(raw, sql, NULL, 0, env);
	if (list_length(queries) != 1)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("COPY requires exactly one query after rewriting")));
	query = linitial_node(Query, queries);
	if (query->utilityStmt || (query->commandType != CMD_SELECT && !query->returningList))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("COPY requires a SELECT or a query with RETURNING")));
	plan = pg_plan_query(query, sql, CURSOR_OPT_PARALLEL_OK, NULL, NULL);
	if (OidIsValid(relid) && !list_member_oid(plan->relationOids, relid))
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("relation referenced by COPY statement has changed")));

	out.opts = opts;
	out.dest.mydest = DestCopyOut;
	out.dest.rStartup = copy_start;
	out.dest.receiveSlot = copy_receive;
	out.dest.rShutdown = out.dest.rDestroy = copy_noop;
	PushCopiedSnapshot(GetActiveSnapshot());
	UpdateActiveSnapshotCommandId();
	qd = CreateQueryDesc(plan, sql, GetActiveSnapshot(), InvalidSnapshot, &out.dest, NULL, env, 0);
	ExecutorStart(qd, 0);
	pgstat_progress_start_command(PROGRESS_COMMAND_COPY, relid);
	pgstat_progress_update_param(PROGRESS_COPY_COMMAND, PROGRESS_COPY_COMMAND_TO);
	pgstat_progress_update_param(PROGRESS_COPY_TYPE, stmt->filename ? PROGRESS_COPY_TYPE_FILE : PROGRESS_COPY_TYPE_PIPE);
	ExecutorRun(qd, ForwardScanDirection, 0);
	ExecutorFinish(qd);
	vpq_export_end(out.buffer);
	if (!stmt->filename)
		pq_putemptymessage(PqMsg_CopyDone);
	pgstat_progress_end_command();
	ExecutorEnd(qd);
	FreeQueryDesc(qd);
	PopActiveSnapshot();
	return out.rows;
}

void
vpq_copy(PlannedStmt *pstmt, const char *sql, QueryEnvironment *env, QueryCompletion *qc)
{
	CopyStmt *stmt = castNode(CopyStmt, pstmt->utilityStmt);
	VpqCopyOptions opts = {0};
	uint64 processed;

	PreventCommandIfParallelMode("COPY");
	copy_options(stmt, &opts);
	processed = stmt->is_from ? copy_from(stmt, sql, env, &opts) : copy_to(pstmt, sql, env, &opts);
	if (qc)
		SetQueryCompletion(qc, CMDTAG_COPY, processed);
}
