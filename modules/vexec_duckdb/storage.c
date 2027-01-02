/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * One checkpointed DuckDB database per append. Only the PostgreSQL manifest
 * decides which files a snapshot sees. A single writer per relation reserves
 * a contiguous range of row numbers, even with an older transaction snapshot.
 */
#include "postgres.h"

#include <sys/stat.h>
#include <unistd.h>

#include "access/genam.h"
#include "access/table.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/dependency.h"
#include "catalog/index.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_type.h"
#include "catalog/pg_am.h"
#include "catalog/storage.h"
#include "catalog/storage_xlog.h"
#include "storage/smgr.h"
#include "commands/extension.h"
#include "commands/defrem.h"
#include "common/relpath.h"
#include "common/file_perm.h"
#include "executor/executor.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "optimizer/planner.h"
#include "storage/ipc.h"
#include "pgstat.h"
#include "storage/fd.h"
#include "storage/copydir.h"
#include "storage/lmgr.h"
#include "storage/lock.h"
#include "storage/predicate.h"
#include "tcop/utility.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/xid8.h"
#include "varatt.h"

#include "vd.h"

typedef struct Pending
{
	struct Pending *next;
	SubTransactionId subid;
	bool		on_commit;
	RelFileLocator locator;
	ProcNumber backend;
	int64		id;
	char	   *path;
	char	   *wal;
} Pending;

typedef struct Writer
{
	struct Writer *next;
	MemoryContext context;
	Oid			relid;
	RelFileLocator locator;
	ProcNumber backend;
	char		persistence;
	SubTransactionId subid;
	CommandId	cid;
	VDFile		file;
	char	   *path;
	VDWriter   *db;
	int			natts;
	int			buffered;
	bool		reserve;
	VDColumn   *cols;
	int		   *widths;
	StringInfoData *strings;
	FmgrInfo   *send;
} Writer;

static Pending *pending;
static Writer *writers;
static List *writer_locks;
/* Relation-wide locks enforce concurrency. Remember the specific rows
 * explicitly locked by this transaction for their SQL system attributes. */
typedef struct VDRowLockKey
{
	RelFileLocator locator;
	ProcNumber backend;
	int64 row;
} VDRowLockKey;

typedef struct VDRowLock
{
	VDRowLockKey key;
	TransactionId xid;
	SubTransactionId subid;
} VDRowLock;

static HTAB *row_locks;
static char *prepared_journal;
static bool prepared_cleanup_checked;
static ExecutorFinish_hook_type previous_finish;
static planner_hook_type previous_planner;
static ProcessUtility_hook_type previous_utility;
static object_access_hook_type previous_access;
static bool observing_ddl;
static bool observing_utility;
static bool temporary_seen;
static bool temp_exit_pending;
static bool temp_exit_registered;

typedef struct VDLocation
{
	RelFileLocator physical;
	RelFileLocator key;
} VDLocation;

/* Extension upgrades can create catalogs after the AM. Explicit
 * dependencies ensure cascading extension drops visit all DuckDB tables
 * before deleting their metadata, regardless of catalog creation order. */
PG_FUNCTION_INFO_V1(vexec_duckdb_manifest_dependencies);

Datum
vexec_duckdb_manifest_dependencies(PG_FUNCTION_ARGS)
{
	const char *names[] = {"files", "deleted", "files_unlogged", "deleted_unlogged"};
	Oid nsp = get_namespace_oid("vexec_duckdb", false);
	ObjectAddress am;

	ObjectAddressSet(am, AccessMethodRelationId, get_table_am_oid("vexec_duckdb", false));
	for (int i = 0; i < lengthof(names); i++)
	{
		ObjectAddress catalog;
		Oid oid = get_relname_relid(names[i], nsp);

		if (!OidIsValid(oid))
			elog(ERROR, "missing vexec_duckdb catalog %s", names[i]);
		ObjectAddressSet(catalog, RelationRelationId, oid);
		recordDependencyOn(&am, &catalog, DEPENDENCY_NORMAL);
	}
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(vexec_duckdb_location_dependency);

Datum
vexec_duckdb_location_dependency(PG_FUNCTION_ARGS)
{
	ObjectAddress am;
	ObjectAddress catalog;
	Oid nsp = get_namespace_oid("vexec_duckdb", false);

	ObjectAddressSet(am, AccessMethodRelationId, get_table_am_oid("vexec_duckdb", false));
	ObjectAddressSet(catalog, RelationRelationId, get_relname_relid("locations", nsp));
	if (!OidIsValid(catalog.objectId))
		elog(ERROR, "missing vexec_duckdb locations catalog");
	recordDependencyOn(&am, &catalog, DEPENDENCY_NORMAL);
	PG_RETURN_VOID();
}

/* As in vexec_parquet, neither a fixed schema nor a type name on
 * search_path identifies a PostGIS type. PostGIS itself is optional. */
static VDType
other_type(Oid oid, Form_pg_attribute attr)
{
	Oid			ext = get_extension_oid("postgis", true);

	if (OidIsValid(ext) && getExtensionOfObject(TypeRelationId, oid) == ext)
	{
		HeapTuple	tuple = SearchSysCache1(TYPEOID, ObjectIdGetDatum(oid));

		if (HeapTupleIsValid(tuple))
		{
			Form_pg_type type = (Form_pg_type) GETSTRUCT(tuple);
			bool		geometry = strcmp(NameStr(type->typname), "geometry") == 0;
			bool		geography = strcmp(NameStr(type->typname), "geography") == 0;

			ReleaseSysCache(tuple);
			if (geometry || geography)
				return geometry ? VD_GEOMETRY : VD_GEOGRAPHY;
		}
	}
	/* PostgreSQL validates the types of table columns. Its ordinary base,
	 * enum and composite datums are self-contained once detoasted, just as
	 * they are when stored in a heap tuple. Keep fixed-width by-value
	 * aliases compatible with the corresponding integer layouts. */
	if (attr->attbyval)
	{
		switch (attr->attlen)
		{
			case 2: return VD_INT2;
			case 4: return VD_INT4;
			case 8: return VD_INT8;
		}
	}
	if (attr->attlen > 0 || attr->attlen == -1)
		return VD_BLOB;
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("vexec_duckdb does not support type %s", format_type_be(oid))));
	pg_unreachable();
}

VDType
vd_type(Form_pg_attribute attr)
{
	Oid type;

	if (attr->attisdropped)
		return VD_BLOB;
	/* Domain constraints are checked by PostgreSQL at assignment time.
	 * A domain and its base type must have the same physical layout. */
	type = getBaseType(attr->atttypid);
	switch (type)
	{
		case BOOLOID: return VD_BOOL;
		case INT2OID: return VD_INT2;
		case INT4OID:
		case OIDOID:
		case REGPROCOID:
		case REGPROCEDUREOID:
		case REGOPEROID:
		case REGOPERATOROID:
		case REGCLASSOID:
		case REGTYPEOID:
		case REGCOLLATIONOID:
		case REGCONFIGOID:
		case REGDICTIONARYOID:
		case REGROLEOID:
		case REGNAMESPACEOID:
		case REGDATABASEOID:
		case XIDOID:
		case CIDOID: return VD_INT4;
		case INT8OID:
		case OID8OID:
		case XID8OID:
		case PG_LSNOID:
		case CASHOID:
		case TIMEOID: return VD_INT8;
		case FLOAT4OID: return VD_FLOAT4;
		case FLOAT8OID: return VD_FLOAT8;
		case DATEOID: return VD_DATE;
		case TIMESTAMPOID: return VD_TIMESTAMP;
		case TIMESTAMPTZOID: return VD_TIMESTAMPTZ;
		case TEXTOID:
		case VARCHAROID:
		case BPCHAROID:
		case JSONOID:
		case XMLOID:
			return GetDatabaseEncoding() == PG_UTF8 ? VD_TEXT : VD_BLOB;
		/* Preserve the PostgreSQL representation of fixed-width types that
		 * have no matching native DuckDB layout. */
		case CHAROID:
		case NAMEOID:
		case TIDOID:
		case UUIDOID:
		case POINTOID:
		case LSEGOID:
		case LINEOID:
		case BOXOID:
		case CIRCLEOID:
		case MACADDROID:
		case MACADDR8OID:
		case INTERVALOID:
		case TIMETZOID:
		/* These types carry PostgreSQL-specific metadata inside the varlena
		 * payload (for example network masks and bit lengths). */
		case BITOID:
		case VARBITOID:
		case INETOID:
		case CIDROID:
		case PATHOID:
		case POLYGONOID:
		case TSVECTOROID:
		case TSQUERYOID:
		case OIDVECTOROID:
		case INT2VECTOROID:
		case PG_SNAPSHOTOID:
		case TXID_SNAPSHOTOID:
		case BYTEAOID: return VD_BLOB;
		case NUMERICOID: return VD_NUMERIC;
		case JSONBOID: return VD_JSONB;
		default:
			/* Arrays and ranges already have a self-contained PostgreSQL
			 * representation, including dimensions, bounds and nulls. */
			if (OidIsValid(get_element_type(type)) ||
				get_typtype(type) == TYPTYPE_RANGE ||
				get_typtype(type) == TYPTYPE_MULTIRANGE)
				return VD_BLOB;
			return other_type(type, attr);
	}
	pg_unreachable();
}

static char *
file_path(RelFileLocator loc, ProcNumber backend, int64 id)
{
	char	   *dir = GetDatabasePath(MyDatabaseId, loc.spcOid);
	char	   *path = backend == INVALID_PROC_NUMBER ?
		psprintf("%s/%s/vd_%u_" INT64_FORMAT ".duckdb", DataDir, dir, loc.relNumber, id) :
		psprintf("%s/%s/vd_t%d_%u_" INT64_FORMAT ".duckdb", DataDir, dir, backend, loc.relNumber, id);

	pfree(dir);
	return path;
}

static Relation
location_catalog(LOCKMODE mode, bool required)
{
	Oid nsp = get_namespace_oid("vexec_duckdb", false);
	Oid oid = get_relname_relid("locations", nsp);

	if (!OidIsValid(oid))
	{
		if (required)
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("vexec_duckdb tablespace moves require extension version 1.3"),
							errhint("Run ALTER EXTENSION vexec_duckdb UPDATE.")));
		return NULL;
	}
	return table_open(oid, mode);
}

static HeapTuple
find_location(Relation cat, RelFileLocator loc, ProcNumber backend, bool by_key)
{
	ScanKeyData keys[3];
	Oid index = by_key ? get_relname_relid("locations_key", RelationGetNamespace(cat)) :
		RelationGetPrimaryKeyIndex(cat, false);
	SysScanDesc scan;
	HeapTuple tuple;

	ScanKeyInit(&keys[0], by_key ? 4 : 1, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(loc.spcOid));
	ScanKeyInit(&keys[1], by_key ? 5 : 2, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(loc.relNumber));
	ScanKeyInit(&keys[2], 3, BTEqualStrategyNumber, F_INT4EQ, Int32GetDatum(backend));
	scan = systable_beginscan(cat, index, true, SnapshotSelf, 3, keys);
	tuple = systable_getnext(scan);
	if (HeapTupleIsValid(tuple))
		tuple = heap_copytuple(tuple);
	systable_endscan(scan);
	return tuple;
}

/* The physical locator changes on a tablespace move. Its manifest key
 * stays stable so metadata retains its original MVCC visibility. The
 * mapping itself is read using current visibility, like the relcache. */
RelFileLocator
vd_metadata_locator(Relation rel)
{
	VDLocation *cache = rel->rd_amcache;
	RelFileLocator key = rel->rd_locator;
	Relation cat;

	if (cache && RelFileLocatorEquals(cache->physical, key))
		return cache->key;
	cat = location_catalog(AccessShareLock, false);
	if (cat)
	{
		HeapTuple tuple = find_location(cat, key, rel->rd_backend, false);

		if (HeapTupleIsValid(tuple))
		{
			bool isnull;

			key.spcOid = DatumGetObjectId(heap_getattr(tuple, 4, RelationGetDescr(cat), &isnull));
			key.relNumber = DatumGetObjectId(heap_getattr(tuple, 5, RelationGetDescr(cat), &isnull));
			heap_freetuple(tuple);
		}
		table_close(cat, AccessShareLock);
	}
	if (rel->rd_amcache == NULL)
		rel->rd_amcache = MemoryContextAlloc(CacheMemoryContext, sizeof(VDLocation));
	cache = rel->rd_amcache;
	cache->physical = rel->rd_locator;
	cache->key = key;
	return key;
}

static void
insert_location(Relation cat, RelFileLocator physical, ProcNumber backend, RelFileLocator key)
{
	Datum values[5] = {ObjectIdGetDatum(physical.spcOid), ObjectIdGetDatum(physical.relNumber),
		Int32GetDatum(backend), ObjectIdGetDatum(key.spcOid), ObjectIdGetDatum(key.relNumber)};
	bool nulls[5] = {false};
	HeapTuple tuple = heap_form_tuple(RelationGetDescr(cat), values, nulls);

	CatalogTupleInsert(cat, tuple);
	heap_freetuple(tuple);
}

/* A moved table may still own the key of a retired physical locator.
 * If a later relation reuses that locator, give it a private key in the
 * invalid-tablespace namespace instead of sharing the moved table's rows. */
void
vd_new_location(Relation rel, const RelFileLocator *loc)
{
	Relation cat = location_catalog(RowExclusiveLock, false);
	HeapTuple tuple;

	if (!cat)
		return;
	tuple = find_location(cat, *loc, rel->rd_backend, true);
	if (HeapTupleIsValid(tuple))
	{
		RelFileLocator key = *loc;

		key.spcOid = InvalidOid;
		do
		{
			heap_freetuple(tuple);
			key.relNumber = GetNewObjectId();
			tuple = find_location(cat, key, rel->rd_backend, true);
		} while (HeapTupleIsValid(tuple));
		insert_location(cat, *loc, rel->rd_backend, key);
		if (rel->rd_amcache)
			pfree(rel->rd_amcache);
		rel->rd_amcache = NULL;
	}
	table_close(cat, RowExclusiveLock);
}

void
vd_forget_location(Relation rel)
{
	Relation cat = location_catalog(RowExclusiveLock, false);
	HeapTuple tuple;

	if (!cat)
		return;
	tuple = find_location(cat, rel->rd_locator, rel->rd_backend, false);
	if (HeapTupleIsValid(tuple))
	{
		CatalogTupleDelete(cat, &tuple->t_self);
		heap_freetuple(tuple);
	}
	table_close(cat, RowExclusiveLock);
	if (rel->rd_amcache)
		pfree(rel->rd_amcache);
	rel->rd_amcache = NULL;
}

char *
vd_path(Relation rel, int64 id)
{
	return file_path(rel->rd_locator, rel->rd_backend, id);
}

static void
schedule_delete(RelFileLocator loc, ProcNumber backend, int64 id, bool on_commit)
{
	MemoryContext old = MemoryContextSwitchTo(TopTransactionContext);
	Pending    *p = palloc(sizeof(Pending));

	p->next = pending;
	p->subid = GetCurrentSubTransactionId();
	p->on_commit = on_commit;
	p->locator = loc;
	p->backend = backend;
	p->id = id;
	p->path = file_path(loc, backend, id);
	p->wal = psprintf("%s.wal", p->path);
	pending = p;
	MemoryContextSwitchTo(old);
}

static bool
cleanup_file(Pending *p)
{
	bool clean = true;

	vd_forget(p->path);
	if (unlink(p->path) < 0 && errno != ENOENT)
	{
		elog(WARNING, "could not remove DuckDB file \"%s\": %m", p->path);
		clean = false;
	}
	if (unlink(p->wal) < 0 && errno != ENOENT)
	{
		elog(WARNING, "could not remove DuckDB WAL \"%s\": %m", p->wal);
		clean = false;
	}
	return clean;
}

/* PostgreSQL has no extension two-phase resource-manager API. Persist the
 * external-file cleanup list before PREPARE, and use PostgreSQL's durable
 * transaction status to decide which files can be removed after resolution. */
#define VD_JOURNAL_DIR "pg_vexec_duckdb"

static void
write_prepared_journal(void)
{
	MemoryContext old = MemoryContextSwitchTo(TopTransactionContext);
	char *temporary;
	FILE *file;

	if (mkdir(VD_JOURNAL_DIR, pg_dir_create_mode) < 0 && errno != EEXIST)
		ereport(ERROR, (errcode_for_file_access(), errmsg("could not create directory \"%s\": %m", VD_JOURNAL_DIR)));
	prepared_journal = psprintf(VD_JOURNAL_DIR "/%u_" UINT64_FORMAT ".pending",
								MyDatabaseId, U64FromFullTransactionId(GetTopFullTransactionId()));
	temporary = psprintf("%s.tmp", prepared_journal);
	MemoryContextSwitchTo(old);
	file = AllocateFile(temporary, "w");
	if (!file)
		ereport(ERROR, (errcode_for_file_access(), errmsg("could not create DuckDB prepare journal \"%s\": %m", temporary)));
	for (Pending *p = pending; p; p = p->next)
	{
		if (fprintf(file, "%c %u %u %d " INT64_FORMAT "\n", p->on_commit ? 'C' : 'A',
					p->locator.spcOid, p->locator.relNumber, p->backend, p->id) < 0)
			ereport(ERROR, (errcode_for_file_access(), errmsg("could not write DuckDB prepare journal \"%s\": %m", temporary)));
	}
	if (FreeFile(file) != 0)
		ereport(ERROR, (errcode_for_file_access(), errmsg("could not close DuckDB prepare journal \"%s\": %m", temporary)));
	durable_rename(temporary, prepared_journal, ERROR);
	fsync_fname(DataDir, true);
	pfree(temporary);
}

static bool
cleanup_prepared_file(Pending *p)
{
	char *dir;
	bool clean;

	if (!cleanup_file(p))
		return false;
	dir = pstrdup(p->path);
	get_parent_directory(dir);
	clean = (access(dir, F_OK) < 0 && errno == ENOENT) ||
		fsync_fname_ext(dir, true, false, WARNING) == 0;
	pfree(dir);
	return clean;
}

static void
remove_prepared_journal(const char *path)
{
	if (unlink(path) < 0 && errno != ENOENT)
		elog(WARNING, "could not remove DuckDB prepare journal \"%s\": %m", path);
	else
		(void) fsync_fname_ext(VD_JOURNAL_DIR, true, false, WARNING);
}

static void
finish_prepared_journal(const char *path, bool committed)
{
	FILE *file = AllocateFile(path, "r");
	char line[128];
	bool clean = true;

	if (!file)
	{
		if (errno != ENOENT)
			elog(WARNING, "could not read DuckDB prepare journal \"%s\": %m", path);
		return;
	}
	while (fgets(line, sizeof(line), file))
	{
		Pending p = {0};
		char action;
		int used = 0;

		if (sscanf(line, "%c %u %u %d " INT64_FORMAT "%n", &action,
				   &p.locator.spcOid, &p.locator.relNumber, &p.backend, &p.id, &used) != 5 ||
			(action != 'C' && action != 'A') || line[used] != '\n' || line[used + 1] != '\0' ||
			!OidIsValid(p.locator.spcOid) || !RelFileNumberIsValid(p.locator.relNumber))
		{
			elog(WARNING, "invalid DuckDB prepare journal \"%s\"", path);
			clean = false;
			break;
		}
		if ((action == 'C') != committed)
			continue;
		p.locator.dbOid = MyDatabaseId;
		p.path = file_path(p.locator, p.backend, p.id);
		p.wal = psprintf("%s.wal", p.path);
		if (!cleanup_prepared_file(&p))
			clean = false;
		pfree(p.path);
		pfree(p.wal);
	}
	if (ferror(file))
	{
		elog(WARNING, "could not read DuckDB prepare journal \"%s\": %m", path);
		clean = false;
	}
	FreeFile(file);
	if (clean)
		remove_prepared_journal(path);
}

static void
cleanup_prepared_journals(void)
{
	DIR *dir;
	struct dirent *entry;

	if (!OidIsValid(MyDatabaseId) || RecoveryInProgress())
		return;
	prepared_cleanup_checked = true;
	dir = AllocateDir(VD_JOURNAL_DIR);
	if (!dir)
	{
		if (errno != ENOENT)
			elog(WARNING, "could not read DuckDB prepare journal directory: %m");
		return;
	}
	while ((entry = ReadDirExtended(dir, VD_JOURNAL_DIR, WARNING)) != NULL)
	{
		LOCAL_FCINFO(fcinfo, 1);
		Oid db;
		uint64 xid;
		int used = 0;
		FullTransactionId fxid;
		Datum result;
		char *status;

		if (sscanf(entry->d_name, "%u_" UINT64_FORMAT ".pending%n", &db, &xid, &used) != 2 ||
			!used || entry->d_name[used] != '\0' || db != MyDatabaseId)
			continue;
		fxid = FullTransactionIdFromU64(xid);
		if (!FullTransactionIdPrecedes(fxid, ReadNextFullTransactionId()))
			continue;
		/* The SQL function checks the full XID against CLOG truncation and
		 * the proc array, including recovered prepared transactions. */
		InitFunctionCallInfoData(*fcinfo, NULL, 1, InvalidOid, NULL, NULL);
		fcinfo->args[0].value = FullTransactionIdGetDatum(fxid);
		fcinfo->args[0].isnull = false;
		result = pg_xact_status(fcinfo);
		if (fcinfo->isnull)
			continue;
		status = TextDatumGetCString(result);
		if (strcmp(status, "in progress") != 0)
		{
			char *path = psprintf(VD_JOURNAL_DIR "/%s", entry->d_name);

			finish_prepared_journal(path, strcmp(status, "committed") == 0);
			pfree(path);
		}
		pfree(status);
		pfree(DatumGetPointer(result));
	}
	FreeDir(dir);
}

static Relation
manifest(char persistence, LOCKMODE lock)
{
	Oid			nsp = get_namespace_oid("vexec_duckdb", false);
	Oid			oid = get_relname_relid(persistence == RELPERSISTENCE_UNLOGGED ?
										"files_unlogged" : "files", nsp);
	Relation	cat;

	if (!OidIsValid(oid) && persistence == RELPERSISTENCE_UNLOGGED)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("unlogged vexec_duckdb tables require extension version 1.2"),
						errhint("Run ALTER EXTENSION vexec_duckdb UPDATE.")));
	cat = table_open(oid, lock);
	if ((RelationGetDescr(cat)->natts != 6 && RelationGetDescr(cat)->natts != 7) || !OidIsValid(RelationGetPrimaryKeyIndex(cat, false)))
		elog(ERROR, "invalid vexec_duckdb manifest");
	return cat;
}

static int
by_start(const void *a, const void *b)
{
	const VDFile *x = a;
	const VDFile *y = b;

	return (x->first > y->first) - (x->first < y->first);
}

static SysScanDesc
scan_manifest(Relation cat, Relation rel, Snapshot snap)
{
	RelFileLocator loc = vd_metadata_locator(rel);
	ProcNumber backend = rel->rd_backend;
	ScanKeyData keys[3];
	int nkeys = 2;

	ScanKeyInit(&keys[0], 1, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(loc.spcOid));
	ScanKeyInit(&keys[1], 2, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(loc.relNumber));
	if (RelationGetDescr(cat)->natts == 7)
	{
		ScanKeyInit(&keys[2], 7, BTEqualStrategyNumber, F_INT4EQ, Int32GetDatum(backend));
		nkeys++;
	}
	else if (backend != INVALID_PROC_NUMBER)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("temporary vexec_duckdb tables require extension version 1.1")));
	if (snap == SnapshotAny)
		snap = SnapshotSelf;
	else if (snap == NULL)
		snap = ActiveSnapshotSet() ? GetActiveSnapshot() : GetLatestSnapshot();
	return systable_beginscan(cat, RelationGetPrimaryKeyIndex(cat, false), true, snap, nkeys, keys);
}

static VDList
read_manifest(Relation rel, Snapshot snap, bool drop)
{
	LOCKMODE	lock = drop ? RowExclusiveLock : AccessShareLock;
	Relation	cat = manifest(rel->rd_rel->relpersistence, lock);
	SysScanDesc scan = scan_manifest(cat, rel, snap);
	HeapTuple	tuple;
	VDList		list = {0};
	int			capacity = 0;

	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		Datum		values[7];
		bool		nulls[7];
		VDFile	   *f;

		heap_deform_tuple(tuple, RelationGetDescr(cat), values, nulls);
		if (drop)
		{
			schedule_delete(rel->rd_locator, rel->rd_backend, DatumGetInt64(values[5]), true);
			CatalogTupleDelete(cat, &tuple->t_self);
			continue;
		}
		if (list.count == capacity)
		{
			capacity = capacity ? capacity * 2 : 4;
			list.files = list.files ? repalloc_array(list.files, VDFile, capacity) :
				palloc_array(VDFile, capacity);
		}
		f = &list.files[list.count++];
		f->all_dead = false;
		f->skip = NULL;
		f->xmin = HeapTupleHeaderGetXmin(tuple->t_data);
		f->raw_xmin = HeapTupleHeaderGetRawXmin(tuple->t_data);
		f->cmin = TransactionIdIsCurrentTransactionId(f->xmin) ?
			HeapTupleHeaderGetCmin(tuple->t_data) : HeapTupleHeaderGetRawCommandId(tuple->t_data);
		f->first = DatumGetInt64(values[2]);
		f->rows = DatumGetInt64(values[3]);
		f->bytes = DatumGetInt64(values[4]);
		f->id = DatumGetInt64(values[5]);
		list.bytes += f->bytes;
	}
	systable_endscan(scan);
	table_close(cat, lock);
	if (list.count > 1)
		qsort(list.files, list.count, sizeof(VDFile), by_start);
	for (int i = 0; i < list.count; i++)
	{
		VDFile	   *f = &list.files[i];

		f->start = list.rows;
		list.end = Max(list.end, f->first + f->rows);
		list.rows += f->rows;
		f->unit = list.units;
		list.units += (f->rows + VD_GROUP - 1) / VD_GROUP;
	}
	return list;
}

static void flush_writer(Writer *w);

VDList
vd_list(Relation rel, Snapshot snap)
{
	for (Writer *w = writers; w; w = w->next)
		if (w->relid == RelationGetRelid(rel) &&
			w->subid == GetCurrentSubTransactionId() &&
			(!snap || !IsMVCCSnapshot(snap) || snap->curcid > w->cid))
		{
			flush_writer(w);
			break;
		}
	if (snap == SnapshotAny)
		snap = SnapshotSelf;
	else if (!snap)
		snap = ActiveSnapshotSet() ? GetActiveSnapshot() : GetLatestSnapshot();
	{
		VDList list = read_manifest(rel, snap, false);

		vd_read_deleted(rel, snap, &list);
		return list;
	}
}

static int
file_component(int *parent, int file)
{
	while (parent[file] != file)
	{
		parent[file] = parent[parent[file]];
		file = parent[file];
	}
	return file;
}

void
vd_reclaim_dead_files(Relation rel)
{
	VDList list = vd_list(rel, SnapshotSelf);
	VDList removable = {0};
	int *parent;
	bool *reclaim;
	bool *component_dead;
	bool any = false;
	Relation cat;
	SysScanDesc scan;
	HeapTuple tuple;

	if (!list.count || !list.ndead)
		return;
	vd_read_removable(rel, &removable);
	parent = palloc_array(int, list.count);
	reclaim = palloc_array(bool, list.count);
	component_dead = palloc_array(bool, list.count);
	for (int i = 0; i < list.count; i++)
	{
		parent[i] = i;
		reclaim[i] = vd_file_all_dead(&removable, &list.files[i]);
		component_dead[i] = true;
	}

	/* Retain an entire connected component of files if any member still
	 * contains a potentially visible row. Index entries refer to HOT
	 * roots and need every link through to the visible successor. */
	for (int i = 0; i < list.nhot; i++)
	{
		int from = vd_file_index(&list, list.hot[i].row);
		int to = vd_file_index(&list, list.hot[i].successor);

		if (from < 0 || to < 0)
			elog(ERROR, "missing file in DuckDB HOT chain");
		parent[file_component(parent, from)] = file_component(parent, to);
	}
	for (int i = 0; i < list.count; i++)
		if (!reclaim[i])
			component_dead[file_component(parent, i)] = false;
	for (int i = 0; i < list.count; i++)
	{
		reclaim[i] = component_dead[file_component(parent, i)];
		any |= reclaim[i];
	}

	/* The writer lock and vacuum horizon protect row visibility. Exclude
	 * active table users during metadata removal and commit-time unlink,
	 * without waiting for readers to finish. Older snapshots that have
	 * yet to open the table can see these files only as wholly dead. */
	if (!any || !ConditionalLockRelation(rel, AccessExclusiveLock))
		return;

	/* Preserve the TID high-water mark if the tail of an unindexed
	 * table is removed. Indexed tables already reserve this space. */
	if (reclaim[list.count - 1])
		vd_reserve_blocks(rel, (list.end + MaxHeapTuplesPerPage - 1) / MaxHeapTuplesPerPage);

	cat = manifest(rel->rd_rel->relpersistence, RowExclusiveLock);
	scan = scan_manifest(cat, rel, SnapshotSelf);
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		bool isnull;
		int64 first = DatumGetInt64(heap_getattr(tuple, 3, RelationGetDescr(cat), &isnull));
		int file = vd_file_index(&list, first);

		CHECK_FOR_INTERRUPTS();
		if (file >= 0 && reclaim[file])
		{
			schedule_delete(rel->rd_locator, rel->rd_backend, list.files[file].id, true);
			CatalogTupleDelete(cat, &tuple->t_self);
		}
	}
	systable_endscan(scan);
	table_close(cat, RowExclusiveLock);
	vd_clear_reclaimed_deleted(rel, &list, reclaim);
}

/* Flush may run under a later command id, e.g. in an AFTER trigger. */
static void
publish(Writer *w, int64 bytes)
{
	Relation	cat = manifest(w->persistence, RowExclusiveLock);
	Relation	index = index_open(RelationGetPrimaryKeyIndex(cat, false), RowExclusiveLock);
	Datum		values[7];
	Datum		index_values[4];
	bool		nulls[7] = {false};
	HeapTuple	tuple;

	values[0] = ObjectIdGetDatum(w->locator.spcOid);
	values[1] = ObjectIdGetDatum(w->locator.relNumber);
	values[2] = Int64GetDatum(w->file.first);
	values[3] = Int64GetDatum(w->file.rows);
	values[4] = Int64GetDatum(bytes);
	values[5] = Int64GetDatum(w->file.id);
	values[6] = Int32GetDatum(w->backend);
	index_values[0] = values[0];
	index_values[1] = values[1];
	if (RelationGetDescr(cat)->natts == 7)
	{
		index_values[2] = values[6];
		index_values[3] = values[2];
	}
	else
		index_values[2] = values[2];
	tuple = heap_form_tuple(RelationGetDescr(cat), values, nulls);
	heap_insert(cat, tuple, w->cid, 0, NULL);
	(void) GetCurrentCommandId(true);
	index_insert(index, index_values, nulls, &tuple->t_self, cat, UNIQUE_CHECK_YES, false,
				 BuildIndexInfo(index));
	index_close(index, RowExclusiveLock);
	table_close(cat, RowExclusiveLock);
}

static void
discard(Writer *w)
{
	Writer	  **link = &writers;

	while (*link != w)
		link = &(*link)->next;
	*link = w->next;
	vd_destroy(w->db);
	MemoryContextDelete(w->context);
}

static void
write_chunk(Writer *w)
{
	if (!w->buffered)
		return;
	for (int i = 0; i < w->natts; i++)
		if (w->widths[i] < 0)
			w->cols[i].bytes = w->strings[i].data;
	vd_check(vd_append(w->db, w->buffered, w->cols));
	for (int i = 0; i < w->natts; i++)
	{
		memset((void *) w->cols[i].valid, 0xff, VD_VECTOR / 8);
		if (w->widths[i] < 0)
			resetStringInfo(&w->strings[i]);
	}
	w->buffered = 0;
}

static void
flush_writer(Writer *w)
{
	struct stat st;
	char	   *dir;

	write_chunk(w);
	vd_check(vd_finish(w->db));
	vd_destroy(w->db);
	w->db = NULL;
	if (stat(w->path, &st) != 0)
		ereport(ERROR, (errcode_for_file_access(), errmsg("could not stat \"%s\": %m", w->path)));
	fsync_fname(w->path, false);
	dir = pstrdup(w->path);
	get_parent_directory(dir);
	fsync_fname(dir, true);
	publish(w, st.st_size);
	discard(w);
}

BlockNumber
vd_reserved_blocks(Relation rel)
{
	SMgrRelation smgr = RelationGetSmgr(rel);

	return smgrexists(smgr, MAIN_FORKNUM) ? smgrnblocks(smgr, MAIN_FORKNUM) : 0;
}

void
vd_reserve_blocks(Relation rel, BlockNumber blocks)
{
	SMgrRelation smgr = RelationGetSmgr(rel);
	BlockNumber old = vd_reserved_blocks(rel);

	if (!smgrexists(smgr, MAIN_FORKNUM))
	{
		/* Tables created by version 1.0 had no PostgreSQL fork. */
		RelationCreateStorage(rel->rd_locator, rel->rd_rel->relpersistence, true);
		smgr = RelationGetSmgr(rel);
	}
	if (blocks > old)
	{
		while (old < blocks)
		{
			int n = Min(blocks - old, (BlockNumber) INT_MAX);

			smgrzeroextend(smgr, MAIN_FORKNUM, old, n, false);
			old += n;
		}
		if (rel->rd_rel->relpersistence == RELPERSISTENCE_PERMANENT)
			smgrimmedsync(smgr, MAIN_FORKNUM);
	}
}

static void
reserve_rows(Relation rel, Writer *w, int64 n)
{
	int64 first = w->file.first + w->file.rows;
	int64 end = first + n;

	if (end > (int64) MaxBlockNumber * MaxHeapTuplesPerPage)
		ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("too many DuckDB rows")));
	if (w->reserve)
		vd_reserve_blocks(rel, (end + MaxHeapTuplesPerPage - 1) / MaxHeapTuplesPerPage);
	/* A serializable TID lookup can lock an unallocated coordinate.
	 * Check every new TID (and its logical page) before publishing rows,
	 * for both ordinary and vectorized appends. */
	if (IsolationIsSerializable())
		for (int64 row = first; row < end; row++)
		{
			ItemPointerData tid;

			vd_tid(&tid, row);
			CheckForSerializableConflictIn(rel, &tid, ItemPointerGetBlockNumber(&tid));
		}
}

void
vd_check_write_context(void)
{
	/* Index operators can invoke SQL while their index AM holds a buffer
	 * content lock (which holds off interrupts). Only HOT replacements
	 * can proceed without inserting index entries and potentially locking
	 * that buffer recursively. */
	if (InterruptHoldoffCount != 0)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("cannot modify a vexec_duckdb table while interrupts are held"),
						errdetail("An index operator may be executing with a buffer content lock held.")));
}

#define VD_WRITER_LOCK 3
#define VD_ROW_LOCK 4
#define VD_LEGACY_LOCK_MAGIC 0x5644434bU

/* A server restart can leave prepared transactions with the old advisory
 * lock tags. All new backends use the object namespace, so legacy holders
 * can only disappear. Check their compatibility before acquiring a new
 * lock, without retaining a legacy lock in the new transaction. */
static bool
legacy_lock_compatible(Relation rel, int kind, LOCKMODE mode, bool wait)
{
	static bool checked;
	static bool legacy_prepared;
	LOCKTAG tag;

	if (!checked)
	{
		LockData *data = GetLockStatusData();

		for (int i = 0; i < data->nelements; i++)
		{
			LockInstanceData *lock = &data->locks[i];
			LOCKTAG *old = &lock->locktag;

			if (lock->pid == 0 && lock->holdMask &&
				old->locktag_type == LOCKTAG_ADVISORY &&
				old->locktag_field1 == MyDatabaseId &&
				old->locktag_field3 == VD_LEGACY_LOCK_MAGIC &&
				(old->locktag_field4 == VD_WRITER_LOCK || old->locktag_field4 == VD_ROW_LOCK))
			{
				legacy_prepared = true;
				break;
			}
		}
		pfree(data->locks);
		pfree(data);
		checked = true;
	}
	if (!legacy_prepared)
		return true;
	SET_LOCKTAG_ADVISORY(tag, rel->rd_lockInfo.lockRelId.dbId, RelationGetRelid(rel),
						 VD_LEGACY_LOCK_MAGIC, kind);
	if (LockAcquire(&tag, mode, false, !wait) == LOCKACQUIRE_NOT_AVAIL)
		return false;
	LockRelease(&tag, mode, false);
	return true;
}

/* The access method OID provides a database-local private object-lock
 * namespace. Relation locks remain independent, allowing concurrent
 * index builds to coexist with writers. */
static void
storage_locktag(Oid dbid, Oid amoid, Oid relid, int kind, LOCKTAG *tag)
{
	SET_LOCKTAG_OBJECT(*tag, dbid, amoid, relid, kind);
}

bool
vd_lock_writer(Relation rel, bool wait)
{
	LOCKTAG tag;
	Oid oid = RelationGetRelid(rel);

	if (!legacy_lock_compatible(rel, VD_WRITER_LOCK, ExclusiveLock, wait))
		return false;
	storage_locktag(rel->rd_lockInfo.lockRelId.dbId, rel->rd_rel->relam,
					oid, VD_WRITER_LOCK, &tag);
	if (LockAcquire(&tag, ExclusiveLock, false, !wait) == LOCKACQUIRE_NOT_AVAIL)
		return false;
	if (!list_member_oid(writer_locks, oid))
	{
		MemoryContext old = MemoryContextSwitchTo(TopTransactionContext);

		writer_locks = lappend_oid(writer_locks, oid);
		MemoryContextSwitchTo(old);
	}
	return true;
}

void
vd_unlock_writer(Relation rel)
{
	LOCKTAG tag;

	storage_locktag(rel->rd_lockInfo.lockRelId.dbId, rel->rd_rel->relam,
					RelationGetRelid(rel), VD_WRITER_LOCK, &tag);
	LockRelease(&tag, ExclusiveLock, false);
}

/* A reserved TID with no manifest entry can never be reused. Test
 * current visibility under the writer lock, without publishing a pending
 * append or waiting for a concurrent or prepared writer. */
bool
vd_aborted_index_tid(Relation rel, ItemPointer tid)
{
	int64 row = vd_rowid(tid);
	bool dead = false;
	MemoryContext context;
	MemoryContext old;

	if (row < 0 || !vd_lock_writer(rel, false))
		return false;
	if (row >= (int64) vd_reserved_blocks(rel) * MaxHeapTuplesPerPage)
		goto done;
	for (Writer *w = writers; w; w = w->next)
		if (w->relid == RelationGetRelid(rel))
			goto done;
	context = AllocSetContextCreate(CurrentMemoryContext, "DuckDB dead index TID",
									ALLOCSET_SMALL_SIZES);
	old = MemoryContextSwitchTo(context);
	{
		VDList list = read_manifest(rel, SnapshotSelf, false);

		dead = !vd_list_contains(&list, tid);
	}
	MemoryContextSwitchTo(old);
	MemoryContextDelete(context);
done:
	vd_unlock_writer(rel);
	return dead;
}

/* Keep mutation and row-lock conflicts separate from allocation of new
 * TIDs. This is still a coarse, relation-wide lock, but compatible row
 * locks (including prepared transactions) can coexist. */
bool
vd_lock_rows(Relation rel, LockTupleMode mode, bool wait)
{
	static const LOCKMODE modes[] = {AccessShareLock, RowShareLock,
		ExclusiveLock, AccessExclusiveLock};
	LOCKTAG tag;

	if (!legacy_lock_compatible(rel, VD_ROW_LOCK, modes[mode], wait))
		return false;
	storage_locktag(rel->rd_lockInfo.lockRelId.dbId, rel->rd_rel->relam,
					RelationGetRelid(rel), VD_ROW_LOCK, &tag);
	return LockAcquire(&tag, modes[mode], false, !wait) != LOCKACQUIRE_NOT_AVAIL;
}

static VDRowLockKey
row_lock_key(Relation rel, ItemPointer tid)
{
	VDRowLockKey key = {0};

	key.locator = vd_metadata_locator(rel);
	key.backend = rel->rd_backend;
	key.row = vd_rowid(tid);
	return key;
}

TransactionId
vd_row_lock_owner(Relation rel, ItemPointer tid)
{
	VDRowLockKey key;
	VDRowLock *entry;

	if (!row_locks)
		return InvalidTransactionId;
	key = row_lock_key(rel, tid);
	entry = hash_search(row_locks, &key, HASH_FIND, NULL);
	return entry ? entry->xid : InvalidTransactionId;
}

void
vd_remember_row_lock(Relation rel, ItemPointer tid)
{
	VDRowLockKey key = row_lock_key(rel, tid);
	VDRowLock *entry;
	bool found;

	if (!row_locks)
	{
		HASHCTL ctl = {0};

		ctl.keysize = sizeof(VDRowLockKey);
		ctl.entrysize = sizeof(VDRowLock);
		ctl.hcxt = TopTransactionContext;
		row_locks = hash_create("vexec_duckdb row locks", 32, &ctl,
							   HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}
	entry = hash_search(row_locks, &key, HASH_ENTER, &found);
	if (!found)
	{
		entry->xid = GetCurrentTransactionId();
		entry->subid = GetCurrentSubTransactionId();
	}
}

void
vd_forget_row_locks(Relation rel)
{
	HASH_SEQ_STATUS seq;
	VDRowLock *entry;
	RelFileLocator locator;

	if (!row_locks)
		return;
	locator = vd_metadata_locator(rel);
	hash_seq_init(&seq, row_locks);
	while ((entry = hash_seq_search(&seq)) != NULL)
		if (RelFileLocatorEquals(entry->key.locator, locator) &&
			entry->key.backend == rel->rd_backend)
			hash_search(row_locks, &entry->key, HASH_REMOVE, NULL);
}

static Writer *
writer_for(Relation rel, CommandId cid, bool hot)
{
	MemoryContext context;
	MemoryContext old;
	Writer	   *w;
	TupleDesc	desc = RelationGetDescr(rel);
	VDType	   *types;
	VDList		list;

	if (!hot)
		vd_check_write_context();
	for (w = writers; w; w = w->next)
		if (w->relid == RelationGetRelid(rel))
		{
			if (w->subid != GetCurrentSubTransactionId())
				ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
								errmsg("nested append to an active vexec_duckdb writer")));
			if (w->cid == cid)
				return w;
			flush_writer(w);
			break;
		}
	vd_lock_writer(rel, true);
	CheckForSerializableConflictIn(rel, NULL, InvalidBlockNumber);
	context = AllocSetContextCreate(TopTransactionContext, "vexec_duckdb writer",
									ALLOCSET_DEFAULT_SIZES);
	old = MemoryContextSwitchTo(context);
	list = read_manifest(rel, SnapshotSelf, false);
	w = palloc0(sizeof(Writer));
	w->context = context;
	w->next = writers;
	writers = w;
	w->relid = RelationGetRelid(rel);
	w->locator = vd_metadata_locator(rel);
	w->backend = rel->rd_backend;
	w->persistence = rel->rd_rel->relpersistence;
	w->cid = cid;
	w->subid = GetCurrentSubTransactionId();
	w->reserve = rel->rd_rel->relhasindex || vd_reserved_blocks(rel) > 0;
	w->file.first = list.end;
	if (w->reserve)
		w->file.first = Max(list.end, (int64) vd_reserved_blocks(rel) * MaxHeapTuplesPerPage);
	if (!pg_strong_random(&w->file.id, sizeof(w->file.id)))
		elog(ERROR, "could not allocate DuckDB file id");
	w->path = vd_path(rel, w->file.id);
	if (access(w->path, F_OK) == 0 || errno != ENOENT)
		elog(ERROR, "DuckDB file path is not available");
	schedule_delete(rel->rd_locator, rel->rd_backend, w->file.id, false);
	w->natts = desc->natts;
	w->cols = palloc0_array(VDColumn, w->natts);
	w->widths = palloc_array(int, w->natts);
	w->strings = palloc0_array(StringInfoData, w->natts);
	w->send = palloc0_array(FmgrInfo, w->natts);
	types = palloc_array(VDType, w->natts);
	for (int i = 0; i < w->natts; i++)
	{
		Form_pg_attribute a = TupleDescAttr(desc, i);
		int			width = a->attisdropped ? -1 : a->attlen;
		VDColumn   *col = &w->cols[i];

		/* Keep attribute-number positions stable, even for attributes that
		 * have no physical datum. The placeholder is always NULL. */
		types[i] = vd_stored_attribute(a) ? vd_type(a) : VD_BLOB;
		if (types[i] == VD_BLOB)
			width = -1;
		if (vd_binary(types[i]))
		{
			Oid			send;
			bool		varlena;

			getTypeBinaryOutputInfo(getBaseType(a->atttypid), &send, &varlena);
			fmgr_info(send, &w->send[i]);
		}
		w->widths[i] = width;
		col->valid = palloc(VD_VECTOR / 8);
		memset((void *) col->valid, 0xff, VD_VECTOR / 8);
		if (width < 0)
		{
			initStringInfo(&w->strings[i]);
			col->data = palloc0_array(int32, VD_VECTOR + 1);
		}
		else
			col->data = palloc0(width * VD_VECTOR);
	}
	vd_check(vd_create(&w->db, w->path, w->natts, types));
	MemoryContextSwitchTo(old);
	return w;
}

static void
append_binary(Writer *w, int i, Datum value)
{
	bytea	   *wire = SendFunctionCall(&w->send[i], value);

	appendBinaryStringInfo(&w->strings[i], VARDATA(wire), VARSIZE(wire) - VARHDRSZ);
	pfree(wire);
}

static void
append_fixed_blob(StringInfo buf, Form_pg_attribute a, Datum value)
{
	if (a->attbyval)
	{
		Datum bytes;

		store_att_byval(&bytes, value, a->attlen);
		appendBinaryStringInfo(buf, (char *) &bytes, a->attlen);
	}
	else
		appendBinaryStringInfo(buf, DatumGetPointer(value), a->attlen);
}

static void
append_slot(Writer *w, TupleTableSlot *slot)
{
	int			row = w->buffered;
	TransactionId xid;

	slot_getallattrs(slot);
	for (int i = 0; i < w->natts; i++)
	{
		VDColumn   *col = &w->cols[i];
		Form_pg_attribute a = TupleDescAttr(slot->tts_tupleDescriptor, i);
		int			width = w->widths[i];
		Datum		value = slot->tts_values[i];

		if (!vd_stored_attribute(a) || slot->tts_isnull[i])
			((uint64 *) col->valid)[row / 64] &= ~(UINT64CONST(1) << (row % 64));
		else if (OidIsValid(w->send[i].fn_oid))
			append_binary(w, i, value);
		else if (width < 0 && a->attlen > 0)
			append_fixed_blob(&w->strings[i], a, value);
		else if (width < 0)
		{
			struct varlena *vl = PG_DETOAST_DATUM_PACKED(value);

			appendBinaryStringInfo(&w->strings[i], VARDATA_ANY(vl), VARSIZE_ANY_EXHDR(vl));
			if ((Pointer) vl != DatumGetPointer(value))
				pfree(vl);
		}
		else
			store_att_byval((char *) col->data + row * width, value, width);
		if (width < 0)
			((int32 *) col->data)[row + 1] = w->strings[i].len;
	}
	vd_tid(&slot->tts_tid, w->file.first + w->file.rows++);
	xid = GetCurrentTransactionId();
	vd_slot_writer(slot, xid, xid, w->cid);
	if (++w->buffered == VD_VECTOR)
		write_chunk(w);
}

void
vd_multi_insert(Relation rel, TupleTableSlot **slots, int n, CommandId cid, uint32 options,
				BulkInsertStateData *bistate)
{
	Writer	   *w;

	if (n <= 0)
		return;
	w = writer_for(rel, cid, false);
	reserve_rows(rel, w, n);
	for (int i = 0; i < n; i++)
		append_slot(w, slots[i]);
	pgstat_count_heap_insert(rel, n);
}

void
vd_insert_replacement(Relation rel, TupleTableSlot *slot, CommandId cid, bool hot)
{
	Writer *w = writer_for(rel, cid, hot);

	reserve_rows(rel, w, 1);
	append_slot(w, slot);
}

void
vd_insert(Relation rel, TupleTableSlot *slot, CommandId cid, uint32 options, BulkInsertStateData *bistate)
{
	vd_multi_insert(rel, &slot, 1, cid, options, bistate);
}

void
vd_bulk_end(Relation rel, uint32 options)
{
	for (Writer *w = writers; w; w = w->next)
		if (w->relid == RelationGetRelid(rel) && w->subid == GetCurrentSubTransactionId())
		{
			flush_writer(w);
			break;
		}
}

void
vd_truncate(Relation rel)
{
	vd_bulk_end(rel, 0);
	read_manifest(rel, SnapshotSelf, true);
	vd_clear_deleted(rel);
}

/* Core holds AccessExclusiveLock and will publish the new pg_class
 * locator after this callback. Preserve all versions, file IDs, and TIDs,
 * including versions that are visible only to an older snapshot. */
void
vd_copy_data(Relation rel, const RelFileLocator *loc)
{
	Relation cat = location_catalog(RowExclusiveLock, true);
	RelFileLocator key = vd_metadata_locator(rel);
	ProcNumber backend = rel->rd_backend;
	char persistence = rel->rd_rel->relpersistence;
	HeapTuple old_location;
	SMgrRelation dest;
	VDList list;
	char *dir;

	vd_bulk_end(rel, 0);
	list = read_manifest(rel, SnapshotSelf, false);
	dest = RelationCreateStorage(*loc, persistence, true);
	if (smgrexists(RelationGetSmgr(rel), MAIN_FORKNUM))
		RelationCopyStorage(RelationGetSmgr(rel), dest, MAIN_FORKNUM, persistence);
	if (persistence == RELPERSISTENCE_UNLOGGED)
	{
		smgrcreate(dest, INIT_FORKNUM, false);
		log_smgrcreate(loc, INIT_FORKNUM);
	}
	smgrclose(dest);
	for (int i = 0; i < list.count; i++)
	{
		char *source = vd_path(rel, list.files[i].id);
		char *target = file_path(*loc, backend, list.files[i].id);

		CHECK_FOR_INTERRUPTS();
		if (access(target, F_OK) == 0 || errno != ENOENT)
			elog(ERROR, "DuckDB file path is not available: %s", target);
		schedule_delete(*loc, backend, list.files[i].id, false);
		copy_file(source, target);
		fsync_fname(target, false);
		schedule_delete(rel->rd_locator, backend, list.files[i].id, true);
		pfree(source);
		pfree(target);
	}
	dir = GetDatabasePath(MyDatabaseId, loc->spcOid);
	fsync_fname(dir, true);
	pfree(dir);
	old_location = find_location(cat, rel->rd_locator, backend, false);
	if (HeapTupleIsValid(old_location))
	{
		CatalogTupleDelete(cat, &old_location->t_self);
		heap_freetuple(old_location);
	}
	insert_location(cat, *loc, backend, key);
	table_close(cat, RowExclusiveLock);
	RelationDropStorage(rel);
}

static void
on_access(ObjectAccessType access, Oid classid, Oid objid, int subid, void *arg)
{
	if (previous_access)
		previous_access(access, classid, objid, subid, arg);
	if (classid == RelationRelationId &&
		(access == OAT_DROP && subid == 0))
	{
		Relation	rel = RelationIdGetRelation(objid);

		if (RelationIsValid(rel))
		{
			if (rel->rd_tableam == &vd_am && rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
			{
				vd_truncate(rel);
				vd_forget_location(rel);
			}
			RelationClose(rel);
		}
	}
}

static void
observe_drops(void)
{
	if (!observing_ddl)
	{
		previous_access = object_access_hook;
		object_access_hook = on_access;
		observing_ddl = true;
	}
}

static void
stop_observing_drops(void)
{
	if (object_access_hook == on_access)
	{
		object_access_hook = previous_access;
		observing_ddl = false;
	}
}

static void
prepare_temp_exit(int code, Datum arg)
{
	observe_drops();
}

/*
 * PostgreSQL registers its namespace exit callback late in the transaction
 * that first creates the temporary namespace. Register ours at the next
 * command so it runs first (exit callbacks are LIFO). Until then keep the
 * hook installed so an immediate disconnect also cleans up the files.
 */
static void
register_temp_exit(void)
{
	if (!temp_exit_pending)
		return;
	before_shmem_exit(prepare_temp_exit, (Datum) 0);
	temp_exit_registered = true;
	temp_exit_pending = false;
	if (!observing_utility)
		stop_observing_drops();
}

static PlannedStmt *
on_plan(Query *parse, const char *query, int options, ParamListInfo params,
		ExplainState *es)
{
	register_temp_exit();
	if (!prepared_cleanup_checked)
		cleanup_prepared_journals();
	if (previous_planner)
		return previous_planner(parse, query, options, params, es);
	return standard_planner(parse, query, options, params, es);
}

void
vd_temp_cleanup_hook(void)
{
	Relation cat = manifest(RELPERSISTENCE_TEMP, AccessShareLock);

	if (RelationGetDescr(cat)->natts != 7)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("temporary vexec_duckdb tables require extension version 1.1")));
	table_close(cat, AccessShareLock);
	temporary_seen = true;
}

void
vd_check_unlogged(void)
{
	Relation cat = manifest(RELPERSISTENCE_UNLOGGED, AccessShareLock);

	table_close(cat, AccessShareLock);
}

/* Observe cascading drops during DDL. A permanent
 * object-access hook would disable vexec optimizations for unrelated tables.
 * A nested utility or a plugin installed during DDL can wrap this hook. */
static void
on_utility(PlannedStmt *pstmt, const char *query, bool read_only,
		   ProcessUtilityContext context, ParamListInfo params, QueryEnvironment *env,
		   DestReceiver *dest, QueryCompletion *qc)
{
	Node	   *stmt = pstmt->utilityStmt;
	bool		install;
	bool		previous_observing_utility = observing_utility;

	register_temp_exit();
	if (!prepared_cleanup_checked)
		cleanup_prepared_journals();
	observing_utility = previous_observing_utility ||
		(IsA(stmt, DropStmt) || IsA(stmt, DropOwnedStmt) ||
		 IsA(stmt, AlterTableStmt) || IsA(stmt, RefreshMatViewStmt) ||
		 IsA(stmt, DiscardStmt) || IsA(stmt, RepackStmt) || IsA(stmt, VacuumStmt) ||
		 (IsA(stmt, CreateStmt) &&
		  ((CreateStmt *) stmt)->relation->relpersistence == RELPERSISTENCE_TEMP) ||
		 (IsA(stmt, CreateTableAsStmt) &&
		  ((CreateTableAsStmt *) stmt)->into->rel->relpersistence == RELPERSISTENCE_TEMP));
	install = observing_utility && !observing_ddl;
	if (install)
		observe_drops();
	PG_TRY();
	{
		if (previous_utility)
			previous_utility(pstmt, query, read_only, context, params, env, dest, qc);
		else
			standard_ProcessUtility(pstmt, query, read_only, context, params, env, dest, qc);
		if (IsA(stmt, TransactionStmt))
		{
			TransactionStmtKind kind = ((TransactionStmt *) stmt)->kind;

			if (kind == TRANS_STMT_COMMIT_PREPARED || kind == TRANS_STMT_ROLLBACK_PREPARED)
				cleanup_prepared_journals();
		}
		if (IsA(stmt, AlterTableStmt))
		{
			Oid oid = RangeVarGetRelid(((AlterTableStmt *) stmt)->relation, NoLock, true);

			if (OidIsValid(oid))
			{
				Relation rel = RelationIdGetRelation(oid);

				if (RelationIsValid(rel))
				{
					if (rel->rd_tableam == &vd_am)
						for (int i = 0; i < RelationGetDescr(rel)->natts; i++)
							(void) vd_type(TupleDescAttr(RelationGetDescr(rel), i));
					RelationClose(rel);
				}
			}
		}
	}
	PG_FINALLY();
	{
		observing_utility = previous_observing_utility;
		if (install && !temp_exit_pending)
			stop_observing_drops();
	}
	PG_END_TRY();
}

static void
flush_all(SubTransactionId subid)
{
	Writer	   *next;

	for (Writer *w = writers; w; w = next)
	{
		next = w->next;
		if (w->subid == subid)
			flush_writer(w);
	}
}

static void
on_finish(QueryDesc *query)
{
	if (previous_finish)
		previous_finish(query);
	else
		standard_ExecutorFinish(query);
	if (writers)
		flush_all(GetCurrentSubTransactionId());
}

/* A prepared append must not allow another writer to reuse its invisible
 * row IDs. Persist the reservation before releasing the allocator lock
 * on an unindexed table. Mutations retain their separate row lock.
 * Indexed tables retain the allocator lock until resolution because
 * uniqueness probes currently require a serialized, live manifest. */
static void
prepare_writer_locks(void)
{
	Oid amoid = get_table_am_oid("vexec_duckdb", true);

	if (!OidIsValid(amoid))
		return;
	foreach_oid(oid, writer_locks)
	{
		Relation rel;
		LOCKTAG tag;

		/* Rolled-back or completed rewrites can leave obsolete relation
		 * OIDs in the transaction's writer list. Check the lock and catalog
		 * before reopening a relation that may no longer exist. */
		storage_locktag(MyDatabaseId, amoid, oid, VD_WRITER_LOCK, &tag);
		if (!LockHeldByMe(&tag, ExclusiveLock, false) ||
			!SearchSysCacheExists1(RELOID, ObjectIdGetDatum(oid)))
			continue;
		rel = RelationIdGetRelation(oid);
		if (!RelationIsValid(rel))
			continue;
		if (rel->rd_tableam == &vd_am && !rel->rd_rel->relhasindex)
		{
			VDList list = read_manifest(rel, SnapshotSelf, false);

			vd_reserve_blocks(rel, (list.end + MaxHeapTuplesPerPage - 1) / MaxHeapTuplesPerPage);
			while (LockHeldByMe(&tag, ExclusiveLock, false))
				vd_unlock_writer(rel);
		}
		RelationClose(rel);
	}
}

static void
on_xact(XactEvent event, void *arg)
{
	bool clean = true;

	if (event == XACT_EVENT_PRE_PREPARE)
	{
		if (writers)
			flush_all(GetCurrentSubTransactionId());
		if (pending)
			write_prepared_journal();
		prepare_writer_locks();
	}
	if (event == XACT_EVENT_PREPARE)
	{
		/* The new transaction owner (possibly another backend after a
		 * restart) will finish cleanup using the durable journal. */
		pending = NULL;
		prepared_journal = NULL;
		writer_locks = NIL;
		row_locks = NULL;
		return;
	}
	if (event == XACT_EVENT_PRE_COMMIT)
	{
		if (writers)
			flush_all(GetCurrentSubTransactionId());
		if (temporary_seen)
			observe_drops(); /* ON COMMIT DROP follows this callback. */
	}
	if (event != XACT_EVENT_COMMIT && event != XACT_EVENT_ABORT)
		return;
	while (writers)
		discard(writers);
	for (Pending *p = pending; p; p = p->next)
		if (p->on_commit == (event == XACT_EVENT_COMMIT))
		{
			if (prepared_journal)
			{
				if (!cleanup_prepared_file(p))
					clean = false;
			}
			else
				cleanup_file(p);
		}
	if (prepared_journal)
	{
		char *temporary = psprintf("%s.tmp", prepared_journal);

		if (unlink(temporary) < 0 && errno != ENOENT)
			elog(WARNING, "could not remove DuckDB prepare journal \"%s\": %m", temporary);
		pfree(temporary);
		if (clean)
			remove_prepared_journal(prepared_journal);
		prepared_journal = NULL;
	}
	pending = NULL;
	writer_locks = NIL;
	row_locks = NULL;
	if (temporary_seen)
	{
		Oid temp_namespace;
		Oid temp_toast_namespace;

		GetTempNamespaceState(&temp_namespace, &temp_toast_namespace);
		if (event == XACT_EVENT_COMMIT && !temp_exit_registered &&
			OidIsValid(temp_namespace))
			temp_exit_pending = true;
		/* VACUUM FULL and CLUSTER may commit between individual tables.
		 * Keep the drop observer until the enclosing utility returns. */
		if (!temp_exit_pending && !observing_utility)
			stop_observing_drops();
	}
}

static void
on_subxact(SubXactEvent event, SubTransactionId id, SubTransactionId parent, void *arg)
{
	if (event == SUBXACT_EVENT_PRE_COMMIT_SUB)
		flush_all(id);
	if (event == SUBXACT_EVENT_ABORT_SUB)
	{
		Writer	   *next;

		for (Writer *w = writers; w; w = next)
		{
			next = w->next;
			if (w->subid == id)
				discard(w);
		}
	}
	if (event == SUBXACT_EVENT_COMMIT_SUB || event == SUBXACT_EVENT_ABORT_SUB)
	{
		Pending   **link = &pending;

		if (row_locks)
		{
			HASH_SEQ_STATUS seq;
			VDRowLock *entry;

			hash_seq_init(&seq, row_locks);
			while ((entry = hash_seq_search(&seq)) != NULL)
				if (entry->subid == id)
				{
					if (event == SUBXACT_EVENT_ABORT_SUB)
						hash_search(row_locks, &entry->key, HASH_REMOVE, NULL);
					else
						entry->subid = parent;
				}
		}
		while (*link)
		{
			Pending    *p = *link;

			if (p->subid == id)
			{
				if (event == SUBXACT_EVENT_ABORT_SUB)
				{
					if (!p->on_commit)
						cleanup_file(p);
					*link = p->next;
					continue;
				}
				p->subid = parent;
			}
			link = &p->next;
		}
	}
}

/* VecInsert supplies the same layouts as vd_append. Slice at vector
 * boundaries so validity words and string offsets need no repacking. */
typedef struct VDSink
{
	Relation	rel;
	CommandId	cid;
	VDColumn   *cols;
} VDSink;

static bool
sink_supports(Relation rel, AttrNumber att, VexecSinkLayout *layout)
{
	Form_pg_attribute a = TupleDescAttr(RelationGetDescr(rel), att - 1);
	VDType type;

	if (a->attisdropped)
		return false;
	memset(layout, 0, sizeof(*layout));
	type = vd_type(a);
	if (vd_binary(type))
		layout->layout = VEXEC_DATUM;
	else if (a->attlen < 0)
		layout->layout = VEXEC_OFFSETS;
	else
	{
		layout->layout = type == VD_BOOL ? VEXEC_BYTE_BOOL : VEXEC_FIXED;
		layout->width = layout->stride = a->attlen;
	}
	return true;
}

static void *
sink_begin(Relation rel, const VexecSinkSpec *spec)
{
	VDSink	   *sink = palloc(sizeof(VDSink));

	sink->rel = rel;
	sink->cid = spec->cid;
	sink->cols = palloc0_array(VDColumn, spec->natts);
	return sink;
}

static void
sink_put(void *state, VexecSinkBatch *batch)
{
	VDSink	   *sink = state;
	Writer	   *w;
	int64		first;

	if (!batch->nrows)
		return;
	w = writer_for(sink->rel, sink->cid, false);
	first = w->file.first + w->file.rows;
	reserve_rows(sink->rel, w, batch->nrows);
	write_chunk(w);
	for (int off = 0; off < batch->nrows; off += VD_VECTOR)
	{
		int			n = Min(VD_VECTOR, batch->nrows - off);

		for (int i = 0; i < w->natts; i++)
		{
			const VexecColumn *src = &batch->columns[i];
			VDColumn   *dst = &sink->cols[i];
			Form_pg_attribute a = TupleDescAttr(RelationGetDescr(sink->rel), i);

			dst->valid = src->validity ? src->validity + off / 64 : NULL;
			if (!vd_stored_attribute(a))
			{
				static const uint64 empty[VD_VECTOR / 64] = {0};

				dst->valid = empty;
				dst->data = w->cols[i].data;
				dst->bytes = "";
			}
			else if (OidIsValid(w->send[i].fn_oid) || (w->widths[i] < 0 && a->attlen > 0))
			{
				int32	   *offsets = (int32 *) w->cols[i].data;

				resetStringInfo(&w->strings[i]);
				for (int j = 0; j < n; j++)
				{
					if (!dst->valid || (dst->valid[j / 64] & (UINT64CONST(1) << (j % 64))))
					{
						if (OidIsValid(w->send[i].fn_oid))
							append_binary(w, i, ((const Datum *) src->values)[off + j]);
						else
							appendBinaryStringInfo(&w->strings[i], (const char *) src->values +
												   (Size) (off + j) * src->stride, a->attlen);
					}
					offsets[j + 1] = w->strings[i].len;
				}
				dst->data = offsets;
				dst->bytes = w->strings[i].data;
			}
			else if (w->widths[i] < 0)
			{
				dst->data = (const int32 *) src->values + off;
				dst->bytes = src->buffers[0] ? src->buffers[0] : "";
			}
			else
				dst->data = (const char *) src->values + off * w->widths[i];
		}
		vd_check(vd_append(w->db, n, sink->cols));
		for (int i = 0; i < w->natts; i++)
			if (w->widths[i] < 0)
				resetStringInfo(&w->strings[i]);
	}
	if (batch->tids)
		for (int i = 0; i < batch->nrows; i++)
			vd_tid(&batch->tids[i], first + i);
	w->file.rows += batch->nrows;
	pgstat_count_heap_insert(sink->rel, batch->nrows);
}

static void
sink_end(void *state)
{
	VDSink	   *sink = state;

	vd_bulk_end(sink->rel, 0);
}

void
vd_storage_init(void)
{
	static const VexecSinkRoutine sink = {
		.size = sizeof(VexecSinkRoutine),
		.minor = VEXEC_SINK_MINOR,
		.name = "vexec_duckdb",
		.am = &vd_am,
		.supports = sink_supports,
		.begin = sink_begin,
		.put = sink_put,
		.end = sink_end
	};

	vexec_register_sink(&sink);
	previous_planner = planner_hook;
	planner_hook = on_plan;
	previous_utility = ProcessUtility_hook;
	ProcessUtility_hook = on_utility;
	previous_finish = ExecutorFinish_hook;
	ExecutorFinish_hook = on_finish;
	RegisterXactCallback(on_xact, NULL);
	RegisterSubXactCallback(on_subxact, NULL);
}
