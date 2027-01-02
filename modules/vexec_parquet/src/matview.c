/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Optional version providers for materialized views. */
#include "postgres.h"

#include "common/cryptohash.h"
#include "common/sha2.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/snapmgr.h"
#include "vexec_parquet.h"
#if __has_include("../../vexec_matview/vexec_matview_source.h")
#include "../../vexec_matview/vexec_matview_source.h"
#elif __has_include("extension/vexec_matview/vexec_matview_source.h")
#include "extension/vexec_matview/vexec_matview_source.h"
#endif

#if __has_include("../../vexec_matview/vexec_matview_destination.h")
#include "../../vexec_matview/vexec_matview_destination.h"
#elif __has_include("extension/vexec_matview/vexec_matview_destination.h")
#include "extension/vexec_matview/vexec_matview_destination.h"
#endif

#ifdef VEXEC_MATVIEW_SOURCE_H

static bool
consume(void *ctx, const uint8_t *bytes, size_t size)
{
	return pg_cryptohash_update(ctx, bytes, size) == 0;
}

static void
field(pg_cryptohash_ctx *ctx, const char *value)
{
	/* Include the delimiter so adjacent paths cannot alias one another. */
	const char *s = value ? value : "";

	if (!consume(ctx, (const uint8_t *) s, strlen(s) + 1))
		elog(ERROR, "could not fingerprint external data");
}

static pg_cryptohash_ctx *
start_identity(Relation rel, VpqTable *t)
{
	pg_cryptohash_ctx *ctx = pg_cryptohash_create(PG_SHA256);
	TupleDesc	desc = RelationGetDescr(rel);

	if (!ctx || pg_cryptohash_init(ctx) < 0)
		elog(ERROR, "could not initialize external data fingerprint");
	field(ctx, t->opts.location);
	field(ctx, vpq_s3_endpoint);
	field(ctx, vpq_s3_region);
	field(ctx, t->opts.hive_partitioning ? "hive" : "plain");
	for (int i = 0; i < desc->natts; ++i)
	{
		Form_pg_attribute col = TupleDescAttr(desc, i);

		field(ctx, NameStr(col->attname));
		field(ctx, psprintf("%u/%d/%u/%d", col->atttypid, col->atttypmod,
							col->attcollation, col->attisdropped));
	}
	return ctx;
}

static char *
finish_identity(pg_cryptohash_ctx *ctx)
{
	uint8		hash[PG_SHA256_DIGEST_LENGTH];
	char	   *result = palloc(2 * sizeof(hash) + 1);

	if (pg_cryptohash_final(ctx, hash, sizeof(hash)) < 0)
		elog(ERROR, "could not finalize external data fingerprint");
	pg_cryptohash_free(ctx);
	result[hex_encode((char *) hash, sizeof(hash), result)] = '\0';
	return result;
}

static char *
manifest(Relation rel, Snapshot snapshot, bool immutable)
{
	VpqTable   *t;
	VpqListing *l;
	pg_cryptohash_ctx *ctx;

	if (rel->rd_tableam != vpq_routine())
		return NULL;
	t = vpq_table(rel);
	if (!t->external || t->opts.iceberg || t->opts.lakefs_ref || t->opts.lakekeeper_table)
		return NULL;
	/* Use exactly the listing a scan in this statement would receive. */
	l = vpq_listing(rel, t, snapshot);
	ctx = start_identity(rel, t);
	for (int i = 0; i < l->nfiles; ++i)
	{
		VpqFileEntry *f = &l->files[i];

		CHECK_FOR_INTERRUPTS();
		field(ctx, f->path);
		field(ctx, psprintf(INT64_FORMAT "/" INT64_FORMAT, f->size, f->mtime));
		if (!immutable)
			VPQ_CHECK(vpq_stream_bytes(f->path, f->size, ctx, consume),
					  "validating Parquet file");
	}
	vpq_listing_release(l);
	return finish_identity(ctx);
}

static char *
manifest_version(Relation rel, Oid unused, Snapshot snapshot)
{
	return manifest(rel, snapshot, false);
}

static char *
immutable_version(Relation rel, Oid unused, Snapshot snapshot)
{
	return manifest(rel, snapshot, true);
}

/* Resolve even when no scan has yet opened the table in this transaction.
 * The listing shares the planner and scanner's catalog pin and policy. */
static char *
iceberg_version(Relation rel, Snapshot snapshot, bool writable)
{
	VpqTable   *t;
	VpqListing *l;
	pg_cryptohash_ctx *ctx;
	int64_t		schema;
	const char *uuid;

	if (rel->rd_tableam != vpq_routine())
		return NULL;
	t = vpq_table(rel);
	if (!t->opts.iceberg || t->opts.iceberg_writable != writable || t->staged)
		return NULL;
	l = writable ? vpq_iceberg_listing(t) : vpq_listing(rel, t, snapshot);
	ctx = start_identity(rel, t);
	uuid = vpq_iceberg_identity(t->iceberg, &schema);
	field(ctx, uuid);
	field(ctx, l->metadata);
	field(ctx, t->opts.iceberg_ref);
	field(ctx, l->policy);
	field(ctx, psprintf(INT64_FORMAT "/" INT64_FORMAT, (int64) schema,
						(int64) vpq_snapshot_id(t->iceberg)));
	for (int i = 0; i < l->nids; ++i)
		field(ctx, psprintf("%d", l->ids[i]));
	vpq_listing_release(l);
	return finish_identity(ctx);
}

static char *
snapshot_version(Relation rel, Oid unused, Snapshot snapshot)
{
	return iceberg_version(rel, snapshot, false);
}

#ifdef VEXEC_MATVIEW_DESTINATION_H
static bool
iceberg_target(Relation rel)
{
	VpqOptions	opts;

	if (rel->rd_tableam != vpq_routine() || rel->rd_rel->relkind != RELKIND_MATVIEW)
		return false;
	vpq_relation_options(rel, &opts);
	return opts.iceberg && opts.iceberg_writable && !opts.iceberg_table &&
		!opts.iceberg_location && !opts.iceberg_ref && opts.iceberg_snapshot_id < 0;
}

/* REST publication owns a separate virtual-XID transaction. The target
 * is an existing, explicitly writable table with a complete schema. */
static bool
rest_replica(Relation rel)
{
	VpqOptions	opts;

	if (rel->rd_tableam != vpq_routine() || rel->rd_rel->relkind != RELKIND_RELATION)
		return false;
	vpq_relation_options(rel, &opts);
	return opts.iceberg_writable && opts.iceberg_table;
}

static char *
target_version(Relation rel)
{
	return iceberg_version(rel, GetActiveSnapshot(), true);
}

static void
target_begin(Relation rel, bool overwrite, bool expire)
{
	if (!iceberg_target(rel) && (expire || !rest_replica(rel)))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected a PostgreSQL-managed Iceberg destination")));
	if (overwrite)
		vpq_begin_overwrite(rel, expire);
}

static int
target_prune(TableScanDesc scan, Expr *predicate)
{
	VpqTable   *t = vpq_scan_table(scan);
	VpqListing *l = vpq_scan_listing(scan);
	VpqPruner  *pruner = vpq_pruner_make(t, list_make1(predicate), 0, NULL);
	int			skipped = 0;

	/* Files are grouped by partition tuple. Use inclusive manifest
	 * metrics without renumbering the offsets used by position deletes. */
	vpq_iceberg_units(l, t, pruner, false);
	for (int i = 0; i < l->nfiles; i++)
		if (l->files[i].rows && !l->files[i].nunits)
			skipped++;
	return skipped;
}

static void
target_estimate(Relation rel, VexecMatviewEstimate *estimate)
{
	VpqTable   *t = vpq_table(rel);
	VpqListing *l = vpq_iceberg_listing(t);

	estimate->files = l->nfiles;
	estimate->bytes = l->bytes;
	estimate->snapshot = vpq_snapshot_id(t->iceberg);
	estimate->remote = strncmp(l->metadata, "s3://", 5) == 0;
	vpq_listing_release(l);
}

static void
target_retire(Relation rel, List *paths)
{
	VpqTable   *t = vpq_table(rel);
	VpqListing *l = vpq_iceberg_listing(t);
	const char *root = vpq_iceberg_root(t->iceberg);

	foreach_ptr(char, path, paths)
	{
		if (!root || !*root || strncmp(path, root, strlen(root)) != 0 ||
			strstr(path, "/../") || strcmp(path, l->metadata) == 0)
			elog(ERROR, "invalid retired Iceberg object");
		vpq_pending_delete(path, false, true);
	}
	vpq_listing_release(l);
}

static void
target_finish(Relation rel)
{
	vpq_buffer_flush_rel(RelationGetRelid(rel));
}
#endif

static char *
commit_version(Relation rel, Oid unused, Snapshot snapshot)
{
	VpqTable   *t;
	pg_cryptohash_ctx *ctx;

	if (rel->rd_tableam != vpq_routine())
		return NULL;
	t = vpq_table(rel);
	if (!t->opts.lakefs_ref || t->opts.lakefs_writable || vpq_lakefs_files(&t->opts))
		return NULL;
	vpq_engine_ready();
	ctx = start_identity(rel, t);
	field(ctx, t->opts.lakefs_ref);
	/* This resolves and pins a moving ref once per transaction, just as
	 * the file listing does, even when the MV replaces the only scan. */
	field(ctx, vpq_lakefs_location(&t->opts));
	return finish_identity(ctx);
}

static int64
range_value(Datum value, Oid type)
{
	switch (type)
	{
		case INT2OID:
			return DatumGetInt16(value);
		case INT4OID:
		case DATEOID:
			return DatumGetInt32(value);
		case INT8OID:
			return DatumGetInt64(value);
		default:
			elog(ERROR, "unsupported Parquet refresh key");
	}
}

/* Changing snapshots can retain immutable files. Include the schema and
 * field mapping in their identities, but leave out the snapshot number.
 * A delete file or row policy can change rows in otherwise identical files. */
static bool
file_ranges(Relation rel, Snapshot snapshot, AttrNumber key,
			VexecMatviewEmit emit, void *state, bool immutable)
{
	VpqTable   *t = vpq_table(rel);
	VpqListing *l = vpq_listing(rel, t, snapshot);
	Oid			type = TupleDescAttr(RelationGetDescr(rel), key - 1)->atttypid;
	bool		ok = !l->any_dead && (!l->policy || !*l->policy);
	pg_cryptohash_ctx *ctx = start_identity(rel, t);
	char	   *schema;

	if (t->opts.iceberg)
	{
		int64_t		id;

		field(ctx, vpq_iceberg_identity(t->iceberg, &id));
		field(ctx, psprintf(INT64_FORMAT, (int64) id));
		for (int i = 0; i < l->nids; i++)
			field(ctx, psprintf("%d", l->ids[i]));
	}
	schema = finish_identity(ctx);
	for (int i = 0; ok && i < l->nfiles; ++i)
	{
		VpqFileEntry *f = &l->files[i];
		int64		lo = PG_INT64_MAX;
		int64		hi = PG_INT64_MIN;

		CHECK_FOR_INTERRUPTS();
		if (!f->rows)
			continue;
		if (t->opts.iceberg && !f->nunits)
			vpq_iceberg_fetch_groups(l, f);
		for (int g = 0; g < f->nunits; g++)
		{
			const VpqStat *s = vpq_unit_stat(t, f, g, key);
			int64		minimum;
			int64		maximum;

			if (s && s->nulls == f->unit_rows[g])
				continue;
			if (!s || !s->has_minmax || s->integer_conversion)
			{
				ok = false;
				break;
			}
			minimum = range_value(s->min, type);
			maximum = range_value(s->max, type);
			lo = Min(lo, minimum);
			hi = Max(hi, maximum);
		}
		if (!ok || !f->nunits)
		{
			ok = false;
			break;
		}
		if (hi < lo)
			lo = hi = 0;	/* All NULL. The consumer also revisits NULL keys. */
		ctx = pg_cryptohash_create(PG_SHA256);
		if (!ctx || pg_cryptohash_init(ctx) < 0)
			elog(ERROR, "could not initialize file fingerprint");
		field(ctx, schema);
		field(ctx, f->path);
		field(ctx, psprintf(INT64_FORMAT "/" INT64_FORMAT, f->size, f->mtime));
		if (!immutable)
			VPQ_CHECK(vpq_stream_bytes(f->path, f->size, ctx, consume),
					  "fingerprinting Parquet file");
		emit(state, finish_identity(ctx), lo, hi);
	}
	vpq_listing_release(l);
	return ok;
}

static bool
manifest_ranges(Relation rel, Snapshot snapshot, AttrNumber key, VexecMatviewEmit emit, void *state)
{
	return file_ranges(rel, snapshot, key, emit, state, false);
}

static bool
immutable_ranges(Relation rel, Snapshot snapshot, AttrNumber key, VexecMatviewEmit emit, void *state)
{
	return file_ranges(rel, snapshot, key, emit, state, true);
}

void
vpq_register_matview(void)
{
	static const VexecMatviewSource files = {sizeof(files), "manifest", manifest_version, manifest_ranges};
	static const VexecMatviewSource immutable = {sizeof(immutable), "immutable_manifest", immutable_version, immutable_ranges};

	static const VexecMatviewSource iceberg = {sizeof(iceberg), "snapshot", snapshot_version, immutable_ranges};

	static const VexecMatviewSource commit = {sizeof(commit), "commit", commit_version};

#ifdef VEXEC_MATVIEW_DESTINATION_H
	static const VexecMatviewDestination dest = {
		sizeof(dest), "vexec_parquet", "iceberg", iceberg_target,
		target_version, target_begin, target_finish, target_prune, rest_replica,
		vpq_take_written_files, target_retire, target_estimate
	};

	vexec_matview_publish_destination(&dest);
#endif
	vexec_matview_publish(&commit);
	vexec_matview_publish(&iceberg);
	vexec_matview_publish(&files);
	vexec_matview_publish(&immutable);
}
#else
void
vpq_register_matview(void)
{
}
#endif
