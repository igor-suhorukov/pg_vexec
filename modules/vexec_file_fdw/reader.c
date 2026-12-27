/* SPDX-License-Identifier: Apache-2.0 */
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
#include "vexec_fdw_writer.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(vexec_file_handler);
PG_FUNCTION_INFO_V1(vexec_file_validator);

typedef struct FileReader
{
	char	   *filename;
	List	   *options;
	bool		binary;
	CopyFromState copy;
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

static void
file_paths(PlannerInfo *root, RelOptInfo *rel, Oid id)
{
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

static void
open_file(ForeignScanState *scan)
{
	FileReader *s = scan->fdw_state;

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
	found = NextCopyFrom(s->copy, scan->ss.ps.ps_ExprContext, values, nulls);
	error_context_stack = error.previous;
	return found;
}

static TupleTableSlot *
iterate_file(ForeignScanState *scan)
{
	TupleTableSlot *slot = scan->ss.ss_ScanTupleSlot;

	ExecClearTuple(slot);
	if (file_row(scan, slot->tts_values, slot->tts_isnull))
		ExecStoreVirtualTuple(slot);
	return slot;
}

/* Feed COPY's delimited decoder into column buffers directly. No heap
 * tuple or per-row virtual slot is constructed on the batch path. */
static int
file_columns(ForeignScanState *scan, int room, int ncols,
			 const VexecFdwRequest *req, VexecSourceBatch *out)
{
	FileReader *s = scan->fdw_state;
	TupleDesc	desc = RelationGetDescr(scan->ss.ss_currentRelation);
	Datum	   *values;
	bool	   *nulls;
	int			row;

	if (s->binary)
		return -1;
	values = palloc_array(Datum, desc->natts);
	nulls = palloc_array(bool, desc->natts);
	for (int j = 0; j < ncols; j++)
		vexec_fdw_allocate(&out->columns[j], TupleDescAttr(desc, req[j].attnum - 1),
						   room, req[j].layouts);
	for (row = 0; row < room; row++)
	{
		if (!file_row(scan, values, nulls))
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
	static const VexecFdwRoutineV2 batch = {sizeof(batch), iterate_file, file_columns};
	FdwRoutine *fdw = makeNode(FdwRoutine);

	fdw->GetForeignRelSize = estimate_file;
	fdw->GetForeignPaths = file_paths;
	fdw->GetForeignPlan = plan_file;
	fdw->BeginForeignScan = begin_file;
	fdw->IterateForeignScan = iterate_file;
	fdw->ReScanForeignScan = restart_file;
	fdw->EndForeignScan = end_file;
	vexec_fdw_publish_v2(&batch);
	PG_RETURN_POINTER(fdw);
}
