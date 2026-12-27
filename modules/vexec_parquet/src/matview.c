/* SPDX-License-Identifier: Apache-2.0 */
/* Optional version providers for materialized views. */
#include "postgres.h"

#include "common/cryptohash.h"
#include "common/sha2.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "vexec_parquet.h"
#if __has_include("../../vexec_matview/vexec_matview_source.h")
#include "../../vexec_matview/vexec_matview_source.h"
#elif __has_include("extension/vexec_matview/vexec_matview_source.h")
#include "extension/vexec_matview/vexec_matview_source.h"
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
snapshot_version(Relation rel, Oid unused, Snapshot snapshot)
{
	VpqTable   *t;
	VpqListing *l;
	pg_cryptohash_ctx *ctx;
	int64_t		schema;
	const char *uuid;

	if (rel->rd_tableam != vpq_routine())
		return NULL;
	t = vpq_table(rel);
	if (!t->opts.iceberg || t->opts.iceberg_writable || t->staged)
		return NULL;
	l = vpq_listing(rel, t, snapshot);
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

void
vpq_register_matview(void)
{
	static const VexecMatviewSource files = {sizeof(files), "manifest", manifest_version};
	static const VexecMatviewSource immutable = {sizeof(immutable), "immutable_manifest", immutable_version};

	static const VexecMatviewSource iceberg = {sizeof(iceberg), "snapshot", snapshot_version};

	static const VexecMatviewSource commit = {sizeof(commit), "commit", commit_version};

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
