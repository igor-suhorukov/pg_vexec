/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * write.c
 *	  The write buffer: rows inserted into a table of its own files, kept in
 *	  Arrow's layouts until they become a Parquet file -- and the files'
 *	  deletions at the ends of transactions.  After ch_table_engines'
 *	  buffer.c.
 *
 *	  A buffer holds the rows of one relation, one subtransaction and one
 *	  command id; a row of another command or subtransaction makes the file
 *	  first.  It becomes a file as the query that wrote ends (ExecutorFinish),
 *	  as COPY, CREATE TABLE AS and a rewrite end (finish_bulk_insert, the
 *	  utility hook), before commit and PREPARE, before its subtransaction
 *	  commits, as a scan begins whose snapshot would see its rows, and at
 *	  vexec_parquet.buffer_rows or vexec_parquet.buffer_mb.  The file's row
 *	  of vexec_parquet.files is inserted under the buffer's command id.
 *
 *	  Each row gets its row id, its TID, as it enters: from a range taken
 *	  from the storage's counter, in chunks that grow to the buffer's limit.
 *	  A file's rows are of consecutive ids: a new range that does not follow
 *	  the last makes the file first.  Ids a subtransaction's abort took rows
 *	  of are never given again: an index may name them.
 *
 *	  vexec's sink's batches go into the same buffers, their columns copied
 *	  in at once (vpq_buffer_put_batch()).
 *
 *	  A file a transaction writes is deleted where it aborts, and the
 *	  directories of the storages it drops where it commits; whatever a
 *	  crash leaves VACUUM finds (am.c).
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <float.h>
#include <math.h>

#include "access/detoast.h"
#include "access/xact.h"
#include "catalog/pg_authid.h"
#include "common/file_utils.h"
#include "storage/fd.h"
#include "storage/lmgr.h"
#include "utils/acl.h"
#include "utils/hsearch.h"
#include "executor/executor.h"
#include "executor/tuptable.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"
#include "varatt.h"

#include "vpq_copy.h"
#include "convert.h"
#include "stats.h"
#include "vexec_sink.h"

typedef struct ColBuf
{
	VpqColumn	col;			/* a copy: the buffer outlives no relcache entry it needs */
	int			width;			/* fixed: bytes a value; 0: offsets and bytes; -1: bits */
	bool		image;			/* a numeric(p,s) of this file kept as its values' images: a NaN came */
	int			iceberg_width;	/* target integer width, independent of the SQL column */
	uint8	   *validity;
	char	   *values;
	Size		values_cap;
	char	   *data;
	Size		data_len;
	Size		data_cap;
	int64		nulls;
} ColBuf;

struct WriteBuffer
{
	Oid			relid;
	VpqStorage	storage;
	char	   *dir;
	bool		s3;
	SubTransactionId subid;
	CommandId	cid;
	MemoryContext cxt;
	int			ncols;
	ColBuf	   *cols;
	int64		nrows;
	int64		cap;			/* rows the column buffers hold */
	Size		bytes;
	uint64		first_rowid;	/* of the buffered rows */
	uint64		next_rowid;		/* the taken range, [next_rowid, end_rowid) */
	uint64		end_rowid;
	uint64		chunk;
	char	   *codec;
	int			level;
	int			row_group_rows;
	int			page_bytes;
	bool		dir_made;
	VpqOptions *lakefs;
	vpq_iceberg *iceberg;
	bool		overwrite;
	bool		expire;
	bool		inventory;
	List	   *written;
	const vpq_grant *grant;
	char	   *rest;
	char	   *base;
	List	   *files;
	HTAB	   *deleted;
	bool		finished;
	bool		utf8;

	/* COPY TO has its own statement-local buffer, outside the table list. */
	VpqCopyOptions *copy;
	vpq_writer *stream;
	MemoryContextCallback cleanup;
	FmgrInfo   *output;
	bool	   *bloom;
	Size		row_bytes;
	int64		file_bytes;
	uint64		part;
};

typedef struct PendingDelete
{
	char	   *path;
	bool		dir;
	bool		at_commit;
	bool		rest;
	const vpq_grant *grant;
	SubTransactionId subid;
} PendingDelete;

/* Statements stage immutable versions locally. Subtransaction rollback
 * pops its versions. One REST commit publishes the entire surviving chain. */
typedef struct RestVersion
{
	struct RestVersion *prev;
	SubTransactionId subid;
	Oid			relid;
	const vpq_catalog *catalog;
	const vpq_grant *grant;
	char	   *table;
	char	   *base;
	char	   *staged;
} RestVersion;

static RestVersion *rest_head;
static bool preserve_rest;

static RestVersion *
latest_rest(const char *identifier)
{
	for (RestVersion *v = rest_head; v; v = v->prev)
		if (strcmp(v->table, identifier) == 0)
			return v;
	return NULL;
}

const char *
vpq_rest_staged(const char *identifier)
{
	RestVersion *v = latest_rest(identifier);

	return v ? v->staged : "";
}

static void
stage_rest(WriteBuffer *b, const char *path)
{
	MemoryContext old;
	RestVersion *v;
	RestVersion *last = latest_rest(b->rest);
	const vpq_catalog *catalog = vpq_check_rest_pin(b->rest);

	if (rest_head && rest_head->catalog != catalog)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Iceberg transaction requires a single REST catalog and identity")));
	if (!catalog->can_commit || (rest_head && !last && !catalog->can_batch))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Iceberg catalog does not support the requested commit")));
	if (last && (last->relid != b->relid || strcmp(last->staged, b->base) != 0))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("conflicting writable bindings for the same Iceberg table")));
	old = MemoryContextSwitchTo(TopTransactionContext);
	v = palloc0(sizeof(RestVersion));
	v->prev = rest_head;
	v->subid = GetCurrentSubTransactionId();
	v->relid = b->relid;
	v->catalog = catalog;
	v->grant = b->grant;
	v->table = pstrdup(b->rest);
	v->base = last ? last->base : pstrdup(b->base);
	v->staged = pstrdup(path);
	rest_head = v;
	MemoryContextSwitchTo(old);
}

void
vpq_rest_publish(XactEvent event)
{
	RestVersion *v = rest_head;
	vpq_rest_change *changes;
	List	   *seen = NIL;
	int			n = 0;
	bool		conflict = false;
	int			rc;

	vpq_lakefs_publish(event, v != NULL);
	if (!v)
		return;
	if (event == XACT_EVENT_PRE_PREPARE)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("cannot prepare an Iceberg REST commit")));
	/* Only the REST catalog can atomically publish a REST transaction.
	 * REST writes need no PostgreSQL XID. A real XID could also mean a
	 * local effect from a trigger, COPY, DDL or an extension that would
	 * still have to commit after the POST. Fail before sending it. */
	if (TransactionIdIsValid(GetTopTransactionIdIfAny()))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("cannot combine an Iceberg REST commit with a PostgreSQL transaction ID"),
						errhint("Keep PostgreSQL writes and explicit transaction ID allocation in a separate transaction.")));
	for (RestVersion *p = v; p; p = p->prev)
		n++;
	changes = palloc_array(vpq_rest_change, n);
	n = 0;
	for (RestVersion *p = v; p; p = p->prev)
	{
		if (list_member_oid(seen, p->relid))
			continue;
		seen = lappend_oid(seen, p->relid);
		changes[n++] = (vpq_rest_change) {p->table, p->base, p->staged, p->grant, -1};
	}
	vpq_begin_request(v->catalog);
	rc = vpq_iceberg_publish(v->catalog, changes, n, &preserve_rest, &conflict);
	for (int i = 0; i < n; i++)
		vpq_log_request("publish", changes[i].table, v->catalog->trace, changes[i].snapshot_id, rc == VPQ_OK);
	if (conflict)
		ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						errmsg("Iceberg REST commit conflict, retry the transaction")));
	if (rc != VPQ_OK && preserve_rest)
		ereport(ERROR, (errcode(ERRCODE_T_R_STATEMENT_COMPLETION_UNKNOWN),
						errmsg("Iceberg REST commit outcome is unknown"),
						errhint("Check the catalog before retrying. Staged files were preserved.")));
	if (rc != VPQ_OK)
		vpq_engine_error(rc, "committing Iceberg REST changes");
}

static List *buffers = NIL;		/* in TopTransactionContext */
static List *pending = NIL;		/* in TopTransactionContext */
static List *new_storages = NIL;	/* VpqStorage *, made by the running transaction */
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;

static void buffer_flush(WriteBuffer *b);

static int
kind_width(const VpqColumn *c)
{
	switch (c->kind)
	{
		case VPQ_K_BOOL:
			return -1;
		case VPQ_K_CHAR:
			return 1;
		case VPQ_K_INT2:
			return 2;
		case VPQ_K_INT4:
		case VPQ_K_FLOAT4:
		case VPQ_K_OID:
		case VPQ_K_DATE:
			return 4;
		case VPQ_K_INT8:
		case VPQ_K_FLOAT8:
		case VPQ_K_TIME:
		case VPQ_K_TIMESTAMP:
		case VPQ_K_TIMESTAMPTZ:
			return 8;
		case VPQ_K_NUMERIC:
		case VPQ_K_UUID:
			return 16;
		case VPQ_K_FIXED:
			return c->typlen;
		default:
			return 0;
	}
}

static WriteBuffer *
find_buffer(Oid relid)
{
	ListCell   *lc;

	foreach(lc, buffers)
	{
		WriteBuffer *b = lfirst(lc);

		if (b->relid == relid)
			return b;
	}
	return NULL;
}

static const char *
iceberg_type(VpqColumn *col)
{
	switch (col->kind)
	{
		case VPQ_K_INT2:
		case VPQ_K_INT4: return "int";
		case VPQ_K_INT8: return "long";
		case VPQ_K_FLOAT4: return "float";
		case VPQ_K_FLOAT8: return "double";
		case VPQ_K_TEXT: return "string";
		case VPQ_K_BOOL: return "boolean";
		case VPQ_K_DATE: return "date";
		case VPQ_K_TIME: return "time";
		case VPQ_K_TIMESTAMP: return "timestamp";
		case VPQ_K_TIMESTAMPTZ: return "timestamptz";
		case VPQ_K_UUID: return "uuid";
		case VPQ_K_BYTEA: return "binary";
		case VPQ_K_VARLENA:
			if (col->hstore)
				return "map<string,string>";
			if (col->elemtype == INT4OID)
				return "list<int>";
			if (col->elemtype == INT8OID)
				return "list<long>";
			return NULL;
		case VPQ_K_NUMERIC: return psprintf("decimal(%d, %d)", col->precision, col->scale);
		default: return NULL;
	}
}

static void
iceberg_begin(WriteBuffer *b, VpqTable *t, Relation rel)
{
	VpqListing *l;
	const char *root;

	if (!has_privs_of_role(GetUserId(), ROLE_PG_WRITE_SERVER_FILES) ||
		!has_privs_of_role(GetUserId(), ROLE_PG_READ_SERVER_FILES))
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("Iceberg writes require pg_read_server_files and pg_write_server_files")));
	/* Never wait in a lock upgrade behind a concurrent writer with the
	 * same snapshot. Readers and writers can retry the whole transaction. */
	/* A materialized destination publishes immutable generations. An
	 * existing reader keeps its pinned descriptor through transaction end. */
	if (rel && !t->opts.iceberg_table &&
		!ConditionalLockRelation(rel, rel->rd_rel->relkind == RELKIND_MATVIEW ?
								 ExclusiveLock : AccessExclusiveLock))
		ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						errmsg("Iceberg table is in use, retry the write")));
	l = vpq_iceberg_listing(t);
	b->iceberg = t->iceberg;
	b->inventory = rel && rel->rd_rel->relkind == RELKIND_MATVIEW;
	b->grant = l->grant;
	if (t->opts.iceberg_table)
		b->rest = pstrdup(t->opts.location);
	b->base = pstrdup(l->metadata);
	root = vpq_iceberg_root(b->iceberg);
	if (!root || !t->utf8 || !t->natts)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Iceberg writes require writable metadata, every required field and UTF8")));
	b->dir = psprintf("%sdata", root);
	b->first_rowid = b->next_rowid = l->rows;
	b->end_rowid = VPQ_MAX_ROWID;
	vpq_listing_release(l);
}

static void
init_columns(WriteBuffer *b, VpqTable *t)
{
	int n = 0;

	b->s3 = vpq_is_s3(b->dir);
	b->utf8 = t->utf8;
	b->codec = pstrdup(t->opts.codec ? t->opts.codec : vpq_default_codec);
	b->level = t->opts.compression_level;
	b->row_group_rows = t->opts.row_group_rows > 0 ? t->opts.row_group_rows : vpq_default_row_group_rows;
	b->page_bytes = t->opts.page_bytes > 0 ? t->opts.page_bytes : VPQ_PAGE_BYTES;
	b->chunk = 1024;
	b->cols = palloc0(sizeof(ColBuf) * Max(t->natts, 1));
	for (int i = 0; i < t->natts; i++)
	{
		ColBuf	   *c;

		if (t->cols[i].kind == VPQ_K_DROPPED)
			continue;
		c = &b->cols[n++];
		c->col = t->cols[i];
		c->col.name = pstrdup(t->cols[i].name);
		if (b->iceberg)
		{
			const char *type = iceberg_type(&c->col);
			const char *expected = vpq_iceberg_type(b->iceberg, c->col.iceberg_id, &c->col.notnull);

			if ((c->col.kind == VPQ_K_INT2 || c->col.kind == VPQ_K_INT4 || c->col.kind == VPQ_K_INT8) &&
				(strcmp(expected, "int") == 0 || strcmp(expected, "long") == 0))
				c->iceberg_width = strcmp(expected, "int") == 0 ? 4 : 8;
			else if (!type || (strcmp(type, expected) != 0 &&
						  !(c->col.kind == VPQ_K_NUMERIC &&
							strcmp(expected, psprintf("decimal(%d,%d)", c->col.precision, c->col.scale)) == 0)))
				ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
								errmsg("column \"%s\" cannot be written as Iceberg %s", c->col.name, expected)));
		}
		c->width = kind_width(&c->col);
	}
	b->ncols = n;
}

static WriteBuffer *
make_buffer(Relation rel, CommandId cid)
{
	VpqTable   *t = vpq_table(rel);
	MemoryContext cxt;
	MemoryContext old;
	WriteBuffer *b;

	if (t->external && !t->opts.iceberg_writable && !t->opts.lakefs_writable)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("a vexec_parquet table that reads files is read-only: \"%s\"",
						RelationGetRelationName(rel)),
				 errhint("Make a table of its own files, without location, to write into.")));
	cxt = AllocSetContextCreate(TopTransactionContext, "vexec_parquet write buffer", ALLOCSET_DEFAULT_SIZES);
	old = MemoryContextSwitchTo(cxt);
	b = palloc0(sizeof(WriteBuffer));
	b->cxt = cxt;
	b->relid = RelationGetRelid(rel);
	b->storage = t->storage;
	if (t->opts.iceberg_writable)
		iceberg_begin(b, t, rel);
	else if (t->opts.lakefs_writable)
	{
		VpqListing *listing;

		if (!has_privs_of_role(GetUserId(), ROLE_PG_WRITE_SERVER_FILES) ||
			!has_privs_of_role(GetUserId(), ROLE_PG_READ_SERVER_FILES))
			ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							errmsg("lakeFS writes require pg_read_server_files and pg_write_server_files")));
		listing = vpq_listing(rel, t, GetActiveSnapshot());
		b->first_rowid = b->next_rowid = listing->rows;
		b->end_rowid = VPQ_MAX_ROWID;
		vpq_listing_release(listing);
		b->lakefs = palloc0(sizeof(VpqOptions));
		b->lakefs->location = pstrdup(t->opts.location);
		b->lakefs->lakefs_ref = pstrdup(t->opts.lakefs_ref);
		b->dir_made = true;
	}
	else
		b->dir = pstrdup(t->dir);
	b->subid = GetCurrentSubTransactionId();
	b->cid = cid;
	init_columns(b, t);
	MemoryContextSwitchTo(old);

	old = MemoryContextSwitchTo(TopTransactionContext);
	buffers = lappend(buffers, b);
	MemoryContextSwitchTo(old);
	return b;
}

static void
drop_buffer(WriteBuffer *b)
{
	buffers = list_delete_ptr(buffers, b);
	MemoryContextDelete(b->cxt);
}

/* Room for rows more rows in every column */
static void
grow(WriteBuffer *b, int64 rows)
{
	int64		need = b->nrows + rows;
	int64		cap;

	if (need <= b->cap)
		return;
	cap = Max(b->cap * 2, Max(need, 1024));
	for (int i = 0; i < b->ncols; i++)
	{
		ColBuf	   *c = &b->cols[i];
		Size		vbytes = (cap + 7) / 8 + 8;
		Size		oldv = c->validity ? (b->cap + 7) / 8 + 8 : 0;
		Size		values;

		c->validity = c->validity ? repalloc_huge(c->validity, vbytes) :
			MemoryContextAllocHuge(b->cxt, vbytes);
		memset(c->validity + oldv, 0, vbytes - oldv);
		if (c->width > 0)
			values = (Size) cap * c->width;
		else if (c->width < 0)
			values = (cap + 7) / 8 + 8;
		else
			values = (Size) (cap + 1) * sizeof(int32);
		values = Max(values, c->values_cap);
		if (c->values == NULL)
		{
			c->values = MemoryContextAllocHuge(b->cxt, values);
			memset(c->values, 0, values);
		}
		else
		{
			Size		oldsize = c->values_cap;

			c->values = repalloc_huge(c->values, values);
			memset(c->values + oldsize, 0, values - oldsize);
		}
		c->values_cap = values;
	}
	b->cap = cap;
}

static void
data_append(WriteBuffer *b, ColBuf *c, const char *bytes, Size len)
{
	if (c->data_len + len > c->data_cap)
	{
		Size		cap = Max(c->data_cap * 2, Max(c->data_len + len, 4096));

		c->data = c->data ? repalloc_huge(c->data, cap) : MemoryContextAllocHuge(b->cxt, cap);
		c->data_cap = cap;
	}
	if (len > 0)
		memcpy(c->data + c->data_len, bytes, len);
	c->data_len += len;
	b->bytes += len;
}

static inline void
set_valid(ColBuf *c, int64 row)
{
	c->validity[row >> 3] |= (uint8) (1 << (row & 7));
}

/* A row's offsets in a variable-length column: the value's end */
static inline void
end_value(ColBuf *c, int64 row)
{
	((int32 *) c->values)[row + 1] = (int32) c->data_len;
}

static void
check_data_size(ColBuf *c)
{
	if (c->data_len > (Size) PG_INT32_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("the buffered values of column \"%s\" pass 2 GB", c->col.name)));
}

/*
 * A numeric(p,s) column whose file must keep a NaN or an infinity, which a
 * Parquet decimal cannot: its file keeps every value's image instead, the
 * decimals buffered so far made numerics again
 */
static void
column_to_image(WriteBuffer *b, ColBuf *c, int64 rows)
{
	int128	   *decimals = (int128 *) c->values;
	Size		cap = (Size) (b->cap + 1) * sizeof(int32);
	int32	   *off = MemoryContextAllocHuge(b->cxt, Max(cap, (Size) (rows + 1) * sizeof(int32)));

	off[0] = 0;
	c->values = (char *) off;
	c->values_cap = Max(cap, (Size) (rows + 1) * sizeof(int32));
	c->width = 0;
	c->image = true;
	c->data_len = 0;
	for (int64 r = 0; r < rows; r++)
	{
		if (c->validity[r >> 3] & (1 << (r & 7)))
		{
			struct varlena *v = (struct varlena *) DatumGetPointer(vpq_int128_to_numeric(decimals[r], c->col.scale));

			data_append(b, c, VARDATA_ANY(v), VARSIZE_ANY_EXHDR(v));
			pfree(v);
		}
		off[r + 1] = (int32) c->data_len;
	}
	pfree(decimals);
	memset(&c->col.ftype, 0, sizeof(c->col.ftype));
	c->col.ftype.id = VPQ_T_BINARY;
}

/* A file's image column made the column's decimal again, for the next file */
static void
column_from_image(WriteBuffer *b, ColBuf *c)
{
	Size		values = (Size) Max(b->cap, 1) * 16;

	pfree(c->values);
	c->values = MemoryContextAllocHuge(b->cxt, values);
	memset(c->values, 0, values);
	c->values_cap = values;
	c->width = 16;
	c->image = false;
	memset(&c->col.ftype, 0, sizeof(c->col.ftype));
	c->col.ftype.id = VPQ_T_DECIMAL128;
	c->col.ftype.precision = c->col.precision;
	c->col.ftype.scale = c->col.scale;
	c->col.ftype.byte_width = 16;
}

/* A Datum of a column's base type into the buffer at row */
static void
put_datum(WriteBuffer *b, ColBuf *c, int64 row, Datum d)
{
	VpqColumn  *col = &c->col;
	char	   *at;
	int128		dec = 0;

	/* a numeric(p,s) value no decimal holds: the file's column its images */
	if (col->kind == VPQ_K_NUMERIC && !c->image && !vpq_numeric_to_int128(d, col->scale, &dec))
		column_to_image(b, c, row);
	at = c->width > 0 ? c->values + (Size) row * c->width : NULL;
	set_valid(c, row);
	switch (c->image ? VPQ_K_NUMERIC_ANY : col->kind)
	{
		case VPQ_K_BOOL:
			if (DatumGetBool(d))
				((uint8 *) c->values)[row >> 3] |= (uint8) (1 << (row & 7));
			break;
		case VPQ_K_CHAR:
			*(int8 *) at = (int8) DatumGetChar(d);
			break;
		case VPQ_K_INT2:
			*(int16 *) at = DatumGetInt16(d);
			break;
		case VPQ_K_INT4:
			*(int32 *) at = DatumGetInt32(d);
			break;
		case VPQ_K_OID:
			*(uint32 *) at = DatumGetObjectId(d);
			break;
		case VPQ_K_FLOAT4:
			*(float4 *) at = DatumGetFloat4(d);
			break;
		case VPQ_K_INT8:
			*(int64 *) at = DatumGetInt64(d);
			break;
		case VPQ_K_FLOAT8:
			*(float8 *) at = DatumGetFloat8(d);
			break;
		case VPQ_K_TIME:
			*(int64 *) at = DatumGetInt64(d);
			break;
		case VPQ_K_DATE:
			{
				DateADT		v = DatumGetDateADT(d);

				*(int32 *) at = DATE_NOT_FINITE(v) ? v : v + VPQ_EPOCH_DAYS;
			}
			break;
		case VPQ_K_TIMESTAMP:
		case VPQ_K_TIMESTAMPTZ:
			{
				Timestamp	v = DatumGetTimestamp(d);

				if (!TIMESTAMP_NOT_FINITE(v))
				{
					if (v > PG_INT64_MAX - VPQ_EPOCH_USECS)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("timestamp out of range for a Parquet file of column \"%s\"",
										col->name)));
					v += VPQ_EPOCH_USECS;
				}
				*(int64 *) at = v;
			}
			break;
		case VPQ_K_NUMERIC:
			memcpy(at, &dec, sizeof(int128));
			break;
		case VPQ_K_UUID:
			memcpy(at, DatumGetPointer(d), 16);
			break;
		case VPQ_K_FIXED:
			if (col->typbyval)
			{
				Datum		tmp = d;

				store_att_byval(at, tmp, col->typlen);
			}
			else
				memcpy(at, DatumGetPointer(d), col->typlen);
			break;
		default:
			{
				/* a varlena's bytes, detoasted, without its header */
				struct varlena *v = pg_detoast_datum_packed((struct varlena *) DatumGetPointer(d));

				/*
				 * text checked in the database's encoding, as the sink checks
				 * a batch's: a Parquet string is UTF-8, and a scan vouches for
				 * its files' text whole (VEXEC_COL_TEXT_WHOLE)
				 */
				if (col->kind == VPQ_K_TEXT || col->kind == VPQ_K_BPCHAR || col->kind == VPQ_K_JSON)
					(void) pg_verifymbstr(VARDATA_ANY(v), VARSIZE_ANY_EXHDR(v), false);
				data_append(b, c, VARDATA_ANY(v), VARSIZE_ANY_EXHDR(v));
				check_data_size(c);
				end_value(c, row);
				if ((Pointer) v != DatumGetPointer(d))
					pfree(v);
			}
			return;
	}
}

static void
put_null(ColBuf *c, int64 row)
{
	c->nulls++;
	if (c->width == 0)
		end_value(c, row);
}

/*
 * The next row id the buffer gives, a range taken first where it has none
 * left: a range that does not follow the buffered rows' makes their file
 * first
 */
static uint64
take_rowids(WriteBuffer *b, int64 want)
{
	if ((b->iceberg || b->lakefs) && (uint64) want > b->end_rowid - b->next_rowid)
		ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("snapshot exceeds vexec_parquet table size limit")));
	if (b->next_rowid == b->end_rowid)
	{
		uint64		first;
		uint64		first_file;
		uint64		n = Max(b->chunk, (uint64) want);

		vpq_counters_take(&b->storage, n, 0, &first, &first_file);
		if (b->nrows > 0 && first != b->next_rowid)
			buffer_flush(b);
		if (b->nrows == 0)
			b->first_rowid = first;
		b->next_rowid = first;
		b->end_rowid = first + n;
		b->chunk = Min(b->chunk * 4, (uint64) vpq_buffer_rows);
	}
	return b->next_rowid;
}

/* The buffer of a relation for rows of the command, the other rows made a file first */
static WriteBuffer *
buffer_for(Relation rel, CommandId cid)
{
	WriteBuffer *b = find_buffer(RelationGetRelid(rel));
	SubTransactionId subid = GetCurrentSubTransactionId();

	if (b && b->finished)
	{
		drop_buffer(b);
		b = NULL;
	}
	if (b && b->iceberg && (b->cid != cid || b->subid != subid))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("nested writes to the same Iceberg table are unsupported")));
	/* another storage's rows -- before a TRUNCATE or a rewrite -- went with it */
	if (b != NULL && (b->storage.relnumber != rel->rd_locator.relNumber ||
					  b->storage.spc != rel->rd_locator.spcOid))
	{
		drop_buffer(b);
		b = NULL;
	}
	if (b != NULL && (b->subid != subid || b->cid != cid))
	{
		buffer_flush(b);
		b->subid = subid;
		b->cid = cid;
	}
	if (b != NULL)
	{
		/* the relation's live attributes now: rows of other columns make their file first */
		int			live = 0;
		TupleDesc	desc = RelationGetDescr(rel);

		for (int i = 0; i < desc->natts; i++)
			if (!TupleDescAttr(desc, i)->attisdropped)
				live++;
		if (live != b->ncols)
		{
			buffer_flush(b);
			drop_buffer(b);
			b = NULL;
		}
	}
	if (b == NULL)
		b = make_buffer(rel, cid);
	return b;
}

static void
after_rows(WriteBuffer *b)
{
	if (b->nrows >= vpq_buffer_rows || b->bytes >= (Size) vpq_buffer_mb * 1024 * 1024)
		buffer_flush(b);
}

void
vpq_begin_overwrite(Relation rel, bool expire)
{
	WriteBuffer *b = buffer_for(rel, GetCurrentCommandId(true));

	if (!b->iceberg || b->files || b->nrows || b->deleted || b->overwrite ||
		vpq_iceberg_projected(b->iceberg))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Iceberg overwrite requires a complete, idle destination")));
	b->overwrite = true;
	b->expire = expire;
}

/* Hand off only files allocated by this writer. Never derive a delete
 * list from an external manifest, a directory scan or an S3 listing. */
List *
vpq_take_written_files(Oid relid)
{
	WriteBuffer *b = find_buffer(relid);
	List	   *result = NIL;

	if (b && b->finished)
	{
		foreach_ptr(char, path, b->written)
			result = lappend(result, pstrdup(path));
		b->written = NIL;
	}
	return result;
}

/* A command may see a target tuple repeatedly through UPDATE ... FROM.
 * Suppress duplicates before buffering its replacement. */
TM_Result
vpq_iceberg_delete(Relation rel, ItemPointer tid, CommandId cid, TM_FailureData *tmfd, bool update)
{
	WriteBuffer *b = buffer_for(rel, cid);
	uint64		rowid;
	bool		found;

	if (!vpq_tid_rowid(tid, &rowid) || !b->iceberg)
		elog(ERROR, "invalid Iceberg delete target");
	if (update && vpq_iceberg_projected(b->iceberg))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Iceberg UPDATE requires every field to preserve unmodified values")));
	if (!b->deleted)
	{
		HASHCTL		ctl = {0};

		ctl.hcxt = b->cxt;
		ctl.keysize = ctl.entrysize = sizeof(uint64);
		b->deleted = hash_create("Iceberg delete positions", 128, &ctl,
								 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}
	hash_search(b->deleted, &rowid, HASH_ENTER, &found);
	if (!found)
		return TM_Ok;
	tmfd->ctid = *tid;
	tmfd->xmax = b->rest ? InvalidTransactionId : GetCurrentTransactionId();
	tmfd->cmax = cid;
	return TM_SelfModified;
}

uint64
vpq_buffer_next_rowid(Relation rel, CommandId cid)
{
	WriteBuffer *b = buffer_for(rel, cid);

	return take_rowids(b, 1);
}

/*
 * A row into the write buffer, its TID set in the slot; counted as an
 * insert unless it is another row's new version (an update's, a rewrite's)
 */
void
vpq_buffer_insert(Relation rel, TupleTableSlot *slot, CommandId cid, bool counted)
{
	WriteBuffer *b = buffer_for(rel, cid);
	uint64		rowid;
	int64		row;
	TupleDesc	desc = RelationGetDescr(rel);
	MemoryContext old;

	rowid = take_rowids(b, 1);
	slot_getallattrs(slot);
	grow(b, 1);
	row = b->nrows;
	old = MemoryContextSwitchTo(b->cxt);
	for (int i = 0, k = 0; i < desc->natts; i++)
	{
		ColBuf	   *c;

		if (TupleDescAttr(desc, i)->attisdropped)
			continue;
		c = &b->cols[k++];
		if (slot->tts_isnull[i])
			put_null(c, row);
		else
			put_datum(b, c, row, slot->tts_values[i]);
	}
	MemoryContextSwitchTo(old);
	b->nrows++;
	b->next_rowid++;
	b->bytes += 16;
	vpq_set_tid(&slot->tts_tid, rowid);
	slot->tts_tableOid = RelationGetRelid(rel);
	/* RETURNING's xmin: the inserting (sub)transaction's, as heap's tuple has it */
	vpq_slot_set_xmin(slot, b->rest || b->lakefs ? InvalidTransactionId : GetCurrentTransactionId());
	vpq_slot_set_xmax(slot, InvalidTransactionId);
	if (counted)
		pgstat_count_heap_insert(rel, 1);
	after_rows(b);
}

/*
 * The columns' statistics of each row group of the buffered rows, as the
 * catalog keeps them (stats.c): the least and greatest by the type's own
 * order -- a string's and binary's bytewise -- and NULLs counted
 */
static void
column_stats(ColBuf *c, int64 from, int64 to, VpqRawStat *s)
{
	VpqColumn  *col = &c->col;
	int64		n = 0;

	memset(s, 0, sizeof(*s));
	s->klass = c->image ? VPQ_STATS_NONE : vpq_stats_class(col->kind);
	for (int64 r = from; r < to; r++)
		if (!(c->validity[r >> 3] & (1 << (r & 7))))
			s->nulls++;
	if (s->klass == VPQ_STATS_NONE)
		return;
	for (int64 r = from; r < to; r++)
	{
		const char *at;

		if (!(c->validity[r >> 3] & (1 << (r & 7))))
			continue;
		at = c->width > 0 ? c->values + (Size) r * c->width : NULL;
		switch (s->klass)
		{
			case VPQ_STATS_INT:
				{
					int64		v;

					switch (col->kind)
					{
						case VPQ_K_BOOL:
							v = (((uint8 *) c->values)[r >> 3] >> (r & 7)) & 1;
							break;
						case VPQ_K_CHAR:
							v = *(const int8 *) at;
							break;
						case VPQ_K_INT2:
							v = *(const int16 *) at;
							break;
						case VPQ_K_INT4:
							v = *(const int32 *) at;
							break;
						case VPQ_K_OID:
							v = *(const uint32 *) at;
							break;
						case VPQ_K_DATE:
							{
								int32		d = *(const int32 *) at;

								v = DATE_NOT_FINITE(d) ? d : d - VPQ_EPOCH_DAYS;
							}
							break;
						case VPQ_K_TIMESTAMP:
						case VPQ_K_TIMESTAMPTZ:
							{
								int64		t = *(const int64 *) at;

								v = TIMESTAMP_NOT_FINITE(t) ? t : t - VPQ_EPOCH_USECS;
							}
							break;
						default:
							v = *(const int64 *) at;
							break;
					}
					if (n == 0 || v < s->imin)
						s->imin = v;
					if (n == 0 || v > s->imax)
						s->imax = v;
				}
				break;
			case VPQ_STATS_FLOAT:
				{
					double		v = col->kind == VPQ_K_FLOAT4 ? (double) *(const float4 *) at : *(const float8 *) at;

					if (isnan(v))
					{
						s->may_nan = true;
						continue;
					}
					if (n == 0 || v < s->dmin)
						s->dmin = v;
					if (n == 0 || v > s->dmax)
						s->dmax = v;
				}
				break;
			case VPQ_STATS_DECIMAL:
				{
					int128		v;

					memcpy(&v, at, sizeof(int128));
					if (n == 0 || v < s->nmin)
						s->nmin = v;
					if (n == 0 || v > s->nmax)
						s->nmax = v;
				}
				break;
			case VPQ_STATS_BYTES:
				{
					const char *p;
					int			len;

					if (c->width > 0)
					{
						p = at;
						len = c->width;
					}
					else
					{
						int32		o0 = ((int32 *) c->values)[r];
						int32		o1 = ((int32 *) c->values)[r + 1];

						p = c->data + o0;
						len = o1 - o0;
					}
					if (n == 0 || vpq_bytes_cmp(p, len, s->bmin, s->bminlen) < 0)
					{
						s->bmin = p;
						s->bminlen = len;
					}
					if (n == 0 || vpq_bytes_cmp(p, len, s->bmax, s->bmaxlen) > 0)
					{
						s->bmax = p;
						s->bmaxlen = len;
					}
				}
				break;
			case VPQ_STATS_NONE:
				break;
		}
		n++;
	}
	s->has_minmax = n > 0;
}

static char *
iceberg_path(WriteBuffer *b, const char *dir, const char *suffix)
{
	uint64		nonce[2];
	char	   *path;

	if (!pg_strong_random(nonce, sizeof(nonce)))
		elog(ERROR, "could not generate Iceberg file name");
	path = psprintf("%s/%016llx%016llx%s", dir, (unsigned long long) nonce[0],
					(unsigned long long) nonce[1], suffix);
	vpq_pending_delete(path, false, false);
	if (b && b->inventory)
	{
		MemoryContext old = MemoryContextSwitchTo(b->cxt);

		b->written = lappend(b->written, pstrdup(path));
		MemoryContextSwitchTo(old);
	}
	if (b && b->rest)
	{
		((PendingDelete *) llast(pending))->grant = b->grant;
		/* Staged JSON is private. The catalog generates its own metadata
		 * and references our immutable data, delete and manifest files. */
		if (strcmp(suffix, ".metadata.json") == 0 || strcmp(suffix, ".gz.metadata.json") == 0)
		{
			vpq_pending_delete(path, false, true);
			((PendingDelete *) llast(pending))->grant = b->grant;
		}
		else
			((PendingDelete *) llast(pending))->rest = true;
	}
	return path;
}

static char *
create_iceberg(VpqTable *t, const char *location, const char *partition)
{
	vpq_schema_field *fields = palloc_array(vpq_schema_field, t->natts);
	char	   *root = pstrdup(location);
	size_t		len = strlen(root);
	char	   *path;
	char	   *uuid;

	if (!t->utf8 || !t->natts)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Iceberg creation requires columns and UTF8")));
	for (int i = 0; i < t->natts; i++)
	{
		VpqColumn  *c = &t->cols[i];
		const char *type = iceberg_type(c);

		if (!type)
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("column \"%s\" has no Iceberg write type", c->name)));
		fields[i] = (vpq_schema_field) {c->name, type, c->notnull};
	}
	while (len && root[len - 1] == '/')
		root[--len] = '\0';
	vpq_engine_ready();
	path = iceberg_path(NULL, psprintf("%s/metadata", root), ".metadata.json");
	uuid = DatumGetCString(DirectFunctionCall1(uuid_out, DirectFunctionCall1(gen_random_uuid, 0)));
	VPQ_CHECK(vpq_iceberg_init(root, path, uuid, (GetCurrentTimestamp() + VPQ_EPOCH_USECS) / 1000,
							   fields, t->natts, partition, vpq_sync), "creating Iceberg table");
	return path;
}

char *
vpq_create_iceberg(Relation rel, const char *location, const char *partition)
{
	return create_iceberg(vpq_table_for_desc(rel, RelationGetDescr(rel)), location, partition);
}

static inline int64
iceberg_integer(ColBuf *c, int64 row)
{
	if (c->width == 2)
		return ((int16 *) c->values)[row];
	if (c->width == 4)
		return ((int32 *) c->values)[row];
	return ((int64 *) c->values)[row];
}

/* Convert only when necessary, leaving the SQL buffers intact for statistics. */
static void
iceberg_convert_integers(ColBuf *c, int64 rows, vpq_column_spec *spec, vpq_column_data *data)
{
	int			width = c->iceberg_width;
	uint8	   *values;

	if (!width || width == c->width)
		return;
	values = palloc0_array(uint8, rows * width);
	for (int64 r = 0; r < rows; r++)
	{
		int64		v;

		if (c->nulls && !(c->validity[r >> 3] & (1 << (r & 7))))
			continue;
		v = iceberg_integer(c, r);
		if (width == 8)
			((int64 *) values)[r] = v;
		else
		{
			if (v < PG_INT32_MIN || v > PG_INT32_MAX)
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
								errmsg("value out of range for Iceberg int column \"%s\"", c->col.name)));
			((int32 *) values)[r] = (int32) v;
		}
	}
	spec->type.id = width == 4 ? VPQ_T_INT32 : VPQ_T_INT64;
	data->values = values;
	data->values_size = rows * width;
}

static void
iceberg_add_file(WriteBuffer *b, char *path, int64 written, VpqRawStat *raw, int nrg,
				 const vpq_partition *part)
{
	MemoryContext old = MemoryContextSwitchTo(b->cxt);
	vpq_data_file *file = palloc0(sizeof(vpq_data_file));
	vpq_bound  *bounds = palloc_array(vpq_bound, b->ncols);

	file->path = pstrdup(path);
	file->size = written;
	file->rows = part ? part->count : b->nrows;
	if (part)
	{
		char	   *tuple = palloc(part->size);

		memcpy(tuple, part->tuple, part->size);
		file->partition = tuple;
		file->partition_size = part->size;
	}
	file->bounds = bounds;
	for (int i = 0; i < b->ncols; i++)
	{
		VpqColumn  *col = &b->cols[i].col;
		int64		lo = PG_INT64_MAX;
		int64		hi = PG_INT64_MIN;
		int			offset = col->kind == VPQ_K_DATE ? VPQ_EPOCH_DAYS : 0;

		int			width = col->kind == VPQ_K_DATE ? 4 : b->cols[i].iceberg_width;

		if (!width)
			continue;
		if (part && part->count != b->nrows)
		{
			ColBuf	   *c = &b->cols[i];

			for (int64 j = 0; j < part->count; j++)
			{
				int64		r = part->indices[j];
				int64		v;

				if (c->nulls && !(c->validity[r >> 3] & (1 << (r & 7))))
					continue;
				v = iceberg_integer(c, r);
				lo = Min(lo, v);
				hi = Max(hi, v);
			}
			offset = 0; /* Arrow dates already use the Unix epoch */
		}
		else
		{
			for (int g = 0; g < nrg; g++)
			{
				VpqRawStat *s = &raw[g * b->ncols + i];

				if (s->has_minmax)
				{
					lo = Min(lo, s->imin);
					hi = Max(hi, s->imax);
				}
			}
		}
		if (lo <= hi)
			bounds[file->nbounds++] = (vpq_bound) {col->iceberg_id, width, lo + offset, hi + offset};
	}
	b->files = lappend(b->files, file);
	MemoryContextSwitchTo(old);
}

static void
iceberg_finish(WriteBuffer *b)
{
	vpq_change	change = {0};
	ListCell   *lc;
	int			n = 0;
	char	   *dir;

	if (!b->iceberg || b->finished || (!b->files && !b->deleted && !b->overwrite))
		return;
	dir = psprintf("%smetadata", vpq_iceberg_root(b->iceberg));
	if (!pg_strong_random(&change.id, sizeof(change.id)))
		elog(ERROR, "could not generate Iceberg snapshot ID");
	change.id &= PG_INT64_MAX;
	change.timestamp_ms = (GetCurrentTimestamp() + VPQ_EPOCH_USECS) / 1000;
	change.metadata = iceberg_path(b, dir, vpq_iceberg_gzip(b->iceberg) ? ".gz.metadata.json" : ".metadata.json");
	change.list = iceberg_path(b, dir, "-list.avro");
	if (b->files)
	{
		change.manifest = iceberg_path(b, dir, "-m0.avro");
		change.nfiles = list_length(b->files);
		change.files = palloc_array(vpq_data_file, change.nfiles);
		foreach(lc, b->files)
			change.files[n++] = *(vpq_data_file *) lfirst(lc);
	}
	if (b->deleted)
	{
		HASH_SEQ_STATUS seq;
		uint64	   *rowid;
		int			count;

		if (!b->dir_made && !b->s3)
			VPQ_CHECK(vpq_make_dir(b->dir), "making Iceberg data directory");
		change.delete_manifest = iceberg_path(b, dir, "-deletes.avro");
		change.rowids = palloc_array(uint64_t, hash_get_num_entries(b->deleted));
		hash_seq_init(&seq, b->deleted);
		while ((rowid = hash_seq_search(&seq)))
			change.rowids[change.ndeletes++] = *rowid;
		VPQ_CHECK(vpq_iceberg_split_deletes(b->iceberg, &change, &count), "grouping Iceberg deletes");
		change.delete_files = palloc_array(const char *, count);
		for (int i = 0; i < count; i++)
			change.delete_files[i] = iceberg_path(b, b->dir, "-pos.parquet");
	}
	change.overwrite = b->overwrite;
	change.expire = b->expire;
	change.sync = vpq_sync;
	VPQ_CHECK(vpq_iceberg_commit(b->iceberg, &change), "writing Iceberg snapshot");
	if (b->copy)
		b->base = pstrdup(change.metadata);
	else if (b->rest)
		stage_rest(b, change.metadata);
	else
		vpq_publish_metadata(b->relid, b->base, change.metadata);
	b->finished = true;
}

/* An export never puts a PostgreSQL memory image into an external file.
 * Use type output for types without a portable mapping. */
static void
export_columns(WriteBuffer *b, VpqTable *t)
{
	b->output = palloc0_array(FmgrInfo, t->natts);
	b->bloom = palloc0_array(bool, t->natts);
	for (int i = 0; i < t->natts; i++)
	{
		VpqColumn *col = &t->cols[i];
		bool as_text = t->opts.iceberg ? iceberg_type(col) == NULL :
			col->kind == VPQ_K_FIXED || col->kind == VPQ_K_NUMERIC_ANY || col->kind == VPQ_K_VARLENA;

		if (as_text)
		{
			Oid typoutput;
			bool varlena;

			getTypeOutputInfo(col->typid, &typoutput, &varlena);
			fmgr_info(typoutput, &b->output[i]);
			col->basetype = TEXTOID;
			col->elemtype = InvalidOid;
			col->hstore = false;
			vpq_column_kind(col, true);
		}
		if (!t->utf8)
		{
			col->name = pg_server_to_any(col->name, strlen(col->name), PG_UTF8);
			if (col->kind == VPQ_K_TEXT || col->kind == VPQ_K_BPCHAR || col->kind == VPQ_K_JSON)
				vpq_column_kind(col, true);
		}
		b->row_bytes += kind_width(col) > 0 ? kind_width(col) :
			col->kind == VPQ_K_BOOL ? 1 : sizeof(int32);
	}
	foreach_ptr(char, name, b->copy->bloom)
	{
		char *field = pg_server_to_any(name, strlen(name), PG_UTF8);
		int i;

		for (i = 0; i < t->natts; i++)
			if (strcmp(t->cols[i].name, field) == 0)
				break;
		if (i == t->natts)
			ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN),
							errmsg("Bloom filter column \"%s\" not found", name)));
		if (t->cols[i].kind == VPQ_K_BOOL || t->cols[i].kind == VPQ_K_VARLENA)
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("cannot write a Bloom filter for column \"%s\"", name)));
		b->bloom[i] = true;
	}
}

static void
export_cleanup(void *arg)
{
	WriteBuffer *b = arg;

	vpq_writer_free(b->stream);
	b->stream = NULL;
}

WriteBuffer *
vpq_export_begin(TupleDesc desc, VpqCopyOptions *opts)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext, "Parquet COPY writer", ALLOCSET_DEFAULT_SIZES);
	MemoryContext old = MemoryContextSwitchTo(cxt);
	WriteBuffer *b = palloc0(sizeof(WriteBuffer));
	VpqTable *t = palloc0(sizeof(VpqTable));

	b->cxt = t->cxt = cxt;
	b->copy = opts;
	t->opts = opts->table;
	t->utf8 = GetDatabaseEncoding() == PG_UTF8;
	if (!desc->natts)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Parquet COPY requires at least one column")));
	vpq_describe_columns(t, desc);
	for (int i = 0; i < t->natts; i++)
		for (int j = 0; j < i; j++)
			if (strcmp(t->cols[i].name, t->cols[j].name) == 0)
				ereport(ERROR, (errcode(ERRCODE_DUPLICATE_COLUMN),
								errmsg("duplicate COPY output column \"%s\"", t->cols[i].name)));
	export_columns(b, t);
	vpq_engine_ready();
	if (t->opts.iceberg)
	{
		t->opts.location = create_iceberg(t, t->opts.location, opts->partition);
		t->opts.iceberg_writable = true;
		iceberg_begin(b, t, NULL);
	}
	else
	{
		b->dir_made = true;
		b->dir = t->opts.location;
		if (opts->file_bytes)
		{
			vpq_entry *entries;
			int64 n;

			VPQ_CHECK(vpq_list_dir(b->dir, &entries, &n), "checking Parquet output directory");
			vpq_list_free(entries, n);
			if (n)
				ereport(ERROR, (errcode(ERRCODE_DUPLICATE_FILE),
								errmsg("Parquet output directory is not empty")));
			VPQ_CHECK(vpq_make_dir(b->dir), "creating Parquet output directory");
		}
	}
	init_columns(b, t);
	b->cleanup.func = export_cleanup;
	b->cleanup.arg = b;
	MemoryContextRegisterResetCallback(cxt, &b->cleanup);
	MemoryContextSwitchTo(old);
	return b;
}

static void
finish_stream(WriteBuffer *b)
{
	VPQ_CHECK(vpq_writer_finish(b->stream, vpq_sync), "finishing Parquet COPY");
	if (!b->dir)
		vpq_copy_send(b->stream);
	export_cleanup(b);
	b->file_bytes = 0;
}

void
vpq_export_row(WriteBuffer *b, TupleTableSlot *slot)
{
	int64 row = b->nrows;

	slot_getallattrs(slot);
	grow(b, 1);
	for (int i = 0; i < b->ncols; i++)
	{
		ColBuf *c = &b->cols[i];

		if (slot->tts_isnull[i])
			put_null(c, row);
		else
		{
			Datum value = slot->tts_values[i];

			if (OidIsValid(b->output[i].fn_oid))
				value = CStringGetTextDatum(OutputFunctionCall(&b->output[i], value));
			if (!b->utf8 && c->col.ftype.id == VPQ_T_STRING)
			{
				text *v = DatumGetTextPP(value);
				char *bytes = VARDATA_ANY(v);
				char *utf8 = pg_server_to_any(bytes, VARSIZE_ANY_EXHDR(v), PG_UTF8);

				set_valid(c, row);
				data_append(b, c, utf8, utf8 == bytes ? VARSIZE_ANY_EXHDR(v) : strlen(utf8));
				check_data_size(c);
				end_value(c, row);
			}
			else
				put_datum(b, c, row, value);
			if (c->image)
				ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
								errmsg("cannot export a non-finite decimal in column \"%s\"", c->col.name)));
		}
	}
	b->nrows++;
	b->bytes += b->row_bytes;
	if ((b->copy->file_bytes && b->file_bytes + b->bytes >= b->copy->file_bytes) ||
		(!b->iceberg && b->copy->group_bytes && b->bytes >= b->copy->group_bytes))
		buffer_flush(b);
	else
		after_rows(b);
}

void
vpq_export_end(WriteBuffer *b)
{
	if (b->iceberg)
	{
		char *path;

		buffer_flush(b);
		iceberg_finish(b);
		/* Only a complete snapshot gets the Hadoop catalog's first numbered
		 * metadata file. Keep the initial metadata referenced by the log. */
		path = psprintf("%smetadata/v1.metadata.json", vpq_iceberg_root(b->iceberg));
		if (b->s3)
			VPQ_CHECK(vpq_copy_file(b->base, path), "publishing Iceberg metadata");
		else if (link(b->base, path) != 0)
			ereport(ERROR, (errcode_for_file_access(),
							errmsg("could not publish Iceberg metadata \"%s\": %m", path)));
		vpq_pending_delete(path, false, false);
		if (vpq_sync && !b->s3)
			fsync_fname(psprintf("%smetadata", vpq_iceberg_root(b->iceberg)), true);
		vpq_pending_delete(b->base, false, true);
	}
	else
	{
		/* Even an empty query must produce a readable schema and footer. */
		if (!b->nrows && !b->stream && !b->part)
			grow(b, 1);
		buffer_flush(b);
		if (b->stream)
			finish_stream(b);
	}
	MemoryContextDelete(b->cxt);
}

/*
 * The buffered rows made a file: written, its row inserted under the
 * buffer's command id, the buffer emptied
 */
static void
buffer_flush(WriteBuffer *b)
{
	int64		nrows = b->nrows;
	bool		streaming = b->copy && !b->iceberg;
	int			nrg;
	int64	   *rg_rows;
	int64	   *chunk_bytes;
	VpqRawStat *raw;
	vpq_column_spec *specs;
	vpq_column_data *data;
	vpq_write_options opts;
	uint64		first_rowid;
	uint64		file_id = 0;
	uint64		fxid = 0;
	int64		written;
	char	   *path;
	char	   *facts_c = NULL;
	char	   *facts = NULL;
	size_t		facts_len = 0;
	VpqFileRow	row;
	MemoryContext old;
	MemoryContext tmp;

	if (!nrows && (!b->copy || b->iceberg || b->stream || b->part))
		return;
	tmp = AllocSetContextCreate(CurrentMemoryContext, "vexec_parquet flush", ALLOCSET_DEFAULT_SIZES);
	old = MemoryContextSwitchTo(tmp);

	vpq_engine_ready();
	if (b->lakefs)
	{
		/* Arrow installs its own file by rename. Keep it through the
		 * statement, with PostgreSQL's crash cleanup prefix and both
		 * commit and abort cleanup registered before opening it. */
		char		dir[MAXPGPATH];
		uint64		nonce;

		TempTablespacePath(dir, MyDatabaseTableSpace);
		if (!pg_strong_random(&nonce, sizeof(nonce)))
			elog(ERROR, "could not generate lakeFS temporary file name");
		path = psprintf("%s/%s/" PG_TEMP_FILE_PREFIX "%d-vpq-%016llx.parquet",
						DataDir, dir, MyProcPid, (unsigned long long) nonce);
		VPQ_CHECK(vpq_make_dir(psprintf("%s/%s", DataDir, dir)), "making lakeFS temporary directory");
		vpq_pending_delete(path, false, false);
		vpq_pending_delete(path, false, true);
		vpq_pending_delete(psprintf("%s.tmp", path), false, false);
	}
	else if (b->iceberg)
	{
		if (!b->dir_made && !b->s3)
			VPQ_CHECK(vpq_make_dir(b->dir), "making Iceberg data directory");
		b->dir_made = true;
		path = NULL;
	}
	else if (b->copy)
	{
		path = b->dir;
		if (!b->stream && b->copy->file_bytes)
		{
			path = psprintf("%s%spart-%08llu.parquet", b->dir,
							b->dir[strlen(b->dir) - 1] == '/' ? "" : "/",
							(unsigned long long) b->part++);
			vpq_pending_delete(path, false, false);
		}
	}
	else
	{
		vpq_counters_take(&b->storage, 0, 1, &first_rowid, &file_id);
		fxid = U64FromFullTransactionId(GetTopFullTransactionId());
		path = vpq_file_path(b->dir, (int64) file_id, fxid);
	}

	if (!b->dir_made)
	{
		ListCell   *lc;

		if (!b->s3)
		{
			bool		ours = false;

			VPQ_CHECK(vpq_make_dir(b->dir), psprintf("making the directory \"%s\"", b->dir));
			foreach(lc, new_storages)
			{
				VpqStorage *s = lfirst(lc);

				if (s->spc == b->storage.spc && s->relnumber == b->storage.relnumber &&
					s->backend == b->storage.backend)
					ours = true;
			}
			/* a storage this transaction made: its directory goes where it aborts */
			if (ours)
				vpq_pending_delete(b->dir, true, false);
		}
		/* the database's directory of the extension: CREATE DATABASE's template check sees it */
		{
			char	   *dbpath = GetDatabasePath(MyDatabaseId, MyDatabaseTableSpace);
			char	   *marker = psprintf("%s/%s/vexec_parquet", DataDir, dbpath);

			VPQ_CHECK(vpq_make_dir(marker), "making the database's vexec_parquet directory");
		}
		b->dir_made = true;
	}

	if (b->iceberg && b->copy && b->copy->group_bytes)
	{
		/* Partition splits operate on the full buffer. Estimate rows per
		 * group from this batch's average uncompressed row width. */
		b->row_group_rows = Max(1, Min(nrows, b->copy->group_bytes / Max(1, b->bytes / nrows)));
	}
	/* Single-file COPY streams directly through Arrow and has no catalog
	 * statistics. Avoid allocating a stats matrix for small row groups. */
	nrg = streaming ? 0 : (int) ((nrows + b->row_group_rows - 1) / b->row_group_rows);
	rg_rows = palloc(sizeof(int64) * nrg);
	for (int g = 0; g < nrg; g++)
		rg_rows[g] = Min((int64) b->row_group_rows, nrows - (int64) g * b->row_group_rows);
	chunk_bytes = palloc0(sizeof(int64) * nrg * Max(b->ncols, 1));
	raw = palloc0(sizeof(VpqRawStat) * nrg * Max(b->ncols, 1));
	specs = palloc0(sizeof(vpq_column_spec) * Max(b->ncols, 1));
	data = palloc0(sizeof(vpq_column_data) * Max(b->ncols, 1));
	for (int i = 0; i < b->ncols; i++)
	{
		ColBuf	   *c = &b->cols[i];

		specs[i].name = c->col.name;
		specs[i].bloom = b->bloom && b->bloom[i];
		specs[i].field_id = b->iceberg ? c->col.iceberg_id : c->col.attnum;
		if (b->iceberg && (c->image || (c->col.notnull && c->nulls)))
			ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
							errmsg("invalid value for Iceberg field \"%s\"", c->col.name)));
		specs[i].type = c->col.ftype;
		specs[i].nullable = !c->col.notnull || c->nulls > 0;
		specs[i].json = c->col.json;
		data[i].null_count = c->nulls;
		data[i].validity = c->nulls > 0 ? c->validity : NULL;
		data[i].values = (const uint8_t *) c->values;
		data[i].values_size = c->width > 0 ? nrows * c->width :
			c->width < 0 ? (nrows + 7) / 8 : (nrows + 1) * (int64) sizeof(int32);
		data[i].data = (const uint8_t *) c->data;
		data[i].data_size = (int64) c->data_len;
		if (b->iceberg)
			iceberg_convert_integers(c, nrows, &specs[i], &data[i]);
		if ((!b->copy && vpq_write_nested) || b->iceberg || b->lakefs)
			vpq_nested_write(&c->col, nrows, &specs[i], &data[i]);
		if (b->iceberg && c->col.kind == VPQ_K_VARLENA)
		{
			vpq_iceberg_children(b->iceberg, &specs[i]);
			if (!data[i].children || specs[i].value_field_id <= 0 ||
				(c->col.hstore && specs[i].key_field_id <= 0) ||
				(specs[i].value_required && data[i].children[c->col.hstore ? 1 : 0].null_count))
				ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
								errmsg("invalid nested value for Iceberg field \"%s\"", c->col.name)));
		}
		for (int g = 0; g < nrg; g++)
		{
			int64		from = (int64) g * b->row_group_rows;

			column_stats(c, from, from + rg_rows[g], &raw[g * b->ncols + i]);
		}
	}
	/*
	 * A table of no column: a Parquet row group of no column keeps no rows,
	 * so the file gets a column of NULLs no attribute is, field id 0
	 */
	if (b->ncols == 0)
	{
		Size		bits = (nrows + 7) / 8 + 8;
		uint8	   *none = palloc0(bits);

		specs = palloc0(sizeof(vpq_column_spec));
		data = palloc0(sizeof(vpq_column_data));
		specs[0].name = "_vpq_rows";
		specs[0].field_id = 0;
		specs[0].type.id = VPQ_T_BOOL;
		specs[0].nullable = true;
		data[0].null_count = nrows;
		data[0].validity = none;
		data[0].values = none;
		data[0].values_size = (nrows + 7) / 8;
	}
	memset(&opts, 0, sizeof(opts));
	opts.grant = b->grant;
	opts.codec = b->codec;
	opts.level = b->level;
	opts.row_group_rows = b->row_group_rows;
	opts.page_bytes = b->page_bytes;
	opts.dictionary = b->copy ? b->copy->dictionary : true;
	opts.page_index = true;
	opts.sync = vpq_sync;

	if (streaming)
	{
		opts.stream = &b->stream;
		VPQ_CHECK(vpq_write_file(path, b->ncols, specs, data, nrows, &opts, &written,
								 NULL, NULL, NULL), "writing Parquet COPY");
		if (!b->dir)
			vpq_copy_send(b->stream);
		b->file_bytes += b->bytes;
		if (b->copy->file_bytes && b->file_bytes >= b->copy->file_bytes)
			finish_stream(b);
		goto done;
	}

	if (b->lakefs)
	{
		VPQ_CHECK(vpq_write_file(path, Max(b->ncols, 1), specs, data, nrows, &opts, &written,
								 NULL, NULL, NULL), "staging lakeFS Parquet file");
		vpq_lakefs_stage(b->lakefs, path, written);
		goto done;
	}

	/* where the transaction aborts, its file goes with it */
	if (b->iceberg)
	{
		int			count;

		VPQ_CHECK(vpq_iceberg_split(b->iceberg, b->ncols, specs, data, nrows, &count),
				  "grouping Iceberg partitions");
		for (int i = 0; i < Max(1, count); i++)
		{
			vpq_partition part;

			CHECK_FOR_INTERRUPTS();
			if (count)
			{
				part = vpq_iceberg_group(b->iceberg, i);
				opts.partition = &part;
			}
			path = iceberg_path(b, b->dir, ".parquet");
			VPQ_CHECK(vpq_write_file(path, b->ncols, specs, data, nrows, &opts, &written,
									 NULL, NULL, NULL), "writing Iceberg data file");
			iceberg_add_file(b, path, written, raw, nrg, opts.partition);
		}
		goto done;
	}
	vpq_pending_delete(path, false, false);
	VPQ_CHECK(vpq_write_file(path, Max(b->ncols, 1), specs, data, nrows, &opts, &written, chunk_bytes,
							 &facts_c, &facts_len),
			  psprintf("writing \"%s\"", path));
	if (facts_c != NULL)
	{
		facts = palloc(Max(facts_len, 1));
		memcpy(facts, facts_c, facts_len);
		free(facts_c);
	}

	memset(&row, 0, sizeof(row));
	row.file_id = (int64) file_id;
	row.first_rowid = b->first_rowid;
	row.rows = nrows;
	row.bytes = written;
	row.fxid = (int64) fxid;
	{
		AttrNumber *attnums = palloc(sizeof(AttrNumber) * Max(b->ncols, 1));
		VpqKind    *kinds = palloc(sizeof(VpqKind) * Max(b->ncols, 1));

		for (int i = 0; i < b->ncols; i++)
		{
			attnums[i] = b->cols[i].col.attnum;
			kinds[i] = b->cols[i].image ? VPQ_K_NUMERIC_ANY : b->cols[i].col.kind;
		}
		/* and the facts a device unit asks of the file's footer, which none need read (PQ1) */
		row.stats = vpq_stats_build(nrg, rg_rows, b->ncols, attnums, kinds, raw, chunk_bytes,
									facts, facts_len);
	}
	vpq_file_insert(&b->storage, &row, b->cid);

done:
	MemoryContextSwitchTo(old);
	MemoryContextDelete(tmp);

	/* emptied: the next rows' ids follow on in the range taken */
	for (int i = 0; i < b->ncols; i++)
	{
		ColBuf	   *c = &b->cols[i];
		Size		vbytes = (b->cap + 7) / 8 + 8;

		if (c->image)
			column_from_image(b, c);
		memset(c->validity, 0, vbytes);
		memset(c->values, 0, c->values_cap);
		c->data_len = 0;
		c->nulls = 0;
	}
	b->nrows = 0;
	b->bytes = 0;
	b->first_rowid = b->next_rowid;
}

/* Whether the transaction has buffered rows to make files of */
bool
vpq_write_pending(void)
{
	ListCell   *lc;

	foreach(lc, buffers)
	{
		WriteBuffer *b = lfirst(lc);

		if (b->nrows > 0 || (!b->finished && (b->files || b->deleted)))
			return true;
	}
	return false;
}

void
vpq_buffer_flush_rel(Oid relid)
{
	WriteBuffer *b = find_buffer(relid);

	if (b != NULL)
	{
		buffer_flush(b);
		iceberg_finish(b);
	}
}

void
vpq_buffer_flush_all(void)
{
	ListCell   *lc;

	foreach(lc, buffers)
	{
		WriteBuffer *b = lfirst(lc);

		buffer_flush(b);
		iceberg_finish(b);
	}
}

/* A scan's snapshot would see buffered rows of the relation: their file first */
void
vpq_buffer_flush_visible(Relation rel, Snapshot snapshot)
{
	WriteBuffer *b = find_buffer(RelationGetRelid(rel));

	if (b == NULL || b->nrows == 0)
		return;
	if (snapshot == NULL || !IsMVCCSnapshot(snapshot) || snapshot->curcid > b->cid)
		buffer_flush(b);
}

void
vpq_buffer_discard_rel(Oid relid)
{
	WriteBuffer *b = find_buffer(relid);

	if (b != NULL)
		drop_buffer(b);
}

/* Whether a row is in the buffer, and the command id it was inserted under */
bool
vpq_buffer_row_cid(Relation rel, uint64 rowid, CommandId *cid)
{
	WriteBuffer *b = find_buffer(RelationGetRelid(rel));

	if (b == NULL || b->nrows == 0 || rowid < b->first_rowid || rowid >= b->first_rowid + (uint64) b->nrows)
		return false;
	*cid = b->cid;
	return true;
}

/* Whether a row is in the buffer, the running transaction's, and the snapshot sees its command */
bool
vpq_buffer_has_row(Relation rel, uint64 rowid, Snapshot snapshot)
{
	WriteBuffer *b = find_buffer(RelationGetRelid(rel));

	if (b == NULL || b->nrows == 0 || rowid < b->first_rowid || rowid >= b->first_rowid + (uint64) b->nrows)
		return false;
	return !(snapshot != NULL && IsMVCCSnapshot(snapshot) && snapshot->curcid <= b->cid);
}

/*
 * A row of the buffer by its row id, as the snapshot would see it: the
 * running transaction's rows of a command before the snapshot's, or any
 * snapshot that is not MVCC's
 */
bool
vpq_buffer_fetch(Relation rel, uint64 rowid, Snapshot snapshot, TupleTableSlot *slot)
{
	WriteBuffer *b = find_buffer(RelationGetRelid(rel));
	TupleDesc	desc = RelationGetDescr(rel);
	Datum	   *values;
	bool	   *nulls;
	int64		row;
	HeapTuple	tuple;

	if (b == NULL || b->nrows == 0 || rowid < b->first_rowid || rowid >= b->first_rowid + (uint64) b->nrows)
		return false;
	if (snapshot != NULL && IsMVCCSnapshot(snapshot) && snapshot->curcid <= b->cid)
		return false;
	row = (int64) (rowid - b->first_rowid);
	values = palloc0(sizeof(Datum) * Max(desc->natts, 1));
	nulls = palloc(sizeof(bool) * Max(desc->natts, 1));
	memset(nulls, true, sizeof(bool) * Max(desc->natts, 1));
	for (int i = 0, k = 0; i < desc->natts; i++)
	{
		ColBuf	   *c;
		vpq_array	a;
		VpqReadCol	rc;

		if (TupleDescAttr(desc, i)->attisdropped)
			continue;
		c = &b->cols[k++];
		memset(&a, 0, sizeof(a));
		a.type = c->col.ftype;
		a.length = b->nrows;
		a.null_count = c->nulls;
		a.validity = c->nulls > 0 ? c->validity : NULL;
		a.values = (const uint8_t *) c->values;
		a.data = (const uint8_t *) c->data;
		a.data_size = (int64) c->data_len;
		vpq_read_col_own(&c->col, &rc);
		values[i] = vpq_value_at(&rc, &a, row, &nulls[i]);
	}
	tuple = heap_form_tuple(desc, values, nulls);
	ExecForceStoreHeapTuple(tuple, slot, true);
	vpq_set_tid(&slot->tts_tid, rowid);
	slot->tts_tableOid = RelationGetRelid(rel);
	vpq_slot_set_xmin(slot, GetCurrentTransactionIdIfAny());
	return true;
}

/*
 * vexec's sink: the layout each attribute's values come in
 */
bool
vpq_sink_layout(VpqTable *t, AttrNumber attnum, VexecSinkLayout *layout)
{
	VpqColumn  *col = &t->cols[attnum - 1];

	memset(layout, 0, sizeof(*layout));
	switch (col->kind)
	{
		case VPQ_K_DROPPED:
			layout->layout = VEXEC_FIXED;
			layout->width = layout->stride = 1;
			return true;
		case VPQ_K_BOOL:
			layout->layout = VEXEC_BYTE_BOOL;
			layout->width = layout->stride = 1;
			return true;
		case VPQ_K_CHAR:
		case VPQ_K_INT2:
		case VPQ_K_INT4:
		case VPQ_K_INT8:
		case VPQ_K_FLOAT4:
		case VPQ_K_FLOAT8:
		case VPQ_K_OID:
		case VPQ_K_DATE:
		case VPQ_K_TIME:
		case VPQ_K_TIMESTAMP:
		case VPQ_K_TIMESTAMPTZ:
		case VPQ_K_UUID:
		case VPQ_K_FIXED:
			layout->layout = VEXEC_FIXED;
			layout->width = layout->stride = col->typlen;
			return true;
		case VPQ_K_NUMERIC:
			layout->layout = VEXEC_SCALED;
			layout->width = layout->stride = 16;
			layout->scale = col->scale;
			return true;
		case VPQ_K_TEXT:
		case VPQ_K_BPCHAR:
		case VPQ_K_BYTEA:
		case VPQ_K_JSON:
			layout->layout = VEXEC_OFFSETS;
			return true;
		case VPQ_K_NUMERIC_ANY:
		case VPQ_K_VARLENA:
			layout->layout = VEXEC_DATUM;
			return true;
	}
	return false;
}

static inline bool
batch_valid(const VexecColumn *vc, int i)
{
	return vc->validity == NULL || (vc->validity[i >> 6] >> (i & 63)) & 1;
}

/* Native numeric values with no NULL in this slice can be appended as one buffer. */
static bool
copy_fixed_slice(ColBuf *c, const VexecColumn *vc, int from, int n, int64 row)
{
	int64		end = row + n;

	switch (c->col.kind)
	{
		case VPQ_K_INT2:
		case VPQ_K_INT4:
		case VPQ_K_INT8:
		case VPQ_K_FLOAT4:
		case VPQ_K_FLOAT8:
			break;
		default:
			return false;
	}
	if (vc->layout != VEXEC_FIXED || vc->stride != c->width || vc->width != c->width)
		return false;
	if (vc->validity)
	{
		for (int pos = from; pos < from + n;)
		{
			int			shift = pos & 63;
			int			take = Min(64 - shift, from + n - pos);
			uint64		mask = PG_UINT64_MAX >> (64 - take);

			if ((~vc->validity[pos >> 6] >> shift) & mask)
				return false;
			pos += take;
		}
	}
	memcpy(c->values + (Size) row * c->width, (const char *) vc->values + (Size) from * vc->stride,
		   (Size) n * c->width);
	while (row < end && (row & 7))
		set_valid(c, row++);
	memset(c->validity + (row >> 3), 0xff, (end - row) / 8);
	row += (end - row) / 8 * 8;
	while (row < end)
		set_valid(c, row++);
	return true;
}

/* rows [from, from + n) of a sink's batch into the buffer at its row `row` */
static void
put_batch_rows(WriteBuffer *b, Relation rel, const VexecColumn *columns, int from, int n)
{
	TupleDesc	desc = RelationGetDescr(rel);
	int64		row0 = b->nrows;

	grow(b, n);
	for (int i = 0, k = 0; i < desc->natts; i++)
	{
		const VexecColumn *vc = &columns[i];
		ColBuf	   *c;
		VpqColumn  *col;

		if (TupleDescAttr(desc, i)->attisdropped)
			continue;
		c = &b->cols[k++];
		col = &c->col;
		if (copy_fixed_slice(c, vc, from, n, row0))
			continue;
		for (int j = 0; j < n; j++)
		{
			int			src = from + j;
			int64		row = row0 + j;
			char	   *at = c->width > 0 ? c->values + (Size) row * c->width : NULL;

			if (!batch_valid(vc, src))
			{
				put_null(c, row);
				continue;
			}
			set_valid(c, row);
			switch (col->kind)
			{
				case VPQ_K_BOOL:
					if (((const uint8 *) vc->values)[src])
						((uint8 *) c->values)[row >> 3] |= (uint8) (1 << (row & 7));
					break;
				case VPQ_K_DATE:
					{
						int32		v = ((const int32 *) vc->values)[src];

						*(int32 *) at = DATE_NOT_FINITE(v) ? v : v + VPQ_EPOCH_DAYS;
					}
					break;
				case VPQ_K_TIMESTAMP:
				case VPQ_K_TIMESTAMPTZ:
					{
						int64		v = ((const int64 *) vc->values)[src];

						if (!TIMESTAMP_NOT_FINITE(v))
						{
							if (v > PG_INT64_MAX - VPQ_EPOCH_USECS)
								ereport(ERROR,
										(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
										 errmsg("timestamp out of range for a Parquet file of column \"%s\"",
												col->name)));
							v += VPQ_EPOCH_USECS;
						}
						*(int64 *) at = v;
					}
					break;
				case VPQ_K_NUMERIC:
					if (c->image)
					{
						int128		v;

						memcpy(&v, (const char *) vc->values + (Size) src * 16, 16);
						put_datum(b, c, row, vpq_int128_to_numeric(v, col->scale));
					}
					else
						memcpy(at, (const char *) vc->values + (Size) src * 16, 16);
					break;
				case VPQ_K_TEXT:
				case VPQ_K_BPCHAR:
				case VPQ_K_BYTEA:
				case VPQ_K_JSON:
					{
						const int32 *off = (const int32 *) vc->values;
						const char *bytes = (const char *) vc->buffers[0] + off[src];
						int			len = off[src + 1] - off[src];

						/* text a sink hands is checked as PostgreSQL's input checks it */
						if (col->kind != VPQ_K_BYTEA)
							(void) pg_verifymbstr(bytes, len, false);
						data_append(b, c, bytes, len);
						check_data_size(c);
						end_value(c, row);
					}
					break;
				case VPQ_K_NUMERIC_ANY:
				case VPQ_K_VARLENA:
					put_datum(b, c, row, ((const Datum *) vc->values)[src]);
					break;
				default:
					memcpy(at, (const char *) vc->values + (Size) src * vc->stride, c->width);
					break;
			}
		}
	}
	b->nrows += n;
	b->bytes += (Size) n * 16;
}

void
vpq_buffer_put_batch(Relation rel, CommandId cid, int nrows, const VexecColumn *columns,
					 ItemPointerData *tids)
{
	WriteBuffer *b = buffer_for(rel, cid);
	int			done = 0;

	while (done < nrows)
	{
		uint64		first = take_rowids(b, nrows - done);
		int			n = (int) Min((uint64) (nrows - done), b->end_rowid - b->next_rowid);

		put_batch_rows(b, rel, columns, done, n);
		if (tids)
			for (int j = 0; j < n; j++)
				vpq_set_tid(&tids[done + j], first + j);
		b->next_rowid += n;
		done += n;
		after_rows(b);
	}
	pgstat_count_heap_insert(rel, nrows);
}

/*
 * Deletions at the transaction's end
 */
void
vpq_pending_delete(const char *path, bool dir, bool at_commit)
{
	MemoryContext old;
	PendingDelete *p;

	/* A second writer inside a savepoint can reuse a directory created
	 * by its parent. Only the first writer owns directory rollback. */
	if (dir && !at_commit)
	{
		foreach_ptr(PendingDelete, prior, pending)
			if (prior->dir && !prior->at_commit && strcmp(prior->path, path) == 0)
				return;
	}
	old = MemoryContextSwitchTo(TopTransactionContext);
	p = palloc(sizeof(PendingDelete));

	p->path = pstrdup(path);
	p->dir = dir;
	p->at_commit = at_commit;
	p->rest = false;
	p->grant = NULL;
	p->subid = GetCurrentSubTransactionId();
	pending = lappend(pending, p);
	MemoryContextSwitchTo(old);
}

/* A storage this transaction made */
void
vpq_note_new_storage(const VpqStorage *st)
{
	MemoryContext old = MemoryContextSwitchTo(TopTransactionContext);
	VpqStorage *copy = palloc(sizeof(VpqStorage));

	*copy = *st;
	new_storages = lappend(new_storages, copy);
	MemoryContextSwitchTo(old);
}

/* A storage dropped: its rows now, its directory where the transaction commits */
void
vpq_storage_drop_later(const VpqStorage *st, const char *dir)
{
	vpq_storage_forget(st);
	if (dir != NULL)
		vpq_pending_delete(dir, true, true);
}

static void
do_delete(PendingDelete *p)
{
	int			rc;

	/* an error here is a warning: the files are left to VACUUM */
	PG_TRY();
	{
		vpq_engine_ready();
		rc = p->dir ? vpq_delete_dir(p->path) : vpq_delete_file(p->grant, p->path);
		if (rc != VPQ_OK && rc != VPQ_NOT_FOUND)
			ereport(WARNING,
					(errmsg("vexec_parquet: could not delete \"%s\": %s", p->path, vpq_error())));
		/* a database directory's vexec_parquet directory left empty goes too: DROP TABLESPACE needs it gone */
		if (p->dir && p->path[0] == '/')
		{
			char	   *parent = pstrdup(p->path);
			char	   *slash = strrchr(parent, '/');

			if (slash != NULL && slash != parent)
			{
				*slash = '\0';
				if (strlen(parent) > 14 && strcmp(parent + strlen(parent) - 14, "/vexec_parquet") == 0)
					(void) rmdir(parent);
			}
			pfree(parent);
		}
	}
	PG_CATCH();
	{
		FlushErrorState();
		ereport(WARNING,
				(errmsg("vexec_parquet: could not delete \"%s\"", p->path)));
	}
	PG_END_TRY();
}

static void
run_pending(bool committed)
{
	ListCell   *lc;
	List	   *todo = pending;

	pending = NIL;
	foreach(lc, todo)
	{
		PendingDelete *p = lfirst(lc);

		if (p->at_commit == committed && !(p->rest && preserve_rest))
			do_delete(p);
	}
	vpq_forget_grants();
	rest_head = NULL;
	preserve_rest = false;
}

static void
write_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_PRE_COMMIT:
		case XACT_EVENT_PARALLEL_PRE_COMMIT:
		case XACT_EVENT_PRE_PREPARE:
			/* module.c's callback makes the files, under a snapshot */
			break;
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PARALLEL_COMMIT:
			run_pending(true);
			buffers = NIL;
			new_storages = NIL;
			break;
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
			run_pending(false);
			buffers = NIL;
			new_storages = NIL;
			break;
		case XACT_EVENT_PREPARE:
			vpq_forget_grants();
			/* a prepared transaction's files stay: COMMIT PREPARED or ROLLBACK PREPARED leaves them to VACUUM */
			pending = NIL;
			buffers = NIL;
			new_storages = NIL;
			break;
	}
}

static void
write_subxact_callback(SubXactEvent event, SubTransactionId mySubid, SubTransactionId parentSubid,
					   void *arg)
{
	ListCell   *lc;

	switch (event)
	{
		case SUBXACT_EVENT_PRE_COMMIT_SUB:
			foreach(lc, buffers)
			{
				WriteBuffer *b = lfirst(lc);

				if (b->subid == mySubid)
				{
					buffer_flush(b);
					iceberg_finish(b);
				}
			}
			break;
		case SUBXACT_EVENT_COMMIT_SUB:
			for (RestVersion *v = rest_head; v && v->subid == mySubid; v = v->prev)
				v->subid = parentSubid;
			foreach(lc, buffers)
			{
				WriteBuffer *b = lfirst(lc);

				if (b->subid == mySubid)
					b->subid = parentSubid;
			}
			foreach(lc, pending)
			{
				PendingDelete *p = lfirst(lc);

				if (p->subid == mySubid)
					p->subid = parentSubid;
			}
			break;
		case SUBXACT_EVENT_ABORT_SUB:
			{
				List	   *keep = NIL;

				while (rest_head && rest_head->subid == mySubid)
					rest_head = rest_head->prev;
				/* its rows gone, and their ids never given again */
				foreach(lc, buffers)
				{
					WriteBuffer *b = lfirst(lc);

					if (b->subid == mySubid && (b->iceberg || b->lakefs))
					{
						b->finished = true;
						b->nrows = 0;
					}
					if (b->subid == mySubid && b->nrows > 0)
					{
						for (int i = 0; i < b->ncols; i++)
						{
							ColBuf	   *c = &b->cols[i];

							memset(c->validity, 0, (b->cap + 7) / 8 + 8);
							memset(c->values, 0, c->values_cap);
							c->data_len = 0;
							c->nulls = 0;
						}
						b->nrows = 0;
						b->bytes = 0;
						b->first_rowid = b->next_rowid;
					}
				}
				foreach(lc, pending)
				{
					PendingDelete *p = lfirst(lc);

					if (p->subid != mySubid)
					{
						MemoryContext old = MemoryContextSwitchTo(TopTransactionContext);

						keep = lappend(keep, p);
						MemoryContextSwitchTo(old);
					}
					else if (!p->at_commit)
						do_delete(p);
				}
				pending = keep;
			}
			break;
		case SUBXACT_EVENT_START_SUB:
			break;
	}
}

static void
vpq_ExecutorFinish(QueryDesc *queryDesc)
{
	if (prev_ExecutorFinish)
		prev_ExecutorFinish(queryDesc);
	else
		standard_ExecutorFinish(queryDesc);
	/* the query's rows become files as it ends */
	if (buffers != NIL)
		vpq_buffer_flush_all();
	if (*vpq_lineage_namespace && !(queryDesc->estate->es_top_eflags & EXEC_FLAG_EXPLAIN_ONLY))
		vpq_lineage(queryDesc->plannedstmt);
}

void
vpq_write_init(void)
{
	prev_ExecutorFinish = ExecutorFinish_hook;
	ExecutorFinish_hook = vpq_ExecutorFinish;
	RegisterXactCallback(write_xact_callback, NULL);
	RegisterSubXactCallback(write_subxact_callback, NULL);
}
