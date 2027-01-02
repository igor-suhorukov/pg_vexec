/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* External providers use an identity tied to the scan, independent of DML
 * barriers. Recheck at executor startup for prepared statements. */
#include "postgres.h"

#include "access/genam.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/pg_inherits.h"
#include "commands/matview.h"
#include "commands/tablecmds.h"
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

PG_FUNCTION_INFO_V1(vexec_matview_register_external_incremental);
PG_FUNCTION_INFO_V1(vexec_matview_refresh_external_incremental);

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

/* Encode the multiset without relying on provider order or exposing paths. */
static void
emit_range(void *state, const char *identity, int64 lo, int64 hi)
{
	StringInfo	buf = state;

	if (lo > hi || !identity || !*identity || strchr(identity, '\n'))
		elog(ERROR, "invalid external file range");
	if (buf->len)
		appendStringInfoChar(buf, '\n');
	appendStringInfo(buf, INT64_FORMAT ":" INT64_FORMAT ":%s", lo, hi, identity);
}

static char *
read_version(Relation base, Binding *b, Snapshot snapshot, AttrNumber key, char **ranges)
{
	const char *name = NameStr(b->provider);
	const VexecMatviewSource *provider = *vexec_matview_slot(name);
	char	   *version = NULL;
	Oid			user;
	int			context;

	if (!provider || provider->size < offsetof(VexecMatviewSource, ranges) ||
		strcmp(provider->name, name) != 0 || !provider->version)
		return NULL;
	GetUserIdAndSecContext(&user, &context);
	vexec_matview_checking = true;
	PG_TRY();
	{
		SetUserIdAndSecContext(b->reader, context | SECURITY_RESTRICTED_OPERATION);
		PushActiveSnapshot(snapshot);
		version = provider->version(base, b->version_rel, snapshot);
		if (version && ranges && provider->size >= sizeof(VexecMatviewSource) && provider->ranges)
		{
			StringInfoData buf;

			initStringInfo(&buf);
			if (provider->ranges(base, snapshot, key, emit_range, &buf))
				*ranges = buf.data;
		}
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
	version = read_version(base, b, snapshot, 0, NULL);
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
			vexec_matview_destination_current(mv, snapshot) && current_binding(base, &b, snapshot))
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

/* The symmetric difference covers deletes, new files and replacements
 * whose old and new keys need not overlap. Merge inclusive intervals
 * without enumerating the integers or dates they contain. */
static bool
changed_keys(char *before, char *after, ChangedKeys *keys)
{
	Oid			types[] = {TEXTOID, TEXTOID};
	Datum		args[] = {CStringGetTextDatum(before), CStringGetTextDatum(after)};
	const char *sql =
		"WITH a AS (SELECT string_to_table($1,chr(10)) AS part),"
		" b AS (SELECT string_to_table($2,chr(10)) AS part),"
		" diff AS ((TABLE a EXCEPT ALL TABLE b) UNION ALL (TABLE b EXCEPT ALL TABLE a))"
		" SELECT split_part(part,':',1)::bigint, split_part(part,':',2)::bigint"
		" FROM diff ORDER BY 1,2";

	if (SPI_execute_with_args(sql, 2, types, args, NULL, true, 0) != SPI_OK_SELECT)
		elog(ERROR, "could not compare file ranges");
	keys->has_null = SPI_processed != 0;
	keys->values = palloc_array(int64, Max(1, SPI_processed));
	keys->ends = palloc_array(int64, Max(1, SPI_processed));
	for (uint64 i = 0; i < SPI_processed; ++i)
	{
		HeapTuple	row = SPI_tuptable->vals[i];
		TupleDesc	desc = SPI_tuptable->tupdesc;
		bool		isnull;
		int64		lo = DatumGetInt64(SPI_getbinval(row, desc, 1, &isnull));
		int64		hi = DatumGetInt64(SPI_getbinval(row, desc, 2, &isnull));

		if (keys->count)
		{
			int64	   *last = &keys->ends[keys->count - 1];

			if (lo <= *last || (*last != PG_INT64_MAX && lo == *last + 1))
			{
				*last = Max(*last, hi);
				continue;
			}
		}
		/* Avoid generating an enormous disjunction for fragmented data.
		 * Use the exact row delta instead. Width never limits a range. */
		if (keys->count == 1024)
			return false;
		keys->values[keys->count] = lo;
		keys->ends[keys->count++] = hi;
	}
	return true;
}

static void
save_ranges(Oid mv, AttrNumber key, char *ranges)
{
	Oid			types[] = {OIDOID, INT2OID, TEXTOID};
	Datum		args[] = {ObjectIdGetDatum(mv), Int16GetDatum(key),
		ranges ? CStringGetTextDatum(ranges) : (Datum) 0};

	if (SPI_execute_with_args("INSERT INTO vexec_matview.external_keys VALUES ($1,$2,$3)"
							  " ON CONFLICT (mv) DO UPDATE SET ranges=excluded.ranges",
							  3, types, args, ranges ? NULL : "  n", false, 0) != SPI_OK_INSERT)
		elog(ERROR, "could not save external key ranges");
}

static int64
refresh_binding(Binding *b, bool create, const char *keyname, bool incremental)
{
	Relation	view;
	Relation	base;
	Query	   *q;
	List	   *sources;
	char	   *after;
	char	   *before_ranges = NULL;
	char	   *ranges = NULL;
	AttrNumber	key = 0;
	AttrNumber	output = 0;
	ChangedKeys keys = {0};
	int64		inserted = -1;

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
		if (OidIsValid(vexec_matview_catalog("external_keys")))
		{
			if (SPI_execute_with_args("SELECT key_attnum,ranges FROM vexec_matview.external_keys WHERE mv=$1",
									  1, &type, &arg, NULL, true, 1) != SPI_OK_SELECT)
				elog(ERROR, "could not read external key ranges");
			if (SPI_processed)
			{
				HeapTuple	row = SPI_tuptable->vals[0];
				TupleDesc	desc = SPI_tuptable->tupdesc;
				bool		isnull;

				key = DatumGetInt16(SPI_getbinval(row, desc, 1, &isnull));
				keyname = get_attname(b->source, key, false);
				before_ranges = SPI_getvalue(row, desc, 2);
			}
		}
	}
	if (keyname)
	{
		if (!get_attnum(RelationGetRelid(base), keyname) && !get_attnum(b->mv, keyname))
			ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN),
							errmsg("unknown external refresh column \"%s\"", keyname)));
		key = vexec_matview_range_key(q, RelationGetRelid(base), keyname, &output);
	}
	if (view->rd_rel->relowner != b->reader || view->rd_rel->relfilenode != b->file)
		b->valid = false;
	b->source = RelationGetRelid(base);
	b->reader = view->rd_rel->relowner;
	b->refreshed = GetCurrentTimestamp();
	b->version = read_version(base, b, GetActiveSnapshot(), key, key ? &ranges : NULL);
	if (!b->version)
		elog(ERROR, "cannot verify source with provider \"%s\"", NameStr(b->provider));
	if (!vexec_matview_destination_current(view, GetActiveSnapshot()))
		incremental = false;
	if (incremental && b->valid && RelationIsPopulated(view) && before_ranges && ranges &&
		changed_keys(before_ranges, ranges, &keys))
	{
		CheckTableNotInUse(view, "refresh incrementally");
		inserted = keys.count || keys.has_null ?
			vexec_matview_replace_rows(q, base, view, key, output, &keys) : 0;
	}
	else if (incremental && RelationIsPopulated(view))
	{
		CheckTableNotInUse(view, "refresh incrementally");
		inserted = vexec_matview_replace_rows(q, base, view, 0, 0, NULL);
	}
	if (inserted < 0 && vexec_matview_destination(view))
	{
		vexec_matview_rebuild(view, q);
		table_close(view, NoLock);
	}
	else
	{
		table_close(view, NoLock);
		if (inserted < 0)
			RefreshMatViewByOid(b->mv, false, false, false, "vexec_matview.refresh_external", NULL);
	}
	CommandCounterIncrement();
	after = read_version(base, b, GetActiveSnapshot(), 0, NULL);
	if (!after || strcmp(b->version, after) != 0)
		ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						errmsg("external source changed during refresh")));
	write_binding(b, create);
	if (key)
		save_ranges(b->mv, key, ranges);
	PopActiveSnapshot();
	SPI_finish();
	table_close(base, NoLock);
	return inserted;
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
	refresh_binding(&b, true, NULL, false);
	PG_RETURN_VOID();
}

Datum
vexec_matview_refresh_external(PG_FUNCTION_ARGS)
{
	Binding		b = {0};

	b.mv = PG_GETARG_OID(0);
	refresh_binding(&b, false, NULL, false);
	PG_RETURN_VOID();
}

Datum
vexec_matview_register_external_incremental(PG_FUNCTION_ARGS)
{
	Binding		b = {0};

	b.mv = PG_GETARG_OID(0);
	b.provider = *PG_GETARG_NAME(1);
	if (!strcmp(NameStr(b.provider), "ttl") || !strcmp(NameStr(b.provider), "remote_version"))
		elog(ERROR, "use register_external to supply the freshness options");
	refresh_binding(&b, true, PG_NARGS() == 3 ? NameStr(*PG_GETARG_NAME(2)) : NULL, false);
	PG_RETURN_VOID();
}

Datum
vexec_matview_refresh_external_incremental(PG_FUNCTION_ARGS)
{
	Binding		b = {0};

	b.mv = PG_GETARG_OID(0);
	PG_RETURN_INT64(refresh_binding(&b, false, NULL, true));
}
