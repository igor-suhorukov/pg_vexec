/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "postgres.h"

#include "access/reloptions.h"
#include "catalog/pg_authid_d.h"
#include "catalog/pg_foreign_table_d.h"
#include "commands/copy.h"
#include "commands/defrem.h"
#include "executor/executor.h"
#include "foreign/foreign.h"
#include "optimizer/pathnode.h"
#include "optimizer/planmain.h"
#include "optimizer/restrictinfo.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "port/simd.h"
#include "storage/fd.h"
#include "utils/wait_event.h"
#include "vexec_fdw_writer.h"
#include "vexec_fdw_copy.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(vexec_file_handler);
PG_FUNCTION_INFO_V1(vexec_file_validator);

typedef struct FileReader
{
	char	   *filename;
	List	   *options;
	bool		binary;
	bool		ordered;
	CopyFromState copy;
	int			workers;
	File		file;
	pgoff_t		length;
	pgoff_t		pos;
	pgoff_t		end;
	pg_atomic_uint64 local;
	pg_atomic_uint64 *next;
} FileReader;

static void
file_options(FileReader *s, List *options)
{
	foreach_ptr(DefElem, opt, options)
	{
		const char *key = opt->defname;

		if (!strcmp(key, "filename"))
		{
			s->filename = defGetString(opt);
			if (!is_absolute_path(s->filename))
				ereport(ERROR, (errmsg("filename must be an absolute path")));
			continue;
		}
		if (!strcmp(key, "parallel_workers"))
		{
			s->workers = pg_strtoint32(defGetString(opt));
			if (s->workers < 0 || s->workers > 1024)
				elog(ERROR, "invalid parallel_workers");
			continue;
		}
		if (!strcmp(key, "format"))
		{
			char	   *format = defGetString(opt);

			s->binary = !pg_strcasecmp(format, "binary");
			if (!s->binary && pg_strcasecmp(format, "text") && pg_strcasecmp(format, "csv"))
				ereport(ERROR, (errmsg("unsupported file format")));
		}
		else if (strcmp(key, "header") && strcmp(key, "delimiter") &&
				 strcmp(key, "null") && strcmp(key, "quote") &&
				 strcmp(key, "escape") && strcmp(key, "encoding"))
			ereport(ERROR, (errcode(ERRCODE_FDW_INVALID_OPTION_NAME),
							errmsg("unsupported file option \"%s\"", key)));
		s->options = lappend(s->options, opt);
	}
	if (s->workers)
		foreach_ptr(DefElem, opt, s->options)
			if ((!strcmp(opt->defname, "format") && pg_strcasecmp(defGetString(opt), "text")) ||
				!strcmp(opt->defname, "header") || !strcmp(opt->defname, "encoding"))
				elog(ERROR, "parallel files require headerless text in database encoding");
	if (!s->filename)
		ereport(ERROR, (errmsg("filename is required")));
}

Datum
vexec_file_validator(PG_FUNCTION_ARGS)
{
	List	   *options = untransformRelOptions(PG_GETARG_DATUM(0));
	FileReader	reader = {0};

	if (PG_GETARG_OID(1) == ForeignTableRelationId)
	{
		if (!has_privs_of_role(GetUserId(), ROLE_PG_READ_SERVER_FILES))
			ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							errmsg("setting file options requires pg_read_server_files")));
		file_options(&reader, options);
		ProcessCopyOptions(NULL, NULL, true, reader.options);
	}
	else if (options)
		ereport(ERROR, (errmsg("only foreign table options are supported")));
	PG_RETURN_VOID();
}

static void
estimate_file(PlannerInfo *root, RelOptInfo *rel, Oid id)
{
	rel->rows = rel->tuples > 0 ? rel->tuples : 10000;
}

static bool
parallel_file(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte)
{
	FileReader	s = {0};

	file_options(&s, GetForeignTable(rte->relid)->options);
	return s.workers > 0;
}

static void
file_paths(PlannerInfo *root, RelOptInfo *rel, Oid id)
{
	if (rel->consider_parallel && !rel->lateral_relids)
	{
		FileReader	s = {0};

		file_options(&s, GetForeignTable(id)->options);
		if (s.workers)
		{
			double		rows = rel->rows / s.workers;
			ForeignPath *path = create_foreignscan_path(root, rel, NULL, rows,
														0, 0, rows, NIL, NULL, NULL, NIL, NIL);

			path->path.parallel_workers = s.workers;
			path->path.parallel_safe = path->path.parallel_aware = true;
			add_partial_path(rel, (Path *) path);
		}
	}
	add_path(rel, (Path *) create_foreignscan_path(root, rel, NULL, rel->rows,
												   0, 0, rel->rows, NIL, NULL, NULL, NIL, NIL));
}

static ForeignScan *
plan_file(PlannerInfo *root, RelOptInfo *rel, Oid id, ForeignPath *path,
		  List *tlist, List *clauses, Plan *outer)
{
	return make_foreignscan(tlist, extract_actual_clauses(clauses, false),
							rel->relid, NIL, NIL, NIL, NIL, outer);
}

/* COPY's data source has no closure. Scope this dynamically around each
 * decoder call, including recursive scans from a type input function. */
static FileReader *active_file;

#define FILE_RANGE (128 * 1024)

static int
read_bytes(FileReader *s, void *buf, int n, pgoff_t pos)
{
	int			got = FileRead(s->file, buf, n, pos, WAIT_EVENT_DATA_FILE_READ);

	if (got <= 0)
		ereport(ERROR, (errcode_for_file_access(),
						errmsg("cannot read file \"%s\" at offset " INT64_FORMAT, s->filename, (int64) pos)));
	return got;
}

/* The same boundary calculation serves both adjacent ranges, including
 * records spanning many ranges, EOF without LF and cuts exactly at LF. */
static pgoff_t
record_start(FileReader *s, pgoff_t pos)
{
	uint8		buf[4096];

	if (!pos || pos >= s->length)
		return Min(pos, s->length);
	pos--;
	while (pos < s->length)
	{
		int			n = read_bytes(s, buf, Min(sizeof(buf), s->length - pos), pos);
		int			i = 0;

		CHECK_FOR_INTERRUPTS();
		while (i + sizeof(Vector8) <= n)
		{
			Vector8		v;

			vector8_load(&v, buf + i);
			if (vector8_has(v, '\n'))
				break;
			i += sizeof(Vector8);
		}
		while (i < n)
		{
			if (buf[i] == '\n')
			{
				/* COPY text permits escaped physical newlines. Keep the
				 * entire logical record on one worker even in that case. */
				pgoff_t		before = pos + i;
				int			slashes = 0;

				while (before > 0)
				{
					uint8		ch;

					read_bytes(s, &ch, 1, --before);
					if (ch == '\r' && before == pos + i - 1)
						continue;
					if (ch != '\\')
						break;
					slashes++;
				}
				if (!(slashes % 2))
					return pos + i + 1;
			}
			i++;
		}
		pos += n;
	}
	return s->length;
}

static int
range_data(void *buf, int minread, int maxread)
{
	FileReader *s = active_file;
	int			got = 0;

	do
	{
		while (s->pos == s->end)
		{
			uint64		from = pg_atomic_fetch_add_u64(s->next, FILE_RANGE);

			if (from >= s->length)
				return got;
			s->pos = record_start(s, from);
			s->end = record_start(s, from + FILE_RANGE);
		}
		{
			int			n = read_bytes(s, (char *) buf + got,
									   Min(maxread - got, s->end - s->pos), s->pos);

			s->pos += n;
			got += n;
		}
	} while (got < minread);
	return got;
}

static Size
range_size(ForeignScanState *scan, ParallelContext *pcxt)
{
	return sizeof(pg_atomic_uint64);
}

static void
range_init(ForeignScanState *scan, ParallelContext *pcxt, void *area)
{
	FileReader *s = scan->fdw_state;

	s->next = area;
	pg_atomic_init_u64(s->next, 0);
}

static void
range_worker(ForeignScanState *scan, shm_toc *toc, void *area)
{
	FileReader *s = scan->fdw_state;

	s->next = area;
}

static void
open_file(ForeignScanState *scan)
{
	FileReader *s = scan->fdw_state;

	if (scan->ss.ps.plan->parallel_aware)
	{
		if (!s->next)
			s->next = &s->local;
		pg_atomic_init_u64(&s->local, 0);
		s->pos = s->end = 0;
		s->file = PathNameOpenFile(s->filename, O_RDONLY | PG_BINARY);
		if (s->file < 0 || (s->length = FileSize(s->file)) < 0)
			ereport(ERROR, (errcode_for_file_access(),
							errmsg("cannot open file \"%s\": %m", s->filename)));
		s->copy = BeginCopyFrom(NULL, scan->ss.ss_currentRelation, NULL, NULL,
								false, range_data, NIL, s->options);
		return;
	}
	s->copy = BeginCopyFrom(NULL, scan->ss.ss_currentRelation, NULL, s->filename,
							false, NULL, NIL, s->options);
}

static void
begin_file(ForeignScanState *scan, int flags)
{
	FileReader *s = palloc0(sizeof(*s));
	Oid			id = RelationGetRelid(scan->ss.ss_currentRelation);

	scan->fdw_state = s;
	file_options(s, GetForeignTable(id)->options);
	if (!(flags & EXEC_FLAG_EXPLAIN_ONLY))
		open_file(scan);
}

static bool
file_row(ForeignScanState *scan, Datum *values, bool *nulls)
{
	FileReader *s = scan->fdw_state;
	ErrorContextCallback error;
	bool		found;

	error.callback = CopyFromErrorCallback;
	error.arg = s->copy;
	error.previous = error_context_stack;
	error_context_stack = &error;
	if (s->next)
	{
		FileReader *saved = active_file;

		active_file = s;
		PG_TRY();
		{
			found = NextCopyFrom(s->copy, scan->ss.ps.ps_ExprContext, values, nulls);
		}
		PG_FINALLY();
		{
			active_file = saved;
		}
		PG_END_TRY();
	}
	else
		found = NextCopyFrom(s->copy, scan->ss.ps.ps_ExprContext, values, nulls);
	error_context_stack = error.previous;
	return found;
}

static TupleTableSlot *
iterate_file(ForeignScanState *scan)
{
	TupleTableSlot *slot = scan->ss.ss_ScanTupleSlot;

	MemoryContext old;
	bool		found;

	ExecClearTuple(slot);
	old = MemoryContextSwitchTo(scan->ss.ps.ps_ExprContext->ecxt_per_tuple_memory);
	found = file_row(scan, slot->tts_values, slot->tts_isnull);
	MemoryContextSwitchTo(old);
	if (found)
		ExecStoreVirtualTuple(slot);
	return slot;
}

static void
file_demand(ForeignScanState *scan, void *state, const VexecFdwDemand *demand)
{
	FileReader *s = scan->fdw_state;

	s->ordered = demand->defer_decode;
}

/* Feed COPY's decoder into column buffers directly. No heap
 * tuple or per-row virtual slot is constructed on the batch path. */
static int
file_columns(ForeignScanState *scan, int room, int ncols,
			 const VexecFdwRequest *req, VexecSourceBatch *out)
{
	TupleDesc	desc = RelationGetDescr(scan->ss.ss_currentRelation);
	FileReader *s = scan->fdw_state;
	Datum	   *values;
	bool	   *nulls;
	int			row;

	values = palloc_array(Datum, desc->natts);
	nulls = palloc_array(bool, desc->natts);
	for (int j = 0; j < ncols; j++)
		vexec_fdw_allocate(&out->columns[j], TupleDescAttr(desc, req[j].attnum - 1),
						   room, req[j].layouts);
	for (row = 0; row < room; row++)
	{
		CHECK_FOR_INTERRUPTS();
		if (s->ordered && row > 0)
		{
			if (!vexec_copy_try_row(s->copy, values, nulls))
				break;
		}
		else if (!file_row(scan, values, nulls))
			break;
		for (int j = 0; j < ncols; j++)
		{
			int			k = req[j].attnum - 1;

			if (!nulls[k])
				vexec_fdw_write(&out->columns[j], TupleDescAttr(desc, k), row,
								values[k], true);
		}
	}
	return row;
}

static void
end_file(ForeignScanState *scan)
{
	FileReader *s = scan->fdw_state;

	if (s->copy)
		EndCopyFrom(s->copy);
	s->copy = NULL;
	if (s->next)
		FileClose(s->file);
}

static void
restart_file(ForeignScanState *scan)
{
	end_file(scan);
	open_file(scan);
}

Datum
vexec_file_handler(PG_FUNCTION_ARGS)
{
	static const VexecFdwRoutineV2 batch = {sizeof(batch), iterate_file, file_columns, true};
	static const VexecFdwCapabilities caps = {
		sizeof(caps), iterate_file, &batch,
		VEXEC_FDW_SAFE_READAHEAD | VEXEC_FDW_ORDERED_ERRORS | VEXEC_FDW_DEFERRED_DECODE |
		VEXEC_FDW_EXACT_DEMAND, file_demand
	};
	FdwRoutine *fdw = makeNode(FdwRoutine);

	fdw->IsForeignScanParallelSafe = parallel_file;
	fdw->EstimateDSMForeignScan = range_size;
	fdw->InitializeDSMForeignScan = range_init;
	fdw->ReInitializeDSMForeignScan = range_init;
	fdw->InitializeWorkerForeignScan = range_worker;
	fdw->GetForeignRelSize = estimate_file;
	fdw->GetForeignPaths = file_paths;
	fdw->GetForeignPlan = plan_file;
	fdw->BeginForeignScan = begin_file;
	fdw->IterateForeignScan = iterate_file;
	fdw->ReScanForeignScan = restart_file;
	fdw->EndForeignScan = end_file;
	vexec_fdw_publish_v2(&batch);
	vexec_fdw_publish_capabilities(&caps);
	PG_RETURN_POINTER(fdw);
}
