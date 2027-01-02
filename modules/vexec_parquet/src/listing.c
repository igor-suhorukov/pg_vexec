/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*-------------------------------------------------------------------------
 *
 * listing.c
 *	  A scan's files and its units, their row groups.
 *
 *	  An own table's files are the rows of vexec_parquet.files its scan's
 *	  snapshot sees, each with its row groups' rows and statistics as the
 *	  catalog keeps them, and the facts a device unit asks of its footer: no
 *	  footer is read to plan, prune or hand a unit to the GPU (pg_vector_
 *	  executor.md §3.34, PQ1).  A listing is kept for its snapshot, so that
 *	  the planner's estimates and the scan's start read the catalog once
 *	  (PQ3), and a column's statistics are decoded as they are first asked
 *	  for.  An external table's are its location's, listed as a statement
 *	  first reads the table and kept for the rest of the statement, each
 *	  footer read once in the process (the engine's cache) and its facts
 *	  kept in shared memory, so that another process reads none of it again
 *	  (footers.c, PQ4); a parallel scan's workers get the leader's listing
 *	  through the scan's shared memory, so that every participant reads the
 *	  same files.  An external file's row ids are its first row's place in
 *	  the listing and a row's in the file: stable while the listing is.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "miscadmin.h"
#include <sys/stat.h>
#include <unistd.h>
#include "storage/fd.h"
#include "storage/proc.h"
#include "access/parallel.h"
#include "utils/backend_status.h"
#include "utils/fmgrprotos.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"

#include "vexec_parquet.h"
#include "stats.h"
#include "convert.h"

typedef struct ExternalCache
{
	Oid			relid;
	LocalTransactionId lxid;
	TimestampTz stmt;
	char	   *location;
	vpq_iceberg *iceberg;
	VpqListing *listing;
} ExternalCache;

static ExternalCache cache;		/* one: a statement's last external listing */

/* A relcache rebuild must not move a transaction to a later snapshot. */
typedef struct IcebergPin
{
	char	   *location;
	bool		rest;
	const vpq_catalog *catalog;
	char	   *path;
	vpq_grant  *grant;
	vpq_trace	trace;
	const char *policy;
} IcebergPin;

void
vpq_begin_request(const vpq_catalog *catalog)
{
	vpq_trace  *trace = catalog->trace;

	memset(trace, 0, sizeof(*trace));
	if (vpq_audit)
	{
		char	   *id = DatumGetCString(DirectFunctionCall1(uuid_out, DirectFunctionCall1(gen_random_uuid, 0)));

		strlcpy(trace->id, id, sizeof(trace->id));
	}
}

void
vpq_log_request(const char *operation, const char *table, const vpq_trace *trace,
				int64 snapshot, bool ok)
{
	if (vpq_audit && !IsParallelWorker())
		ereport(LOG_SERVER_ONLY,
				(errmsg("vexec_parquet catalog op=%s login=%u role=%u query_id=" INT64_FORMAT
						" request_id=%s table=%s snapshot_id=" INT64_FORMAT " http=%ld result=%s",
						operation, GetSessionUserId(), GetUserId(), pgstat_get_my_query_id(),
						*trace->id ? trace->id : "-", table, snapshot, trace->status, ok ? "ok" : "error"),
				 errhidestmt(true), errhidecontext(true)));
}

static List *pins = NIL;

static bool
same_catalog(const vpq_catalog *catalog)
{
	return strcmp(catalog->url, vpq_catalog_url) == 0 &&
		catalog->discover == vpq_catalog_discovery &&
		catalog->vending == vpq_vending &&
		strcmp(catalog->name, vpq_catalog_name) == 0 &&
		strcmp(catalog->realm, vpq_catalog_realm) == 0 &&
		strcmp(catalog->warehouse, vpq_warehouse) == 0 &&
		strcmp(catalog->oauth_url, vpq_oauth_url) == 0 &&
		strcmp(catalog->client_id, vpq_client_id) == 0 &&
		strcmp(catalog->client_secret, vpq_client_secret) == 0 &&
		strcmp(catalog->scope, vpq_scope) == 0 &&
		strcmp(catalog->token_directory, vpq_token_directory) == 0 &&
		(*vpq_token_directory ? (catalog->login == GetSessionUserId() && !*vpq_catalog_token) :
		 strcmp(catalog->token, vpq_catalog_token) == 0);
}

/* SET ROLE and SECURITY DEFINER must never select another login's token. */
static char *
login_token(Oid login)
{
	const size_t limit = sizeof(((vpq_oauth *) 0)->bearer);
	char	   *token = palloc(limit);
	char	   *path = psprintf("%s/%u", vpq_token_directory, login);
	FILE	   *file;
	struct stat st;
	size_t		n;
	bool		valid;

	if (!is_absolute_path(vpq_token_directory) || *vpq_catalog_token ||
		*vpq_oauth_url || *vpq_client_id || *vpq_client_secret || *vpq_scope)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("per-login Iceberg authentication requires an absolute directory and no shared credentials")));
	file = AllocateFile(path, PG_BINARY_R);
	if (!file)
		ereport(ERROR, (errcode(ERRCODE_INVALID_AUTHORIZATION_SPECIFICATION),
						errmsg("no Iceberg credentials for session user %u", login)));
	valid = fstat(fileno(file), &st) == 0 && S_ISREG(st.st_mode) &&
		(st.st_mode & (S_IRWXG | S_IRWXO)) == 0 && st.st_uid == geteuid();
	n = valid ? fread(token, 1, limit, file) : 0;
	valid = valid && feof(file) && !ferror(file);
	FreeFile(file);
	if (n && token[n - 1] == '\n')
		n--;
	for (size_t i = 0; i < n; i++)
		if ((unsigned char) token[i] <= 32 || (unsigned char) token[i] >= 127)
			valid = false;
	if (!valid || !n || n >= limit)
		ereport(ERROR, (errcode(ERRCODE_INVALID_AUTHORIZATION_SPECIFICATION),
						errmsg("invalid Iceberg token or file permissions for session user %u", login)));
	token[n] = '\0';
	return token;
}

/* Reuse one route for all tables in a transaction. A commit must use
 * exactly the prefix that resolved its base, even after a config change. */
static const vpq_catalog *
pin_catalog(bool worker)
{
	ListCell   *lc;
	vpq_catalog *catalog;
	MemoryContext old;

	foreach(lc, pins)
	{
		IcebergPin *pin = lfirst(lc);

		if (pin->rest && same_catalog(pin->catalog))
			return pin->catalog;
	}
	old = MemoryContextSwitchTo(TopTransactionContext);
	catalog = palloc0(sizeof(*catalog));
	catalog->trace = palloc0(sizeof(vpq_trace));
	catalog->url = pstrdup(vpq_catalog_url);
	catalog->name = pstrdup(vpq_catalog_name);
	catalog->discover = vpq_catalog_discovery;
	catalog->vending = vpq_vending;
	catalog->realm = pstrdup(vpq_catalog_realm);
	catalog->warehouse = pstrdup(vpq_warehouse);
	catalog->oauth_url = pstrdup(vpq_oauth_url);
	catalog->client_id = pstrdup(vpq_client_id);
	catalog->client_secret = pstrdup(vpq_client_secret);
	catalog->scope = pstrdup(vpq_scope);
	catalog->login = GetSessionUserId();
	catalog->token_directory = pstrdup(vpq_token_directory);
	catalog->token = *vpq_token_directory && !worker ?
		login_token(catalog->login) : pstrdup(vpq_catalog_token);
	if (*catalog->oauth_url)
		catalog->oauth = palloc0(sizeof(vpq_oauth));
	MemoryContextSwitchTo(old);
	if (!worker)
	{
		int			rc;

		vpq_begin_request(catalog);
		rc = vpq_catalog_discover(catalog);
		if (*catalog->name || catalog->discover)
			vpq_log_request("discover", "-", catalog->trace, -1, rc == VPQ_OK);
		VPQ_CHECK(rc, "discovering Iceberg catalog");
	}
	return catalog;
}

static void
check_identity(const IcebergPin *pin)
{
	if (!same_catalog(pin->catalog))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("cannot change Iceberg REST catalog or identity for a pinned table")));
}

/* A volatile expression or a trigger can also change the session settings
 * between the first buffered row and staging the statement's result. */
const vpq_catalog *
vpq_check_rest_pin(const char *identifier)
{
	ListCell   *lc;

	foreach(lc, pins)
	{
		IcebergPin *pin = lfirst(lc);

		if (pin->rest && strcmp(pin->location, identifier) == 0)
		{
			check_identity(pin);
			return pin->catalog;
		}
	}
	elog(ERROR, "no pinned Iceberg REST table for write");
}

static char *
pin_metadata(VpqTable *t, const char *leader_path, vpq_grant **grant, vpq_trace *trace, const char **policy)
{
	const vpq_catalog *catalog = NULL;
	MemoryContext old;
	IcebergPin *pin;
	ListCell   *lc;
	char		path[MAXPGPATH];
	char	   *rules = NULL;

	if (!t->opts.iceberg_location && !t->opts.iceberg_table)
		return t->opts.location;
	foreach(lc, pins)
	{
		pin = lfirst(lc);
		if (pin->rest == t->opts.iceberg_table && strcmp(pin->location, t->opts.location) == 0)
		{
			/* Never publish a base resolved by a different catalog or identity,
			 * even if the first access was a read, before any staged write. */
			if (pin->rest)
				check_identity(pin);
			if (trace)
				*trace = pin->trace;
			if (leader_path && strcmp(*policy, pin->policy) != 0)
				elog(ERROR, "inconsistent Iceberg restrictions in parallel scan");
			*policy = pin->policy;
			*grant = pin->grant;
			if (t->staged && *t->staged)
				return t->staged;
			if (leader_path && strcmp(leader_path, pin->path) != 0)
				elog(ERROR, "inconsistent Iceberg snapshots in parallel scan");
			return pin->path;
		}
	}
	if (!leader_path)
		vpq_engine_ready();
	if (t->opts.iceberg_table)
		catalog = pin_catalog(leader_path != NULL);
	if (catalog && catalog->vending && !*grant)
	{
		if (leader_path)
			elog(ERROR, "missing Iceberg parallel storage grant");
		*grant = MemoryContextAllocZero(TopTransactionContext, sizeof(vpq_grant));
	}
	if (!leader_path)
	{
		int			rc;

		if (catalog)
			vpq_begin_request(catalog);
		rules = palloc0(VPQ_POLICY_BYTES);
		rc = vpq_iceberg_resolve(t->opts.location, catalog, *grant, rules, path, sizeof(path));
		if (catalog && rc != VPQ_OK)
			vpq_log_request("load", t->opts.location, catalog->trace, -1, false);
		VPQ_CHECK(rc, "resolving Iceberg snapshot");
	}
	old = MemoryContextSwitchTo(TopTransactionContext);
	pin = palloc0(sizeof(IcebergPin));
	if (catalog && trace)
		*trace = pin->trace = *catalog->trace;
	pin->location = pstrdup(t->opts.location);
	pin->rest = t->opts.iceberg_table;
	pin->catalog = catalog;
	pin->grant = *grant;
	*policy = pin->policy = pstrdup(leader_path ? *policy : rules);
	pin->path = pstrdup(leader_path ? leader_path : path);
	pins = lappend(pins, pin);
	MemoryContextSwitchTo(old);
	return pin->path;
}

/* The process's own listings read and columns' statistics decoded (vexec_parquet.read_stats()) */
VpqListingStats vpq_listing_stats;

/*
 * An own table's listings kept for their snapshots (PQ3).  A snapshot sees
 * what another saw where both are MVCC snapshots of the transaction, its
 * subtransaction and command, of the same bounds and the same transactions
 * in progress -- GetSnapshotData() makes them alike while no transaction
 * ends, and the active snapshots are copies, whose snapXactCompletionCount
 * is none -- and this process wrote no catalog row since
 * (vpq_catalog_writes).  Kept in the transaction's memory, forgotten at
 * its end.
 */
typedef struct OwnCache
{
	Oid			relid;
	VpqStorage	storage;
	LocalTransactionId lxid;
	SubTransactionId subid;
	CommandId	curcid;
	TransactionId xmin;
	TransactionId xmax;
	uint32		xcnt;
	int32		subxcnt;
	bool		suboverflowed;
	TransactionId *xip;
	TransactionId *subxip;
	uint64		writes;
	VpqListing *listing;
} OwnCache;

#define OWN_CACHED 4
static OwnCache own_cache[OWN_CACHED];
static int	own_next = 0;

/* Whether a cached listing's snapshot and the key's see the same rows of the catalogs */
static bool
own_key_equal(const OwnCache *c, const OwnCache *k)
{
	return c->listing != NULL && c->relid == k->relid && c->lxid == k->lxid && c->subid == k->subid &&
		c->curcid == k->curcid && c->xmin == k->xmin && c->xmax == k->xmax && c->xcnt == k->xcnt &&
		c->subxcnt == k->subxcnt && c->suboverflowed == k->suboverflowed && c->writes == k->writes &&
		c->storage.spc == k->storage.spc && c->storage.relnumber == k->storage.relnumber &&
		c->storage.backend == k->storage.backend &&
		(k->xcnt == 0 || memcmp(c->xip, k->xip, sizeof(TransactionId) * k->xcnt) == 0) &&
		(k->subxcnt <= 0 || memcmp(c->subxip, k->subxip, sizeof(TransactionId) * k->subxcnt) == 0);
}

static VpqListing *
new_listing(void)
{
	MemoryContext cxt = AllocSetContextCreate(TopTransactionContext, "vexec_parquet listing",
											  ALLOCSET_DEFAULT_SIZES);
	VpqListing *l = MemoryContextAllocZero(cxt, sizeof(VpqListing));

	l->cxt = cxt;
	l->refs = 1;
	return l;
}

void
vpq_listing_release(VpqListing *l)
{
	if (l == NULL)
		return;
	if (--l->refs == 0)
	{
		if (cache.listing == l)
			cache.listing = NULL;
		for (int i = 0; i < OWN_CACHED; i++)
			if (own_cache[i].listing == l)
				own_cache[i].listing = NULL;
		MemoryContextDelete(l->cxt);
	}
}

/* The units of the listing's files, every row group of each in turn */
static void
make_units(VpqListing *l)
{
	int			n = 0;

	for (int i = 0; i < l->nfiles; i++)
	{
		if (l->files[i].nunits > PG_INT32_MAX - n)
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("too many Parquet row groups")));
		n += l->files[i].nunits;
	}
	l->nunits = n;
	l->units = MemoryContextAlloc(l->cxt, sizeof(VpqUnitRef) * Max(n, 1));
	n = 0;
	for (int i = 0; i < l->nfiles; i++)
		for (int g = 0; g < l->files[i].nunits; g++)
		{
			l->units[n].file = i;
			l->units[n].rg = g;
			n++;
		}
}

static void
row_groups_of_footer(VpqFileEntry *f, vpq_file *h, bool iceberg)
{
	int64		first = 0;

	f->nunits = vpq_file_row_groups(h);
	f->unit_rows = palloc(sizeof(int64) * Max(f->nunits, 1));
	f->unit_first = palloc(sizeof(int64) * Max(f->nunits, 1));
	for (int g = 0; g < f->nunits; g++)
	{
		f->unit_rows[g] = vpq_file_row_group_rows(h, g);
		f->unit_first[g] = first;
		first += f->unit_rows[g];
	}
	if (iceberg && f->rows != first)
		ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
						errmsg("Iceberg record count does not match Parquet footer")));
	f->rows = first;
}

/* A delegated input is exactly one file. Avoid directory expansion and
 * ambient footer caches, even for an Iceberg file with an immutable URI. */
VpqListing *
vpq_split_listing(VpqTable *t, int64 size)
{
	VpqListing *l;
	VpqFileEntry *f;

	if (t->opts.iceberg)
	{
		l = vpq_iceberg_listing(t);
		for (int i = 0; i < l->nfiles; ++i)
			l->files[i].mtime = -1;
		return l;
	}
	l = new_listing();
	l->files = MemoryContextAllocZero(l->cxt, sizeof(VpqFileEntry));
	l->nfiles = 1;
	f = l->files;
	f->path = MemoryContextStrdup(l->cxt, t->opts.location);
	f->rows = -1;
	f->mtime = -1;
	f->size = size;
	return l;
}

static vpq_file *open_from_facts(VpqFileEntry *f);
static void keep_footer_facts(VpqFileEntry *f, vpq_file *h);
static void check_listed_size(VpqFileEntry *f, vpq_file *h);

/* Snapshot metadata belongs to the table descriptor. A new metadata path
 * or snapshot ID invalidates it along with the other relation options. */
static void
close_iceberg(void *arg)
{
	vpq_iceberg_close(arg);
}

VpqListing *
vpq_iceberg_listing(VpqTable *t)
{
	VpqListing *l = new_listing();
	MemoryContext old = MemoryContextSwitchTo(l->cxt);
	vpq_trace	trace = {0};

	l->nids = t->natts;
	l->policy = "";
	l->metadata = pin_metadata(t, NULL, &l->grant, &trace, &l->policy);
	if (*l->policy && t->opts.iceberg_writable)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("Iceberg read restrictions require a read-only binding")));
	l->ids = palloc0_array(int, Max(1, t->natts));
	/* Keep one version across a transaction, including repeated planning,
	 * self joins and TID fetches. Reuse decoded immutable metadata on a hit. */
	if (!t->iceberg || ((t->opts.iceberg_location || t->opts.iceberg_table) &&
						t->iceberg_lxid != MyProc->vxid.lxid))
	{
		const char **names = palloc0_array(const char *, Max(1, t->natts));
		bool		first = !t->iceberg;

		for (int i = 0; i < t->natts; i++)
			if (t->cols[i].kind != VPQ_K_DROPPED)
			{
				names[i] = t->cols[i].name;
				l->ids[i] = t->cols[i].iceberg_id;
			}
		vpq_engine_ready();
		VPQ_CHECK(vpq_iceberg_open(l->grant, l->metadata, l->policy, t->opts.iceberg_snapshot_id, t->opts.iceberg_ref,
								   t->natts, names, l->ids, vpq_footer_threads, &t->iceberg), "reading Iceberg snapshot");
		t->iceberg_cleanup.func = close_iceberg;
		t->iceberg_cleanup.arg = t->iceberg;
		if (first)
			MemoryContextRegisterResetCallback(t->cxt, &t->iceberg_cleanup);
		for (int i = 0; i < t->natts; i++)
		{
			VpqColumn  *col = &t->cols[i];

			col->iceberg_id = l->ids[i];
			col->mask = vpq_iceberg_mask(t->iceberg, l->ids[i]);
			if ((col->mask == VPQ_MASK_NULL && col->notnull) ||
				(col->mask == VPQ_MASK_TEXT && col->typid != TEXTOID) ||
				(col->mask == VPQ_MASK_ZERO && col->typid != INT2OID && col->typid != INT4OID &&
				 col->typid != INT8OID && col->typid != BOOLOID))
				ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
								errmsg("incompatible PostgreSQL column for Iceberg projection")));
			if (col->mask == VPQ_MASK_TEXT && !col->mask_value)
			{
				MemoryContext prev = MemoryContextSwitchTo(t->cxt);

				col->mask_value = CStringGetTextDatum("XXXXXXXX");
				MemoryContextSwitchTo(prev);
			}
		}
		t->iceberg_lxid = MyProc->vxid.lxid;
	}
	else
		for (int i = 0; i < t->natts; i++)
			l->ids[i] = t->cols[i].iceberg_id;

	if (t->opts.iceberg_table)
		vpq_log_request("resolve", t->opts.location, &trace, vpq_snapshot_id(t->iceberg), true);
	l->nfiles = vpq_iceberg_count(t->iceberg);
	l->any_dead = vpq_iceberg_has_deletes(t->iceberg);
	l->files = palloc0_array(VpqFileEntry, Max(1, l->nfiles));
	for (int i = 0; i < l->nfiles; i++)
	{
		vpq_data_file data = vpq_iceberg_get(t->iceberg, i);
		VpqFileEntry *f = &l->files[i];

		if (data.rows > (int64) VPQ_MAX_ROWID - l->rows || data.size > PG_INT64_MAX - l->bytes)
			ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
							errmsg("Iceberg snapshot exceeds vexec_parquet table size limit")));
		f->file_id = i;
		f->path = pstrdup(data.path);
		f->grant = l->grant;
		f->size = data.size;
		/* Immutable paths. Use a distinct cache stamp without a HEAD per object. */
		f->mtime = PG_INT64_MAX;
		f->first_rowid = l->rows;
		f->rows = data.rows;
		f->nbounds = *l->policy ? 0 : data.nbounds;
		f->bounds = data.bounds;
		l->rows += data.rows;
		l->bytes += data.size;
	}
	MemoryContextSwitchTo(old);
	return l;
}

typedef struct IcebergFilter
{
	VpqTable   *t;
	VpqFileEntry *file;
	VpqStat		stat;
} IcebergFilter;

/* Bounds are inclusive, possibly truncated. Never use them as exact
 * aggregate answers. Ignore missing and incompatible metrics. */
static const VpqStat *
iceberg_stat(void *arg, AttrNumber attnum)
{
	IcebergFilter *filter = arg;
	VpqStat    *s = &filter->stat;
	VpqColumn  *col;

	if (attnum < 1 || attnum > filter->t->natts)
		return NULL;
	col = &filter->t->cols[attnum - 1];
	for (int i = 0; i < filter->file->nbounds; i++)
	{
		const vpq_bound *b = &filter->file->bounds[i];

		if (col->iceberg_id != b->field_id)
			continue;
		if (b->width == 4 && col->kind == VPQ_K_INT4)
		{
			s->min = Int32GetDatum((int32) b->lo);
			s->max = Int32GetDatum((int32) b->hi);
		}
		else if ((b->width == 4 || b->width == 8) && col->kind == VPQ_K_INT8)
		{
			s->min = Int64GetDatum(b->lo);
			s->max = Int64GetDatum(b->hi);
		}
		else if (b->width == -4 && col->kind == VPQ_K_DATE &&
				 IS_VALID_DATE(b->lo - VPQ_EPOCH_DAYS) && IS_VALID_DATE(b->hi - VPQ_EPOCH_DAYS))
		{
			s->min = DateADTGetDatum((DateADT) (b->lo - VPQ_EPOCH_DAYS));
			s->max = DateADTGetDatum((DateADT) (b->hi - VPQ_EPOCH_DAYS));
		}
		else
			return NULL;
		s->has_minmax = true;
		s->nulls = -1;
		return s;
	}
	return NULL;
}

bool
vpq_iceberg_match(VpqTable *t, VpqFileEntry *f, VpqPruner *pruner)
{
	IcebergFilter filter = {.t = t, .file = f};

	return vpq_pruner_may_match(pruner, iceberg_stat, NULL, &filter, f->rows);
}

/* Both kinds of external listing read cache misses concurrently. Iceberg
 * already knows row counts, so skipped files keep their original TID ranges. */
static void
read_footers(VpqListing *l, VpqTable *t, VpqPruner *pruner)
{
	int			window = vpq_footer_threads;
	vpq_file  **handles = palloc0_array(vpq_file *, window);
	vpq_entry  *entries = palloc_array(vpq_entry, window);
	VpqFileEntry **files = palloc_array(VpqFileEntry *, window);
	bool	   *missing = palloc_array(bool, window);
	int64		next_rowid = 0;

	PG_TRY();
	{
		for (int i = 0; i < l->nfiles;)
		{
			int			count = 0;
			int			misses = 0;

			CHECK_FOR_INTERRUPTS();
			while (count < window && i < l->nfiles)
			{
				VpqFileEntry *f = &l->files[i++];

				if (pruner && !vpq_iceberg_match(t, f, pruner))
					continue;
				files[count] = f;
				entries[count] = (vpq_entry) {f->path, f->size, f->mtime};
				handles[count] = open_from_facts(f);
				missing[count] = handles[count] == NULL;
				misses += missing[count];
				count++;
			}
			if (misses)
				VPQ_CHECK(vpq_file_open_listed(l->grant, entries, count, handles, window),
						  psprintf("reading footers at \"%s\"", t->opts.location));
			for (int j = 0; j < count; j++)
			{
				VpqFileEntry *f = files[j];

				if (missing[j])
					keep_footer_facts(f, handles[j]);
				check_listed_size(f, handles[j]);
				row_groups_of_footer(f, handles[j], t->opts.iceberg);
				vpq_file_close(handles[j]);
				handles[j] = NULL;
				if (!t->opts.iceberg)
				{
					f->first_rowid = next_rowid;
					next_rowid += f->rows;
					l->rows += f->rows;
					l->bytes += f->size;
				}
			}
		}
	}
	PG_FINALLY();
	{
		for (int j = 0; j < window; j++)
			if (handles[j])
				vpq_file_close(handles[j]);
	}
	PG_END_TRY();
	pfree(entries);
	pfree(files);
	pfree(handles);
	pfree(missing);
	make_units(l);
}

/* Late materialization can request a TID without a scan. Only the target
 * file needs its real row group boundaries. */
void
vpq_iceberg_fetch_groups(VpqListing *l, VpqFileEntry *f)
{
	MemoryContext old = MemoryContextSwitchTo(l->cxt);
	vpq_file   *h = vpq_open_file(f);

	PG_TRY();
	{
		row_groups_of_footer(f, h, f->rows >= 0);
	}
	PG_FINALLY();
	{
		vpq_file_close(h);
	}
	PG_END_TRY();
	MemoryContextSwitchTo(old);
}

/* Estimate the selected chunks using exactly the projection that will
 * decode them. An absent optional Iceberg column costs no read. */
int64 *
vpq_split_groups(VpqListing *l, VpqTable *t, VpqFileEntry *f)
{
	vpq_file   *h = vpq_open_file(f);
	int64	   *bytes = NULL;

	PG_TRY();
	{
		MemoryContext old = MemoryContextSwitchTo(l->cxt);

		row_groups_of_footer(f, h, t->opts.iceberg);
		bytes = palloc0_array(int64, Max(f->nunits, 1));
		for (int i = 0; i < t->natts; i++)
		{
			VpqReadCol col;

			vpq_read_col_setup(t, &t->cols[i], h, &col, false);
			if (col.fcol < 0)
				continue;
			for (int g = 0; g < f->nunits; g++)
			{
				int64 n = vpq_file_column_bytes(h, g, col.fcol);

				if (n < 0 || n > f->size - bytes[g])
					elog(ERROR, "invalid projected Parquet size");
				bytes[g] += n;
			}
		}
		MemoryContextSwitchTo(old);
	}
	PG_FINALLY();
	{
		vpq_file_close(h);
	}
	PG_END_TRY();
	return bytes;
}

/* A scan's own unit array, built once its constant predicates are known.
 * An unfiltered zero-column vector scan needs only manifest record counts. */
void
vpq_iceberg_units(VpqListing *l, VpqTable *t, VpqPruner *pruner, bool counts_only)
{
	MemoryContext old;

	if (l->units != NULL)
		return;
	old = MemoryContextSwitchTo(l->cxt);
	if (counts_only)
	{
		for (int i = 0; i < l->nfiles; i++)
		{
			VpqFileEntry *f = &l->files[i];

			f->nunits = f->rows > 0 ? 1 : 0;
			f->unit_rows = palloc0_array(int64, 2);
			f->unit_rows[0] = f->rows;
			f->unit_first = f->unit_rows + 1;
		}
		make_units(l);
	}
	else
	{
		vpq_engine_ready();
		read_footers(l, t, pruner);
	}
	MemoryContextSwitchTo(old);
}

static VpqListing *
list_external(Relation rel, VpqTable *t)
{
	VpqListing *l;
	vpq_entry  *entries = NULL;
	List	   *staged = NIL;
	int64		n = 0;
	int			rc;
	MemoryContext old;

	vpq_engine_ready();
	if (t->opts.lakefs_ref)
		staged = vpq_lakefs_files(&t->opts);
	l = new_listing();
	if (t->opts.lakekeeper_table)
	{
		l->generic_catalog = pin_catalog(false);
		l->grant = MemoryContextAllocZero(TopTransactionContext, sizeof(vpq_grant));
		vpq_begin_request(l->generic_catalog);
		rc = vpq_generic_list(l->generic_catalog, t->opts.location, l->grant, &entries, &n);
		vpq_log_request("generic", t->opts.location, l->generic_catalog->trace, -1, rc == VPQ_OK);
	}
	else
		rc = vpq_list(t->opts.lakefs_ref ? vpq_lakefs_location(&t->opts) : t->opts.location, &entries, &n);
	if (rc == VPQ_NOT_FOUND && !rel)
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FILE),
						errmsg("no file or directory at \"%s\"", t->opts.location)));
	if (rc == VPQ_NOT_FOUND)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_FILE),
				 errmsg("no file or directory at the location \"%s\" of vexec_parquet table \"%s\"",
						t->opts.location, RelationGetRelationName(rel))));
	if (rc != VPQ_OK)
		vpq_engine_error(rc, psprintf("listing \"%s\"", t->opts.location));

	old = MemoryContextSwitchTo(l->cxt);
	PG_TRY();
	{
		ListCell   *lc;
		int			j = n;

		l->nfiles = (int) n + list_length(staged);
		l->files = palloc0_array(VpqFileEntry, Max(l->nfiles, 1));
		for (int i = 0; i < n; i++)
		{
			VpqFileEntry *f = &l->files[i];

			f->grant = l->grant;
			f->path = pstrdup(entries[i].path);
			f->size = entries[i].size;
			f->mtime = entries[i].mtime_ns;
			f->file_id = i;
		}
		foreach(lc, staged)
		{
			const vpq_entry *entry = lfirst(lc);
			VpqFileEntry *f = &l->files[j];

			f->path = pstrdup(entry->path);
			f->size = entry->size;
			f->mtime = entry->mtime_ns;
			f->file_id = j++;
		}
		read_footers(l, t, NULL);
	}
	PG_FINALLY();
	{
		vpq_list_free(entries, n);
	}
	PG_END_TRY();
	MemoryContextSwitchTo(old);
	return l;
}

static VpqListing *
list_own(VpqTable *t, Snapshot snapshot)
{
	VpqListing *l = new_listing();
	MemoryContext old = MemoryContextSwitchTo(l->cxt);
	List	   *files = snapshot && snapshot != SnapshotAny ? vpq_files_visible(&t->storage, snapshot) :
		vpq_files_all(&t->storage, false);
	ListCell   *lc;
	int			i = 0;

	vpq_listing_stats.listings++;

	l->nfiles = list_length(files);
	l->files = palloc0(sizeof(VpqFileEntry) * Max(l->nfiles, 1));
	foreach(lc, files)
	{
		VpqFileRow *row = lfirst(lc);
		VpqFileEntry *f = &l->files[i++];

		f->path = vpq_file_path(t->dir, row->file_id, (uint64) row->fxid);
		f->size = row->bytes;
		f->mtime = -1;
		f->file_id = row->file_id;
		f->first_rowid = row->first_rowid;
		f->rows = row->rows;
		f->stats_raw = row->stats;
		f->xmin = row->xmin;
		if (row->stats != NULL)
		{
			int64		first = 0;

			f->facts = vpq_stats_facts(row->stats, &f->facts_len);

			f->nunits = vpq_stats_row_groups(row->stats, &f->unit_rows);
			f->unit_first = palloc(sizeof(int64) * Max(f->nunits, 1));
			for (int g = 0; g < f->nunits; g++)
			{
				f->unit_first[g] = first;
				first += f->unit_rows[g];
			}
		}
		l->rows += f->rows;
		l->bytes += f->size;
	}
	l->any_dead = snapshot ? vpq_tombstones_visible_any(&t->storage, snapshot) : false;
	make_units(l);
	MemoryContextSwitchTo(old);
	return l;
}

/*
 * The scan's listing: an own table's by the snapshot, an external table's
 * the statement's
 */
VpqListing *
vpq_listing(Relation rel, VpqTable *t, Snapshot snapshot)
{
	if (!t->external)
	{
		VpqListing *l;
		bool		registered = false;
		bool		keyed;
		OwnCache	key;

		/* SnapshotAny: every file a transaction may see, every row of each -- an index build's */
		if (snapshot != NULL && snapshot->snapshot_type == SNAPSHOT_ANY)
			return list_own(t, NULL);
		if (snapshot == NULL)
			snapshot = vpq_catalog_snapshot(&registered);
		keyed = snapshot->snapshot_type == SNAPSHOT_MVCC && !snapshot->takenDuringRecovery;
		if (keyed)
		{
			memset(&key, 0, sizeof(key));
			key.relid = RelationGetRelid(rel);
			key.storage = t->storage;
			key.lxid = MyProc->vxid.lxid;
			key.subid = GetCurrentSubTransactionId();
			key.curcid = snapshot->curcid;
			key.xmin = snapshot->xmin;
			key.xmax = snapshot->xmax;
			key.xcnt = snapshot->xcnt;
			key.subxcnt = snapshot->subxcnt;
			key.suboverflowed = snapshot->suboverflowed;
			key.xip = snapshot->xip;
			key.subxip = snapshot->subxip;
			key.writes = vpq_catalog_writes;
			for (int i = 0; i < OWN_CACHED; i++)
			{
				OwnCache   *c = &own_cache[i];

				if (own_key_equal(c, &key))
				{
					vpq_catalog_snapshot_done(snapshot, registered);
					c->listing->refs++;
					return c->listing;
				}
			}
		}
		l = list_own(t, snapshot);
		if (keyed)
		{
			OwnCache   *c = &own_cache[own_next];
			MemoryContext old = MemoryContextSwitchTo(TopTransactionContext);

			own_next = (own_next + 1) % OWN_CACHED;
			if (c->listing != NULL)
			{
				VpqListing *gone = c->listing;

				c->listing = NULL;
				vpq_listing_release(gone);
			}
			if (c->xip)
				pfree(c->xip);
			if (c->subxip)
				pfree(c->subxip);
			*c = key;
			c->xip = key.xcnt > 0 ? palloc(sizeof(TransactionId) * key.xcnt) : NULL;
			if (key.xcnt > 0)
				memcpy(c->xip, key.xip, sizeof(TransactionId) * key.xcnt);
			c->subxip = key.subxcnt > 0 ? palloc(sizeof(TransactionId) * key.subxcnt) : NULL;
			if (key.subxcnt > 0)
				memcpy(c->subxip, key.subxip, sizeof(TransactionId) * key.subxcnt);
			c->listing = l;
			l->refs++;
			MemoryContextSwitchTo(old);
		}
		vpq_catalog_snapshot_done(snapshot, registered);
		return l;
	}
	/* A COPY source has no relation and must not reuse a statement cache entry. */
	if (!rel)
		return list_external(NULL, t);
	if (cache.listing != NULL && cache.relid == RelationGetRelid(rel) &&
		cache.lxid == MyProc->vxid.lxid && cache.stmt == GetCurrentStatementStartTimestamp() &&
		cache.iceberg == t->iceberg && (!t->opts.iceberg || t->iceberg) &&
		strcmp(cache.location, t->opts.location) == 0)
	{
		if (t->opts.iceberg_table)
			(void) vpq_check_rest_pin(t->opts.location);
		if (cache.listing->generic_catalog && !same_catalog(cache.listing->generic_catalog))
			elog(ERROR, "cannot change catalog identity within a generic table scan");
		cache.listing->refs++;
		return cache.listing;
	}
	if (cache.listing != NULL)
	{
		VpqListing *old = cache.listing;

		cache.listing = NULL;
		vpq_listing_release(old);
	}
	cache.listing = t->opts.iceberg ? vpq_iceberg_listing(t) : list_external(rel, t);
	cache.iceberg = t->iceberg;
	cache.relid = RelationGetRelid(rel);
	cache.lxid = MyProc->vxid.lxid;
	cache.stmt = GetCurrentStatementStartTimestamp();
	cache.location = MemoryContextStrdup(cache.listing->cxt, t->opts.location);
	cache.listing->refs++;
	return cache.listing;
}

/* Every file of an own table a transaction may see, its rows whatever their deletions: index builds */
VpqListing *
vpq_listing_all(VpqTable *t)
{
	return list_own(t, NULL);
}

/* At a transaction's end its listings' memory went with it */
void
vpq_listings_xact_end(void)
{
	pins = NIL;
	vpq_lakefs_xact_end();
	memset(&cache, 0, sizeof(cache));
	memset(own_cache, 0, sizeof(own_cache));
	own_next = 0;
}

/*
 * A listing as bytes, for a parallel scan's workers: each file's path,
 * size, modification time and row groups' rows. Iceberg workers get the
 * leader's field IDs, file bounds and counts before selecting row groups.
 */
Size
vpq_listing_serialized_size(VpqListing *l)
{
	Size		size = sizeof(int32) + sizeof(int) * l->nids;

	if (!l->ids && l->grant)
		size += sizeof(vpq_grant);
	if (l->ids)
		size += strlen(l->metadata) + strlen(l->policy) + 4 + (l->grant ? sizeof(vpq_grant) : 0);
	for (int i = 0; i < l->nfiles; i++)
		size += sizeof(int32) + strlen(l->files[i].path) + 1 + sizeof(int64) * 4 + sizeof(int32) +
			(l->ids ? sizeof(int64) + sizeof(vpq_bound) * l->files[i].nbounds :
			 sizeof(int64) * l->files[i].nunits);
	return MAXALIGN(size);
}

void
vpq_listing_serialize(VpqListing *l, char *out)
{
	char	   *p = out;
	int32		n = l->nfiles;

	memcpy(p, &n, sizeof(n));
	p += sizeof(n);
	if (!l->ids && l->grant)
	{
		memcpy(p, l->grant, sizeof(vpq_grant));
		p += sizeof(vpq_grant);
	}
	if (l->ids)
	{
		size_t		len = strlen(l->metadata) + 1;

		*p++ = l->grant != NULL;
		if (l->grant)
		{
			memcpy(p, l->grant, sizeof(vpq_grant));
			p += sizeof(vpq_grant);
		}
		strcpy(p, l->policy);
		p += strlen(l->policy) + 1;
		memcpy(p, l->metadata, len);
		p += len;
		*p++ = l->any_dead;
		memcpy(p, l->ids, sizeof(int) * l->nids);
		p += sizeof(int) * l->nids;
	}
	for (int i = 0; i < l->nfiles; i++)
	{
		VpqFileEntry *f = &l->files[i];
		int32		len = (int32) strlen(f->path) + 1;
		int64		v[4] = {f->size, f->mtime, f->file_id, (int64) f->first_rowid};
		int32		nu = f->nunits;

		memcpy(p, &len, sizeof(len));
		p += sizeof(len);
		memcpy(p, f->path, len);
		p += len;
		memcpy(p, v, sizeof(v));
		p += sizeof(v);
		if (l->ids)
		{
			memcpy(p, &f->rows, sizeof(f->rows));
			p += sizeof(f->rows);
			memcpy(p, &f->nbounds, sizeof(int));
			p += sizeof(int);
			if (f->nbounds)
				memcpy(p, f->bounds, sizeof(vpq_bound) * f->nbounds);
			p += sizeof(vpq_bound) * f->nbounds;
			continue;
		}
		memcpy(p, &nu, sizeof(nu));
		p += sizeof(nu);
		memcpy(p, f->unit_rows, sizeof(int64) * nu);
		p += sizeof(int64) * nu;
	}
}

VpqListing *
vpq_listing_deserialize(Relation rel, VpqTable *t, const char *in, Snapshot snapshot)
{
	VpqListing *l = new_listing();
	MemoryContext old = MemoryContextSwitchTo(l->cxt);
	const char *p = in;
	int32		n;

	memcpy(&n, p, sizeof(n));
	p += sizeof(n);
	if (t->opts.lakekeeper_table)
	{
		l->grant = MemoryContextAlloc(TopTransactionContext, sizeof(vpq_grant));
		memcpy(l->grant, p, sizeof(vpq_grant));
		p += sizeof(vpq_grant);
	}
	if (t->opts.iceberg)
	{
		if (*p++)
		{
			l->grant = MemoryContextAlloc(TopTransactionContext, sizeof(vpq_grant));
			memcpy(l->grant, p, sizeof(vpq_grant));
			p += sizeof(vpq_grant);
		}
		l->policy = p;
		p += strlen(p) + 1;
		l->metadata = pin_metadata(t, p, &l->grant, NULL, &l->policy);
		p += strlen(p) + 1;
		l->any_dead = *p++;
		/* Deletes and catalog restrictions need local indexes in a worker.
		 * Read the pinned version, never a newer catalog pointer. */
		if (l->any_dead)
			vpq_listing_release(vpq_iceberg_listing(t));
		l->nids = t->natts;
		l->ids = palloc_array(int, Max(1, l->nids));
		memcpy(l->ids, p, sizeof(int) * l->nids);
		p += sizeof(int) * l->nids;
		for (int i = 0; i < l->nids; i++)
		{
			t->cols[i].iceberg_id = l->ids[i];
			if (!*l->policy)
				t->cols[i].mask = VPQ_VISIBLE;
		}
	}
	l->nfiles = n;
	l->files = palloc0(sizeof(VpqFileEntry) * Max(n, 1));
	for (int i = 0; i < n; i++)
	{
		VpqFileEntry *f = &l->files[i];
		int32		len;
		int64		v[4];
		int32		nu;
		int64		first = 0;

		memcpy(&len, p, sizeof(len));
		p += sizeof(len);
		f->path = pstrdup(p);
		f->grant = l->grant;
		p += len;
		memcpy(v, p, sizeof(v));
		p += sizeof(v);
		f->size = v[0];
		f->mtime = v[1];
		f->file_id = v[2];
		f->first_rowid = (uint64) v[3];
		if (l->ids)
		{
			memcpy(&f->rows, p, sizeof(f->rows));
			p += sizeof(f->rows);
			memcpy(&f->nbounds, p, sizeof(int));
			p += sizeof(int);
			if (f->nbounds)
			{
				vpq_bound *bounds = palloc_array(vpq_bound, f->nbounds);

				memcpy(bounds, p, sizeof(vpq_bound) * f->nbounds);
				f->bounds = bounds;
				p += sizeof(vpq_bound) * f->nbounds;
			}
			l->rows += f->rows;
			l->bytes += f->size;
			continue;
		}
		memcpy(&nu, p, sizeof(nu));
		p += sizeof(nu);
		f->nunits = nu;
		f->unit_rows = palloc(sizeof(int64) * Max(nu, 1));
		f->unit_first = palloc(sizeof(int64) * Max(nu, 1));
		memcpy(f->unit_rows, p, sizeof(int64) * nu);
		p += sizeof(int64) * nu;
		for (int g = 0; g < nu; g++)
		{
			f->unit_first[g] = first;
			first += f->unit_rows[g];
		}
		f->rows = first;
		l->rows += f->rows;
		l->bytes += f->size;
	}
	if (!l->ids)
		make_units(l);
	MemoryContextSwitchTo(old);
	return l;
}

/* Try the listing's or the shared cache's facts before issuing any I/O. */
static vpq_file *
open_from_facts(VpqFileEntry *f)
{
	vpq_file   *h = NULL;
	int			rc;

	if (f->facts == NULL && f->mtime >= 0)
	{
		MemoryContext old = MemoryContextSwitchTo(GetMemoryChunkContext(f->path));

		f->facts = vpq_footers_get(f->path, f->size, f->mtime, &f->facts_len);
		MemoryContextSwitchTo(old);
	}
	if (f->facts != NULL)
	{
		rc = vpq_file_open_facts(f->grant, f->path, f->size, f->mtime, f->facts, f->facts_len, &h);
		if (rc == VPQ_NOT_FOUND)
			h = NULL;
		else if (rc != VPQ_OK)
			vpq_engine_error(rc, psprintf("opening \"%s\"", f->path));
	}
	return h;
}

static void
keep_footer_facts(VpqFileEntry *f, vpq_file *h)
{
	if (f->mtime >= 0 && vpq_footers_enabled())
	{
		char	   *facts;
		size_t		len;

		/* the next process's: every chunk's statistics, for its plan and its pruning */
		if (vpq_file_facts(h, VPQ_FACTS_STATS, &facts, &len) == VPQ_OK)
		{
			MemoryContext old = MemoryContextSwitchTo(GetMemoryChunkContext(f->path));

			vpq_footers_put(f->path, f->size, f->mtime, facts, len);
			f->facts = palloc(len);
			memcpy((char *) f->facts, facts, len);
			f->facts_len = len;
			free(facts);
			MemoryContextSwitchTo(old);
		}
		/*
		 * and its footer's index, for their readers of some of its
		 * columns (PQ11) -- now where the session's scans read their
		 * units on the CPU; where a device may read them, as a reader
		 * on the CPU first reads the footer whole: the walk is about
		 * 10 ms of ClickBench's footer, every device query's cold try
		 */
		if (!vpq_device_may_read())
			vpq_file_index_keep(f, h);
	}
}

static void
check_listed_size(VpqFileEntry *f, vpq_file *h)
{
	/* an external file changed since the statement listed it is not the file it listed */
	if (f->mtime >= 0 && vpq_file_size(h) != f->size)
	{
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("the file \"%s\" changed while the statement read it", f->path)));
	}
}

vpq_file *
vpq_open_file(VpqFileEntry *f)
{
	vpq_file   *h;
	bool		opened_footer;

	vpq_engine_ready();
	h = open_from_facts(f);
	opened_footer = h == NULL;
	if (opened_footer)
	{
		int			rc = vpq_file_open(f->grant, f->path, f->size, f->mtime, &h);

		if (rc != VPQ_OK)
			vpq_engine_error(rc, psprintf("opening \"%s\"", f->path));
	}
	PG_TRY();
	{
		if (opened_footer)
			keep_footer_facts(f, h);
		check_listed_size(f, h);
	}
	PG_CATCH();
	{
		vpq_file_close(h);
		PG_RE_THROW();
	}
	PG_END_TRY();
	return h;
}

/*
 * PQ11 (pg_vector_executor.md §3.37): an external file's footer's index in
 * the shared footer cache, beside its facts -- under its location marked,
 * which names no file -- so that a process reads the file's row groups
 * through a footer of its scan's columns alone
 */
static char *
index_key(const char *path)
{
	return psprintf("\x01index %s", path);
}

/* The index of an external file's footer from the shared footer cache, in the caller's memory; NULL none */
const char *
vpq_file_index_get(VpqFileEntry *f, Size *len)
{
	if (f->mtime < 0 || !vpq_enable_projected_footers || !vpq_footers_enabled())
		return NULL;
	return vpq_footers_get(index_key(f->path), f->size, f->mtime, len);
}

/*
 * The index of an external file's footer, which the process holds, kept in
 * the shared footer cache -- where no other process has kept it since
 */
void
vpq_file_index_keep(VpqFileEntry *f, vpq_file *h)
{
	char	   *index;
	size_t		len;
	Size		have;
	const char *kept;

	if (f->mtime < 0 || !vpq_enable_projected_footers || !vpq_footers_enabled())
		return;
	kept = vpq_footers_get(index_key(f->path), f->size, f->mtime, &have);
	if (kept != NULL)
	{
		pfree((char *) kept);
		return;
	}
	if (vpq_file_index(h, &index, &len) == VPQ_OK)
	{
		vpq_footers_put(index_key(f->path), f->size, f->mtime, index, len);
		free(index);
	}
}

/*
 * Whether vexec may hand the session's scans' units to a device for its
 * executor to read -- vexec.gpu on, device units allowed -- so that a scan
 * reads them on the CPU only where the device does not (PQ11, PQ12)
 */
bool
vpq_device_may_read(void)
{
	const char *gpu = GetConfigOption("vexec.gpu", true, false);

	return vpq_enable_device_units && gpu != NULL && strcmp(gpu, "off") != 0;
}

/* The listing's file holding a row id, or -1 */
int
vpq_file_entry_of_row(VpqListing *l, uint64 rowid)
{
	int			lo = 0;
	int			hi = l->nfiles - 1;

	while (lo <= hi)
	{
		int			mid = (lo + hi) / 2;
		VpqFileEntry *f = &l->files[mid];

		if (rowid < f->first_rowid)
			hi = mid - 1;
		else if (rowid >= f->first_rowid + (uint64) f->rows)
			lo = mid + 1;
		else
			return mid;
	}
	return -1;
}

/*
 * A file's statistics of a column, every row group's, decoded as it is
 * first asked for: an own file's from the catalog's, an external file's
 * from its footer -- or its facts, which keep it
 */
static void
ensure_stats(VpqTable *t, VpqFileEntry *f, AttrNumber attnum)
{
	MemoryContext cxt = GetMemoryChunkContext(f->unit_rows);
	MemoryContext old;

	if (f->stats == NULL)
	{
		old = MemoryContextSwitchTo(cxt);
		f->nstats = t->natts;
		f->stats = palloc0(sizeof(VpqStat) * Max(f->nunits * t->natts, 1));
		f->col_bytes = palloc0(sizeof(int64) * Max(f->nunits * t->natts, 1));
		f->stat_attnums = palloc0(Max(t->natts, 1));
		for (int i = 0; i < f->nunits * t->natts; i++)
			f->stats[i].nulls = -1;
		MemoryContextSwitchTo(old);
	}
	if (attnum < 1 || attnum > t->natts || f->stat_attnums[attnum - 1] != VPQ_STAT_UNREAD)
		return;
	if (t->cols[attnum - 1].mask)
	{
		f->stat_attnums[attnum - 1] = VPQ_STAT_ABSENT;
		return;
	}
	if (t->cols[attnum-1].hive_key)
	{
		VpqColumn *col = &t->cols[attnum-1];
		for (int g = 0; g < f->nunits; g++)
		{
			VpqStat *stat = &f->stats[g * t->natts + attnum - 1];
			stat->nulls = col->missing_null ? f->unit_rows[g] : 0;
			stat->has_minmax = !col->missing_null;
			stat->min = stat->max = col->missing;
		}
		f->stat_attnums[attnum-1] = VPQ_STAT_READ;
		return;
	}
	old = MemoryContextSwitchTo(cxt);
	if (!t->external)
	{
		int			c = -1;

		if (f->stats_raw != NULL)
		{
			if (f->stats_index == NULL)
				f->stats_index = vpq_stats_index(f->stats_raw);
			c = vpq_stats_index_column(f->stats_index, attnum);
		}
		if (c < 0)
			f->stat_attnums[attnum - 1] = VPQ_STAT_ABSENT;
		else
		{
			int			n = Min(f->nunits, vpq_stats_index_row_groups(f->stats_index));

			for (int g = 0; g < n; g++)
				vpq_stats_decode(t, f->stats_raw, f->stats_index, c, g, &f->stats[g * t->natts + attnum - 1],
								 &f->col_bytes[g * t->natts + attnum - 1]);
			f->stat_attnums[attnum - 1] = VPQ_STAT_READ;
			vpq_listing_stats.stat_columns++;
		}
		MemoryContextSwitchTo(old);
		return;
	}
	{
		VpqColumn  *col = &t->cols[attnum - 1];
		vpq_file   *h = vpq_open_file(f);

		PG_TRY();
		{
			int			fcol = -1;
			int			ncols = vpq_file_columns(h);

			for (int i = 0; i < ncols && fcol < 0; i++)
			{
				const char *name;
				int			field_id;
				vpq_type	type;
				bool		nullable;

				(void) vpq_file_column(h, i, &name, &field_id, &type, &nullable);
				if (t->opts.iceberg ? field_id == col->iceberg_id : strcmp(name, col->name) == 0)
					fcol = i;
			}
			if (fcol < 0 && !t->opts.iceberg)
				for (int i = 0; i < ncols; i++)
				{
					const char *name;
					int			field_id;
					vpq_type	type;
					bool		nullable;

					(void) vpq_file_column(h, i, &name, &field_id, &type, &nullable);
					if (pg_strcasecmp(name, col->name) == 0)
					{
						if (fcol >= 0)
						{
							fcol = -1;
							break;
						}
						fcol = i;
					}
				}
			if (fcol >= 0)
			{
				for (int g = 0; g < f->nunits; g++)
				{
					(void) vpq_stat_from_footer(t, col, h, fcol, g, &f->stats[g * t->natts + attnum - 1]);
					f->col_bytes[g * t->natts + attnum - 1] = vpq_file_column_bytes(h, g, fcol);
				}
				/* PQ18: a geometry column's bounds, for && (geo.c) */
				if (col->geo == VPQ_GEO_GEOMETRY)
					vpq_geo_stats(h, fcol, f, col, &f->stats[attnum - 1], t->natts);
			}
		}
		PG_FINALLY();
		{
			vpq_file_close(h);
		}
		PG_END_TRY();
		f->stat_attnums[attnum - 1] = VPQ_STAT_READ;
		vpq_listing_stats.stat_columns++;
	}
	MemoryContextSwitchTo(old);
}

const VpqStat *
vpq_unit_stat(VpqTable *t, VpqFileEntry *f, int rg, AttrNumber attnum)
{
	if (attnum < 1 || attnum > t->natts || t->cols[attnum - 1].kind == VPQ_K_DROPPED ||
		t->cols[attnum - 1].mask)
		return NULL;
	ensure_stats(t, f, attnum);
	if (!t->external && f->stat_attnums[attnum - 1] != VPQ_STAT_READ)
		return NULL;
	return &f->stats[rg * t->natts + attnum - 1];
}

int64
vpq_unit_bytes(VpqTable *t, VpqFileEntry *f, int rg, AttrNumber attnum)
{
	if (attnum < 1 || attnum > t->natts)
		return 0;
	ensure_stats(t, f, attnum);
	return f->col_bytes[rg * t->natts + attnum - 1];
}
