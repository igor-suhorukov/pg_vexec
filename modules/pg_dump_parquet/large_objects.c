/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * All large object layouts share pg_dump's data dumpers, table
 * of contents and database transaction. Only their output callbacks differ.
 */
#include "postgres_fe.h"

#include <unistd.h>

#include "columnar.h"
#include "dumputils.h"
#include "pg_dump.h"
#include "pg_backup_archiver.h"
#include "pg_backup_utils.h"

static bool
is_large_object(TocEntry *te)
{
	return strcmp(te->desc, "BLOBS") == 0 ||
		strcmp(te->desc, "BLOB METADATA") == 0 ||
		((strcmp(te->desc, "ACL") == 0 ||
		  strcmp(te->desc, "COMMENT") == 0 ||
		  strcmp(te->desc, "SECURITY LABEL") == 0) &&
		 strncmp(te->tag, "LARGE OBJECT", 12) == 0);
}

/* Each object begins with a NUL-delimited metadata record followed by
 * length-prefixed binary blocks. A zero block terminates a payload and a
 * zero header terminates the stream. An empty object still has a header. */
static void
start_object(ArchiveHandle *AH, TocEntry *te, Oid oid)
{
	const LoInfo *group = te->dataDumperArg;
	const char *owner = AH->public.ropt->noOwner ? "" : group->rolname;
	const char *acl = AH->public.dopt->aclsSkip ? "" : group->dacl.acl;
	PQExpBufferData header;
	char		name[32];

	snprintf(name, sizeof(name), "%u", oid);
	initPQExpBuffer(&header);
	appendPQExpBuffer(&header, "%s%c%s%c%s%c", name, 0, owner, 0, acl, 0);

	/* Use pg_dump's grantor and default-privilege handling, including for
	 * a group in which many OIDs share the same source ACL. */
	if (*acl && !buildACLCommands(name, NULL, NULL, "LARGE OBJECT", acl,
								  group->dacl.acldefault, group->rolname,
								  "", AH->public.remoteVersion, &header))
		pg_fatal("could not parse ACL for large object %u", oid);
	appendPQExpBufferChar(&header, '\0');
	append_object_notes(&header, oid);
	if (PQExpBufferBroken(&header))
		pg_fatal("out of memory writing metadata for large object %u", oid);
	send_block(*(int *) AH->formatData, header.data, header.len);
	termPQExpBuffer(&header);
}

static void
write_object(ArchiveHandle *AH, const void *data, size_t len)
{
	if (len)
		send_block(*(int *) AH->formatData, data, len);
}

static void
end_object(ArchiveHandle *AH, TocEntry *te, Oid oid)
{
	send_block(*(int *) AH->formatData, NULL, 0);
}

static void
stream_objects(ArchiveHandle *AH)
{
	int			fd = *(int *) AH->formatData;

	WriteDataChunks(AH, NULL);
	send_block(fd, NULL, 0);
	close(fd);
	pg_free(AH->formatData);
}

/* Both the table and per-object writers consume the same binary stream. */
static void
configure_object_stream(ArchiveHandle *AH, int fd)
{
	AH->formatData = pg_malloc_object(int);
	*(int *) AH->formatData = fd;
	AH->StartLOsPtr = NULL;
	AH->StartLOPtr = start_object;
	AH->WriteDataPtr = write_object;
	AH->EndLOPtr = end_object;
	AH->EndLOsPtr = NULL;
	AH->ClosePtr = stream_objects;
}

/* Move LO entries out of the SQL plan. Retain their original dump IDs so
 * dependencies, including ACLs for an entire group, continue to resolve. */
Archive *
large_object_archive(Archive *source, int fd, bool separate)
{
	ArchiveHandle *AH = (ArchiveHandle *) source;
	pg_compress_specification compression = {0};
	Archive	   *side;

	compression.algorithm = PG_COMPRESSION_NONE;
	if (separate)
	{
		side = CreateArchive(NULL, archNull, compression, false, archModeWrite,
							 NULL, DATA_DIR_SYNC_METHOD_FSYNC);
		configure_object_stream((ArchiveHandle *) side, fd);
	}
	else
	{
		side = CreateArchive(psprintf("/dev/fd/%d", fd), archCustom, compression,
							 false, archModeWrite, NULL, DATA_DIR_SYNC_METHOD_FSYNC);
		close(fd);
	}
	SetArchiveOptions(side, source->dopt, source->ropt);
	side->remoteVersion = source->remoteVersion;
	side->remoteVersionStr = source->remoteVersionStr;
	((ArchiveHandle *) side)->connection = AH->connection;

	for (TocEntry *te = AH->toc->next; te != AH->toc; te = te->next)
	{
		TocEntry   *copy;
		int			reqs = te->reqs;

		if (!reqs || (!(reqs & REQ_SPECIAL) && !is_large_object(te)))
			continue;
		if (!(reqs & REQ_SPECIAL))
			te->reqs = 0;
		/* Per-object metadata comes directly from the loaded catalogs. */
		if (separate && !te->dataDumper)
			continue;
		copy = ArchiveEntry(side, te->catalogId, te->dumpId,
							ARCHIVE_OPTS(.tag = te->tag,
										 .description = te->desc,
										 .section = te->section,
										 .owner = source->ropt->noOwner ? "" : te->owner,
										 .createStmt = te->defn,
										 .dropStmt = te->dropStmt,
										 .deps = te->dependencies,
										 .nDeps = te->nDeps,
										 .dumpFn = te->dataDumper,
										 .dumpArg = te->dataDumperArg));
		copy->reqs = reqs;
	}
	return side;
}

/*
 * The decoder runs in its own process. Let pg_restore render the archive
 * into SQL, and pass complete batches back to the active restore transaction.
 * Never parse or split SQL text (comments and identifiers can span lines).
 */
static PQExpBufferData sql;
static PrintTocDataPtrType print_data;
static bool in_objects;

static void
flush_sql(void)
{
	if (sql.len)
		send_block(STDOUT_FILENO, sql.data, sql.len);
	resetPQExpBuffer(&sql);
}

static size_t
capture_commands(ArchiveHandle *AH, const void *data, size_t len)
{
	appendBinaryPQExpBuffer(&sql, data, len);
	if (PQExpBufferBroken(&sql))
		pg_fatal("out of memory decoding large objects");
	/* StartRestoreLO, dump_lo_buf and EndRestoreLO each issue one complete
	 * statement per ahprintf. Outside this callback SQL can be fragmented. */
	if (in_objects && sql.len >= 1024 * 1024)
		flush_sql();
	return len;
}

static void
print_objects(ArchiveHandle *AH, TocEntry *te)
{
	/* Suppress only the transaction wrappers around each BLOBS group. */
	AH->public.ropt->single_txn = true;
	in_objects = true;
	print_data(AH, te);
	in_objects = false;
	AH->public.ropt->single_txn = false;
	flush_sql();
}

int
decode_large_objects(void)
{
	Archive	   *archive = OpenArchive(NULL, archCustom);
	ArchiveHandle *AH = (ArchiveHandle *) archive;

	SetArchiveOptions(archive, NULL, NewRestoreOptions());
	ProcessArchiveRestoreOptions(archive);
	for (TocEntry *te = AH->toc->next; te != AH->toc; te = te->next)
		if (!(te->reqs & REQ_SPECIAL) && !is_large_object(te))
			pg_fatal("unexpected large object archive entry: %s", te->desc);

	initPQExpBuffer(&sql);
	print_data = AH->PrintTocDataPtr;
	AH->PrintTocDataPtr = print_objects;
	AH->CustomOutPtr = capture_commands;
	RestoreArchive(archive);
	CloseArchive(archive);
	flush_sql();
	termPQExpBuffer(&sql);
	send_block(STDOUT_FILENO, NULL, 0);
	return archive->n_errors ? 1 : 0;
}
