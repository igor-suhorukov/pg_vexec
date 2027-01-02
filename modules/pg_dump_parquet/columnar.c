/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Archive callbacks for pg_dump's table-data entries. Each COPY message is
 * one complete CSV record, even when a quoted value contains line breaks.
 * Deliver whole batches to one Arrow process, on a separate pipe per worker.
 */
#include "postgres_fe.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "columnar.h"
#include "parallel.h"
#include "pg_backup_utils.h"
#include "pg_dump.h"
#include "port/pg_bswap.h"

typedef struct
{
	int			input;
	int			output;
} Channel;

typedef struct
{
	Channel    *channels;
	int			tickets[2];
	int			fd;
	PQExpBufferData batch;
	int			rows;
	bool		dataStarted;
} ExportState;

static SimpleStringList writer_options;
static int	option_count;
static const char *object_layout = "table";

void
columnar_option(const char *name, const char *value)
{
	if (strcmp(name, "large-object-layout") == 0)
	{
		if (strcmp(value, "auto") && strcmp(value, "table") &&
			strcmp(value, "archive") && strcmp(value, "objects"))
			pg_fatal("--large-object-layout must be auto, table, archive or objects");
		object_layout = strcmp(value, "auto") == 0 ? "table" : value;
		return;
	}
	simple_string_list_append(&writer_options, value ? psprintf("--%s=%s", name, value) :
							  psprintf("--%s", name));
	option_count++;
}

/* Check the size once for large payloads, before buffering a potentially
 * multi-terabyte sparse object. Small objects incur no additional queries. */
void
check_object_size(PGconn *conn, Oid oid, int fd, int64 offset)
{
	int64		length;

	if (strcmp(object_layout, "table") != 0 || PQserverVersion(conn) < 90300)
		return;
	length = lo_lseek64(conn, fd, 0, SEEK_END);
	if (length < 0 || lo_lseek64(conn, fd, offset, SEEK_SET) != offset)
		pg_fatal("could not seek in large object %u: %s", oid, PQerrorMessage(conn));
	if (length > PG_INT32_MAX)
		pg_fatal("large object %u exceeds the Parquet binary value limit, use --large-object-layout=objects or archive", oid);
}

static void
write_bytes(int fd, const void *data, size_t len)
{
	const char *pos = data;

	while (len > 0)
	{
		ssize_t		n = write(fd, pos, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			pg_fatal("could not write to export pipe: %m");
		pos += n;
		len -= n;
	}
}

/* Network-order length followed by payload. A zero ends a table or stream. */
void
send_block(int fd, const void *data, size_t len)
{
	uint32		size;

	if (len > PG_UINT32_MAX)
		pg_fatal("export block exceeds 4 GB");
	size = pg_hton32((uint32) len);

	write_bytes(fd, &size, sizeof(size));
	write_bytes(fd, data, len);
}

static void
flush_batch(ExportState *state)
{
	PQExpBuffer batch = &state->batch;

	if (PQExpBufferBroken(batch))
		pg_fatal("out of memory buffering COPY data");
	if (batch->len)
		send_block(state->fd, batch->data, batch->len);
	resetPQExpBuffer(batch);
	state->rows = 0;
}

/* PostgreSQL identifiers cannot contain NUL. Keep every other byte intact. */
static void
start_table(ArchiveHandle *AH, TocEntry *te)
{
	ExportState *state = AH->formatData;
	const TableDataInfo *td = te->dataDumperArg;
	const TableInfo *table = td->tdtable;
	PQExpBuffer header = &state->batch;

	appendPQExpBuffer(header, "%s%c%s", te->namespace, 0, te->tag);
	for (int i = 0; i < table->numatts; i++)
	{
		/* Same projection as pg_dump's fmtCopyColumnList. */
		if (!table->attisdropped[i] && !table->attgenerated[i])
			appendPQExpBuffer(header, "%c%s%c%s", 0, table->attnames[i],
							  0, table->atttypnames[i]);
	}
	flush_batch(state);
}

static void
write_row(ArchiveHandle *AH, const void *data, size_t len)
{
	ExportState *state = AH->formatData;

	appendBinaryPQExpBuffer(&state->batch, data, len);
	if (++state->rows >= 65536 || state->batch.len >= 8 * 1024 * 1024)
		flush_batch(state);
}

static void
end_table(ArchiveHandle *AH, TocEntry *te)
{
	ExportState *state = AH->formatData;

	flush_batch(state);
	send_block(state->fd, NULL, 0);
}

/*
 * ParallelBackupStart forks a private copy of the archive on POSIX.
 * Workers claim one output descriptor apiece from a pipe of int-sized
 * tickets. Only the leader may send the end-of-stream markers.
 */
static void
claim_channel(ArchiveHandle *AH)
{
	ExportState *state = AH->formatData;
	int			index;

	close(state->tickets[1]);
	if (read(state->tickets[0], &index, sizeof(index)) != sizeof(index))
		pg_fatal("could not acquire export channel");
	close(state->tickets[0]);
	state->fd = state->channels[index].output;
	for (int i = 0; i < AH->public.numWorkers; i++)
		if (i != index)
			close(state->channels[i].output);
}

static void
release_channel(ArchiveHandle *AH)
{
	ExportState *state = AH->formatData;

	close(state->fd);
}

static int
dump_job(ArchiveHandle *AH, TocEntry *te)
{
	WriteDataChunksForTocEntry(AH, te);
	return 0;
}

/*
 * Let the plain archiver generate the restore script in its normal order
 * using the very same TOC and transaction. Record COPY boundaries explicitly:
 * schema SQL may itself contain COPY commands, comments or function bodies.
 * Send the pre-data script, followed by (per-load SQL, source schema,
 * source table, target schema, target table) groups and the final SQL.
 * PostgreSQL strings cannot contain the NUL field separator.
 */
static void
finish_pre_data(ExportState *state)
{
	if (!state->dataStarted)
	{
		appendPQExpBufferChar(&state->batch, '\0');
		state->dataStarted = true;
	}
}

static size_t
capture_sql(ArchiveHandle *AH, const void *data, size_t len)
{
	ExportState *state = AH->formatData;
	TocEntry   *te = AH->currentTE;

	if (te && (te->section == SECTION_DATA || te->section == SECTION_POST_DATA))
		finish_pre_data(state);
	appendBinaryPQExpBuffer(&state->batch, data, len);
	return len;
}

static void
capture_copy(ArchiveHandle *AH, TocEntry *te)
{
	ExportState *state = AH->formatData;
	PQExpBuffer sql = &state->batch;
	const TableInfo *target = te->formatData;

	finish_pre_data(state);
	appendPQExpBuffer(sql, "%c%s%c%s%c%s%c%s%c", 0, te->namespace, 0, te->tag,
					  0, target->dobj.namespace->dobj.name, 0, target->dobj.name, 0);
}

static void
write_restore_plan(ArchiveHandle *AH)
{
	RestoreOptions *ropt = AH->public.ropt;
	ExportState *state = AH->formatData;

	/* These fragments go to libpq, without psql meta-commands. */
	ropt->filename = NULL;
	ropt->compression_spec.algorithm = PG_COMPRESSION_NONE;
	ropt->restrict_key = NULL;
	AH->CustomOutPtr = capture_sql;
	AH->PrintTocDataPtr = capture_copy;
	RestoreArchive(&AH->public);
	AH->CustomOutPtr = NULL;
	finish_pre_data(state);
	flush_batch(state);
}

static void
io_script(const char *argv0, char *path)
{
	if (find_my_exec(argv0, path) < 0)
		pg_fatal("could not locate executable");
	get_parent_directory(path);
	join_path_components(path, path, "pg_dump_parquet_io");
}

void
restore_tables(int argc, char **argv)
{
	char		path[MAXPGPATH];
	char	  **args = pg_malloc_array(char *, argc + 5);
	char		executable[MAXPGPATH];

	io_script(argv[0], path);
	args[0] = "python3";
	args[1] = "-I";
	args[2] = "-B";
	args[3] = path;
	if (find_my_exec(argv[0], executable) < 0)
		pg_fatal("could not locate executable");
	args[4] = argv[1];
	args[5] = executable;
	memcpy(args + 6, argv + 2, (argc - 1) * sizeof(char *));
	execvp(args[0], args);
	pg_fatal("could not execute python3: %m");
}

static pid_t
start_writer(ArchiveHandle *AH, const char *argv0, const char *format,
			 const char *destination, bool compression_given, int tables, int jobs)
{
	ExportState *state = AH->formatData;
	pg_compress_specification *spec = &AH->compression_spec;
	char		path[MAXPGPATH];
	char	  **args = pg_malloc_array(char *, jobs + option_count + 11);
	int			n = 0;
	pid_t		pid;

	if (spec->options || (spec->algorithm == PG_COMPRESSION_LZ4 && spec->level != 0))
		pg_fatal("unsupported Parquet compression options");
	io_script(argv0, path);

	args[n++] = "python3";
	args[n++] = "-I";
	args[n++] = "-B";
	args[n++] = path;
	args[n++] = (char *) format;
	args[n++] = (char *) destination;
	args[n++] = (char *) (compression_given ? get_compress_algorithm_name(spec->algorithm) : "zstd");
	args[n++] = psprintf("%d", compression_given ? spec->level : 1);
	args[n++] = psprintf("%d", tables);
	args[n++] = AH->dosync ? "sync" : "no-sync";
	state->channels = pg_malloc_array(Channel, jobs);
	for (int i = 0; i < jobs; i++)
	{
		int			fds[2];

		if (pipe(fds) < 0)
			pg_fatal("could not create export pipe: %m");
#ifdef F_SETPIPE_SZ
		/* Amortize context switches when the kernel allows larger pipes. */
		(void) fcntl(fds[1], F_SETPIPE_SZ, 1024 * 1024);
#endif
		state->channels[i].input = fds[0];
		state->channels[i].output = fds[1];
		args[n++] = psprintf("%d", fds[0]);
	}
	for (SimpleStringListCell *opt = writer_options.head; opt; opt = opt->next)
		args[n++] = opt->val;
	args[n] = NULL;

	pid = fork();
	if (pid < 0)
		pg_fatal("could not start export writer: %m");
	if (pid == 0)
	{
		for (int i = 0; i < jobs; i++)
			close(state->channels[i].output);
		execvp(args[0], args);
		perror("could not execute python3");
		_exit(1);
	}
	for (int i = 0; i < jobs; i++)
		close(state->channels[i].input);
	return pid;
}

void
export_tables(Archive *archive, const char *argv0, const char *format,
			  const char *destination, bool compression_given)
{
	ArchiveHandle *AH = (ArchiveHandle *) archive;
	ExportState state = {0};
	ParallelState *workers;
	int			jobs = archive->numWorkers;
	int			tables = 0;
	bool		globals = configure_globals();
	bool		objects = false;
	bool		empty_objects = archive->dopt->outputLOs &&
		strcmp(object_layout, "table") == 0 && strcmp(format, "iceberg") == 0;
	Archive	   *side = NULL;
	int			status;
	pid_t		writer;
	pid_t		result;

	for (TocEntry *te = AH->toc->next; te != AH->toc; te = te->next)
	{
		if (te->dataDumper && (te->reqs & REQ_DATA))
		{
			if (strcmp(te->desc, "BLOBS") == 0)
			{
				objects = true;
				continue;
			}
			if (strcmp(te->desc, "TABLE DATA") != 0 || !te->copyStmt || !te->formatData)
				pg_fatal("unexpected data entry: %s", te->desc);
			/* The loader builds COPY from the target and Arrow column names. */
			te->copyStmt = NULL;
			tables++;
		}
	}
	/* A whole database can consist entirely of definitions. Preserve errors
	 * for unintended empty table selections and data-only exports. */
	if (!tables && !objects && !globals &&
		!(archive->dopt->dumpSchema &&
		  (archive->dopt->include_everything || !archive->dopt->dumpData)))
		pg_fatal("no table data selected for export");
	/* A COPY stream belongs to exactly one worker. */
	archive->numWorkers = jobs = Min(jobs, Max(tables, 1));
	if (objects)
		columnar_option("large-objects", object_layout);
	else if (empty_objects)
		/* An Iceberg refresh may have lost its last large object. */
		columnar_option("large-objects", "empty");

	AH->formatData = &state;
	AH->StartDataPtr = start_table;
	AH->WriteDataPtr = write_row;
	AH->EndDataPtr = end_table;
	AH->ClonePtr = claim_channel;
	AH->DeClonePtr = release_channel;
	AH->WorkerJobDumpPtr = dump_job;
	initPQExpBuffer(&state.batch);
	writer = start_writer(AH, argv0, format, destination, compression_given, tables, jobs + objects);
	signal(SIGPIPE, SIG_IGN);
	state.fd = state.channels[0].output;
	if (objects)
		side = large_object_archive(archive, state.channels[jobs].output,
									strcmp(object_layout, "archive") != 0);
	write_restore_plan(AH);
	if (globals)
		write_globals(archive, state.fd);
	if (side)
		CloseArchive(side);
	if (jobs > 1 && pipe(state.tickets) < 0)
		pg_fatal("could not create worker pipe: %m");

	workers = ParallelBackupStart(AH);
	if (jobs > 1)
	{
		close(state.tickets[0]);
		for (int i = 0; i < jobs; i++)
			write_bytes(state.tickets[1], &i, sizeof(i));
		close(state.tickets[1]);
	}
	WriteDataChunks(AH, workers);
	ParallelBackupEnd(AH, workers);

	/* An aborted COPY or worker failure must be distinguishable from EOF. */
	for (int i = 0; i < jobs; i++)
	{
		send_block(state.channels[i].output, NULL, 0);
		close(state.channels[i].output);
	}
	do
		result = waitpid(writer, &status, 0);
	while (result < 0 && errno == EINTR);
	if (result < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		pg_fatal("%s export failed", format);
	termPQExpBuffer(&state.batch);
	free(state.channels);
	AH->formatData = NULL;
}
