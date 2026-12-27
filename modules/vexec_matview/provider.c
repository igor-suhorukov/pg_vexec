/* SPDX-License-Identifier: Apache-2.0 */
/* External providers use an identity tied to the scan, independent of DML
 * barriers. Recheck at executor startup for prepared statements. */
#include "postgres.h"

#include "access/genam.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/pg_inherits.h"
#include "commands/matview.h"
#include "common/int.h"
#include "foreign/foreign.h"
#include "utils/syscache.h"
#include "utils/lsyscache.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "storage/lmgr.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"

#include "matview.h"
#include "vexec_matview_source.h"

PG_FUNCTION_INFO_V1(vexec_matview_register_external);
PG_FUNCTION_INFO_V1(vexec_matview_refresh_external);

bool		vexec_matview_checking;

typedef struct Binding
{
	Oid			mv;
	Oid			source;
	NameData	provider;
	Oid			reader;
	Oid			version_rel;
	int64		age;
	char	   *version;
	TimestampTz refreshed;
	Oid			file;
	bool		valid;
} Binding;

static void
decode_binding(Binding *b, HeapTuple row, TupleDesc desc)
{
	Datum		v[10];
	bool		nulls[10];

	if (desc->natts != lengthof(v))
		elog(ERROR, "unexpected external source catalog layout");
	heap_deform_tuple(row, desc, v, nulls);
	b->mv = DatumGetObjectId(v[0]);
	b->source = DatumGetObjectId(v[1]);
	b->provider = *DatumGetName(v[2]);
	b->reader = DatumGetObjectId(v[3]);
	b->version_rel = DatumGetObjectId(v[4]);
	b->age = DatumGetInt64(v[5]);
	b->version = TextDatumGetCString(v[6]);
	b->refreshed = DatumGetTimestampTz(v[7]);
	b->file = DatumGetObjectId(v[8]);
	b->valid = DatumGetBool(v[9]);
}

/* Track catalog identity without storing connection strings or credentials.
 * Manual and TTL policies deliberately permit remote data changes. */
static void
append_revision(StringInfo out, HeapTuple tuple)
{
	if (tuple)
	{
		appendStringInfo(out, "/%u.%u.%u", HeapTupleHeaderGetRawXmin(tuple->t_data),
						 ItemPointerGetBlockNumber(&tuple->t_self),
						 ItemPointerGetOffsetNumber(&tuple->t_self));
		ReleaseSysCache(tuple);
	}
	else
		appendStringInfoString(out, "/-");
}

static char *
foreign_identity(Relation rel, Oid version_relation, Snapshot snapshot)
{
	Oid			id = RelationGetRelid(rel);
	ForeignTable *table;
	HeapTuple	mapping;
	StringInfoData buf;

	if (rel->rd_rel->relkind != RELKIND_FOREIGN_TABLE)
		return NULL;
	table = GetForeignTable(id);
	initStringInfo(&buf);
	appendStringInfo(&buf, "%u/%u", id, table->serverid);
	append_revision(&buf, SearchSysCache1(FOREIGNTABLEREL, ObjectIdGetDatum(id)));
	append_revision(&buf, SearchSysCache1(FOREIGNSERVEROID, ObjectIdGetDatum(table->serverid)));
	mapping = SearchSysCache2(USERMAPPINGUSERSERVER, ObjectIdGetDatum(GetUserId()),
							  ObjectIdGetDatum(table->serverid));
	if (!mapping)
		mapping = SearchSysCache2(USERMAPPINGUSERSERVER, ObjectIdGetDatum(InvalidOid),
								  ObjectIdGetDatum(table->serverid));
	append_revision(&buf, mapping);
	return buf.data;
}

/* Read exactly one generation through the same remote transaction and
 * mapping as the data. The remote writer must advance it atomically. */
static char *
remote_version(Relation rel, Oid id, Snapshot snapshot)
{
	Relation	counter;
	ForeignTable *source;
	ForeignServer *server;
	char	   *identity;
	char	   *sql;
	char	   *result = NULL;
	MemoryContext caller = CurrentMemoryContext;

	if (!OidIsValid(id) || id == RelationGetRelid(rel) ||
		rel->rd_rel->relkind != RELKIND_FOREIGN_TABLE)
		return NULL;
	source = GetForeignTable(RelationGetRelid(rel));
	server = GetForeignServer(source->serverid);
	if (strcmp(GetForeignDataWrapper(server->fdwid)->fdwname, "postgres_fdw") != 0)
		return NULL;
	counter = try_table_open(id, AccessShareLock);
	if (!counter)
		return NULL;
	if (counter->rd_rel->relkind != RELKIND_FOREIGN_TABLE ||
		GetForeignTable(id)->serverid != source->serverid ||
		counter->rd_rel->relrowsecurity || counter->rd_rel->relhassubclass ||
		RelationGetDescr(counter)->natts != 1 ||
		TupleDescAttr(RelationGetDescr(counter), 0)->atttypid != INT8OID ||
		TupleDescAttr(RelationGetDescr(counter), 0)->attisdropped ||
		pg_class_aclcheck(id, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
	{
		table_close(counter, AccessShareLock);
		return NULL;
	}
	identity = psprintf("%s/%s", foreign_identity(rel, id, snapshot),
						foreign_identity(counter, id, snapshot));
	sql = psprintf("SELECT * FROM ONLY %s LIMIT 2",
				   quote_qualified_identifier(get_namespace_name(RelationGetNamespace(counter)),
											  RelationGetRelationName(counter)));
	SPI_connect();
	if (SPI_execute(sql, true, 2) == SPI_OK_SELECT && SPI_processed == 1)
	{
		bool		isnull;
		Datum		gen = SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isnull);

		if (!isnull)
			result = MemoryContextStrdup(caller, psprintf("%s/" INT64_FORMAT,
														 identity, DatumGetInt64(gen)));
	}
	SPI_finish();
	table_close(counter, NoLock);
	return result;
}

void
vexec_matview_init_providers(void)
{
	static const VexecMatviewSource manual = {sizeof(manual), "manual", foreign_identity};
	static const VexecMatviewSource ttl = {sizeof(ttl), "ttl", foreign_identity};

	static const VexecMatviewSource remote = {sizeof(remote), "remote_version", remote_version};

	vexec_matview_publish(&remote);
	vexec_matview_publish(&manual);
	vexec_matview_publish(&ttl);
}

static char *
read_version(Relation base, Binding *b, Snapshot snapshot)
{
	const char *name = NameStr(b->provider);
	const VexecMatviewSource *provider = *vexec_matview_slot(name);
	char	   *version = NULL;
	Oid			user;
	int			context;

	if (!provider || provider->size < sizeof(VexecMatviewSource) ||
		strcmp(provider->name, name) != 0 || !provider->version)
		return NULL;
	GetUserIdAndSecContext(&user, &context);
	vexec_matview_checking = true;
	PG_TRY();
	{
		SetUserIdAndSecContext(b->reader, context | SECURITY_RESTRICTED_OPERATION);
		PushActiveSnapshot(snapshot);
		version = provider->version(base, b->version_rel, snapshot);
		PopActiveSnapshot();
	}
	PG_FINALLY();
	{
		SetUserIdAndSecContext(user, context);
		vexec_matview_checking = false;
	}
	PG_END_TRY();
	return version;
}

static bool
eligible(Relation rel)
{
	Form_pg_class c = rel->rd_rel;

	return (c->relkind == RELKIND_RELATION || c->relkind == RELKIND_FOREIGN_TABLE) &&
		c->relpersistence == RELPERSISTENCE_PERMANENT &&
		!c->relrowsecurity && !c->relispartition && !c->relhassubclass &&
		!has_superclass(RelationGetRelid(rel)) && !vexec_matview_supported_source(rel);
}

static bool
current_binding(Relation base, Binding *b, Snapshot snapshot)
{
	char	   *version;

	if (b->age)
	{
		TimestampTz now = GetCurrentTimestamp();

		if (now < b->refreshed || now - b->refreshed >= b->age)
			return false;
	}
	version = read_version(base, b, snapshot);
	return version && strcmp(version, b->version) == 0;
}

List *
vexec_matview_external_candidates(Relation base, Oid only_mv, Snapshot snapshot)
{
	Oid			id = vexec_matview_catalog("external_sources");
	Relation	cat;
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	row;
	List	   *result = NIL;

	if (!OidIsValid(id) || vexec_matview_checking || !eligible(base))
		return NIL;
	cat = table_open(id, AccessShareLock);
	ScanKeyInit(&key, 2, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(RelationGetRelid(base)));
	scan = systable_beginscan(cat, InvalidOid, false, snapshot, 1, &key);
	while (HeapTupleIsValid(row = systable_getnext(scan)))
	{
		Binding		b;
		Relation	mv;

		decode_binding(&b, row, RelationGetDescr(cat));
		if (!b.valid || (OidIsValid(only_mv) && only_mv != b.mv) ||
			b.reader != GetUserId() || !ConditionalLockRelationOid(b.mv, AccessShareLock))
			continue;
		mv = try_table_open(b.mv, NoLock);
		if (mv && mv->rd_rel->relkind == RELKIND_MATVIEW && RelationIsPopulated(mv) &&
			vexec_matview_managed_storage(mv) &&
			mv->rd_rel->relowner == b.reader && mv->rd_rel->relfilenode == b.file &&
			pg_class_aclcheck(b.mv, b.reader, ACL_SELECT) == ACLCHECK_OK &&
			current_binding(base, &b, snapshot))
			result = lappend_oid(result, b.mv);
		else
			UnlockRelationOid(b.mv, AccessShareLock);
		if (mv)
			table_close(mv, NoLock);
	}
	systable_endscan(scan);
	table_close(cat, AccessShareLock);
	return result;
}

bool
vexec_matview_external_remove(Oid mv)
{
	Oid			type = OIDOID;
	Datum		arg = ObjectIdGetDatum(mv);
	bool		found;

	if (!OidIsValid(vexec_matview_catalog("external_sources")))
		return false;
	SPI_connect();
	if (SPI_execute_with_args("DELETE FROM vexec_matview.external_sources WHERE mv=$1",
							  1, &type, &arg, NULL, false, 0) != SPI_OK_DELETE)
		elog(ERROR, "could not remove external registration");
	found = SPI_processed != 0;
	SPI_finish();
	return found;
}

static void
write_binding(Binding *b, bool create)
{
	Oid			types[] = {OIDOID, OIDOID, NAMEOID, OIDOID, OIDOID, INT8OID,
		TEXTOID, TIMESTAMPTZOID};
	Datum		args[] = {ObjectIdGetDatum(b->mv), ObjectIdGetDatum(b->source),
		NameGetDatum(&b->provider), ObjectIdGetDatum(b->reader), ObjectIdGetDatum(b->version_rel),
		Int64GetDatum(b->age), CStringGetTextDatum(b->version), TimestampTzGetDatum(b->refreshed)};
	const char *sql = create ?
		"INSERT INTO vexec_matview.external_sources VALUES ($1,$2,$3,$4,$5,$6,$7,$8,pg_relation_filenode($1),true)" :
		"UPDATE vexec_matview.external_sources SET reader=$4,version=$7,refreshed_at=$8,"
		" mv_file=pg_relation_filenode($1),valid=true WHERE mv=$1 AND source=$2";

	if (SPI_execute_with_args(sql, lengthof(args), types, args, NULL, false, 0) !=
		(create ? SPI_OK_INSERT : SPI_OK_UPDATE) || SPI_processed != 1)
		elog(ERROR, "could not save external registration");
}

static void
refresh_binding(Binding *b, bool create)
{
	Relation	view;
	Relation	base;
	Query	   *q;
	List	   *sources;
	char	   *after;

	if (!superuser() || InSecurityRestrictedOperation())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("external registration and refresh require a superuser")));
	if (IsolationUsesXactSnapshot())
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("refresh external materialized views at READ COMMITTED isolation")));
	view = table_open(b->mv, AccessExclusiveLock);
	q = vexec_matview_definition(view);
	sources = q ? vexec_matview_sources(q) : NIL;
	if (list_length(sources) != 1)
		elog(ERROR, "expected a supported single-source materialized view");
	base = table_open(linitial_oid(sources), AccessShareLock);
	if (!eligible(base))
		elog(ERROR, "expected an eligible external source");
	SPI_connect();
	PushCopiedSnapshot(GetTransactionSnapshot());
	if (!create)
	{
		Oid			type = OIDOID;
		Datum		arg = ObjectIdGetDatum(b->mv);

		if (SPI_execute_with_args("SELECT * FROM vexec_matview.external_sources WHERE mv=$1",
								  1, &type, &arg, NULL, true, 1) != SPI_OK_SELECT || !SPI_processed)
			elog(ERROR, "materialized view has no external registration");
		decode_binding(b, SPI_tuptable->vals[0], SPI_tuptable->tupdesc);
		if (b->source != RelationGetRelid(base))
			elog(ERROR, "external source changed");
	}
	b->source = RelationGetRelid(base);
	b->reader = view->rd_rel->relowner;
	table_close(view, NoLock);
	b->refreshed = GetCurrentTimestamp();
	b->version = read_version(base, b, GetActiveSnapshot());
	if (!b->version)
		elog(ERROR, "cannot verify source with provider \"%s\"", NameStr(b->provider));
	RefreshMatViewByOid(b->mv, false, false, false, "vexec_matview.refresh_external", NULL);
	CommandCounterIncrement();
	after = read_version(base, b, GetActiveSnapshot());
	if (!after || strcmp(b->version, after) != 0)
		ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						errmsg("external source changed during refresh")));
	write_binding(b, create);
	PopActiveSnapshot();
	SPI_finish();
	table_close(base, NoLock);
}

Datum
vexec_matview_register_external(PG_FUNCTION_ARGS)
{
	Binding		b = {0};

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
		elog(ERROR, "materialized view and freshness provider are required");
	b.mv = PG_GETARG_OID(0);
	b.provider = *PG_GETARG_NAME(1);
	if (strcmp(NameStr(b.provider), "ttl") == 0)
	{
		Interval   *age;
		int64		days;

		if (PG_ARGISNULL(2) || !PG_ARGISNULL(3))
			elog(ERROR, "ttl requires max_age only");
		age = PG_GETARG_INTERVAL_P(2);
		if (age->month != 0 || pg_mul_s64_overflow(age->day, USECS_PER_DAY, &days) ||
			pg_add_s64_overflow(days, age->time, &b.age) || b.age <= 0)
			elog(ERROR, "max_age must be positive and contain no months");
	}
	else if (strcmp(NameStr(b.provider), "remote_version") == 0)
	{
		if (PG_ARGISNULL(3) || !PG_ARGISNULL(2))
			elog(ERROR, "remote_version requires version_relation only");
		b.version_rel = PG_GETARG_OID(3);
	}
	else if (!PG_ARGISNULL(2) || !PG_ARGISNULL(3))
		elog(ERROR, "unexpected freshness options");
	refresh_binding(&b, true);
	PG_RETURN_VOID();
}

Datum
vexec_matview_refresh_external(PG_FUNCTION_ARGS)
{
	Binding		b = {0};

	b.mv = PG_GETARG_OID(0);
	refresh_binding(&b, false);
	PG_RETURN_VOID();
}
