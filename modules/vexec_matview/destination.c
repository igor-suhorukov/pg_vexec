/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include "access/table.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "utils/fmgroids.h"
#include "access/xact.h"
#include "executor/spi.h"
#include "executor/executor.h"
#include "utils/lsyscache.h"
#include "storage/lmgr.h"
#include "utils/snapmgr.h"
#include "commands/defrem.h"
#include "utils/builtins.h"
#include "utils/acl.h"
#include "miscadmin.h"
#include "matview.h"

PG_FUNCTION_INFO_V1(vexec_matview_destination_name);

const VexecMatviewDestination *
vexec_matview_destination(Relation rel)
{
	const VexecMatviewDestination *d;
	char	   *am;

	if (!OidIsValid(rel->rd_rel->relam))
		return NULL;
	am = get_am_name(rel->rd_rel->relam);
	if (!am)
		return NULL;
	d = *vexec_matview_destination_slot(am);
	pfree(am);
	return d && d->size >= sizeof(*d) && d->accepts(rel) ? d : NULL;
}

Datum
vexec_matview_destination_name(PG_FUNCTION_ARGS)
{
	Oid			oid = PG_GETARG_OID(0);
	Relation	rel = table_open(oid, AccessShareLock);
	const VexecMatviewDestination *d;
	char	   *name;

	if (rel->rd_rel->relkind != RELKIND_MATVIEW)
		ereport(ERROR, (errcode(ERRCODE_WRONG_OBJECT_TYPE), errmsg("expected a materialized view")));
	if (pg_class_aclcheck(oid, GetUserId(), ACL_SELECT) != ACLCHECK_OK)
		aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_MATVIEW, RelationGetRelationName(rel));
	d = vexec_matview_destination(rel);
	name = d ? pstrdup(d->name) : vexec_matview_managed_storage(rel) ?
		get_am_name(rel->rd_rel->relam) : NULL;
	table_close(rel, AccessShareLock);
	if (!name)
		PG_RETURN_NULL();
	PG_RETURN_TEXT_P(cstring_to_text(name));
}

PG_FUNCTION_INFO_V1(vexec_matview_refresh_destination);

/* Keep publication, the statement barrier and trigger identities together.
 * Acquire all source locks before choosing the data snapshot. */
int64
vexec_matview_refresh_target(Oid id, bool concurrent)
{
	Relation	view;
	Query	   *q;
	List	   *sources;
	Oid			type = OIDOID;
	Datum		arg = ObjectIdGetDatum(id);
	int64		rows;

	if (!superuser() || InSecurityRestrictedOperation())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("refreshing a materialized destination requires a superuser")));
	if (IsolationUsesXactSnapshot() || XactReadOnly)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("refresh destinations in a writable READ COMMITTED transaction")));
	if (concurrent && !ConditionalLockRelationOid(id, ExclusiveLock))
		ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						errmsg("materialized destination is busy, retry refresh")));
	view = table_open(id, concurrent ? NoLock : AccessExclusiveLock);
	q = vexec_matview_definition(view);
	sources = q ? list_union_oid(NIL, vexec_matview_sources(q)) : NIL;
	if (!sources || !vexec_matview_destination(view))
		elog(ERROR, "expected a supported materialized destination");
	foreach_oid(source, sources)
	{
		Relation	base = table_open(source, ShareRowExclusiveLock);

		if (!vexec_matview_supported_source(base))
			elog(ERROR, "use verified external refresh for an external source");
		table_close(base, NoLock);
	}
	SPI_connect();
	PushCopiedSnapshot(GetTransactionSnapshot());
	if (SPI_execute_with_args("SELECT source FROM vexec_matview.registry WHERE mv=$1 AND pg_trigger_depth()=0",
							  1, &type, &arg, NULL, true, 0) != SPI_OK_SELECT ||
		SPI_processed != list_length(sources))
		elog(ERROR, "expected a registered destination outside a trigger");
	rows = vexec_matview_rebuild(view, q);
	if (SPI_execute_with_args(
			"WITH updated AS (UPDATE vexec_matview.registry r SET "
			"source_file=pg_relation_filenode(r.source),mv_file=pg_relation_filenode(r.mv),"
			"watch_xmin=t.xmin,watch_tid=t.ctid FROM pg_trigger t "
			"WHERE r.mv=$1 AND t.oid=r.watch RETURNING r.watch) "
			"DELETE FROM vexec_matview.changes c USING updated u WHERE c.watch=u.watch",
			1, &type, &arg, NULL, false, 0) != SPI_OK_DELETE)
		elog(ERROR, "could not reset destination tracking");
	PopActiveSnapshot();
	SPI_finish();
	table_close(view, NoLock);
	return rows;
}

Datum
vexec_matview_refresh_destination(PG_FUNCTION_ARGS)
{
	Oid			id = PG_GETARG_OID(0);
	bool		concurrent = PG_NARGS() > 1 && PG_GETARG_BOOL(1);

	if (PG_NARGS() == 3)
	{
		Relation	rel;
		const VexecMatviewDestination *d;
		char	   *version;

		if (!superuser() || InSecurityRestrictedOperation())
			ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
							errmsg("refreshing a materialized destination requires a superuser")));
		if (!ConditionalLockRelationOid(id, concurrent ? ExclusiveLock : AccessExclusiveLock))
			ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
							errmsg("materialized destination is busy, retry refresh")));
		rel = table_open(id, NoLock);
		d = vexec_matview_destination(rel);
		version = d ? d->version(rel) : NULL;
		if (!version || strcmp(version, text_to_cstring(PG_GETARG_TEXT_PP(2))) != 0)
			ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
							errmsg("materialized destination generation changed")));
		table_close(rel, NoLock);
	}
	PG_RETURN_INT64(vexec_matview_refresh_target(id, concurrent));
}

/* Planner and ExecutorStart use the same caller-visible generation. A
 * catalog pointer can advance independently of an older MVCC snapshot. */
bool
vexec_matview_destination_current(Relation view, Snapshot snapshot)
{
	const VexecMatviewDestination *d = vexec_matview_destination(view);
	Oid			id;
	Relation	cat;
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	row;
	bool		match = false;

	if (!d)
		return true;
	id = vexec_matview_catalog("destination_versions");
	if (!OidIsValid(id))
		return false;
	cat = table_open(id, AccessShareLock);
	ScanKeyInit(&key, 1, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(RelationGetRelid(view)));
	scan = systable_beginscan(cat, InvalidOid, false, snapshot, 1, &key);
	row = systable_getnext(scan);
	if (HeapTupleIsValid(row))
	{
		bool		isnull;
		Datum		name = heap_getattr(row, 2, RelationGetDescr(cat), &isnull);
		Datum		recorded = heap_getattr(row, 3, RelationGetDescr(cat), &isnull);
		char	   *actual = d->version(view);

		match = actual && strcmp(NameStr(*DatumGetName(name)), d->name) == 0 &&
			strcmp(TextDatumGetCString(recorded), actual) == 0;
	}
	systable_endscan(scan);
	table_close(cat, AccessShareLock);
	return match;
}

void
vexec_matview_record_destination(Relation view, const VexecMatviewDestination *d, int skipped)
{
	Oid			types[] = {OIDOID, TEXTOID, TEXTOID, INT4OID};
	Datum		args[4];
	char	   *version;

	CommandCounterIncrement();
	UpdateActiveSnapshotCommandId();
	version = d->version(view);
	if (!version)
		elog(ERROR, "could not verify materialized view publication");
	args[0] = ObjectIdGetDatum(RelationGetRelid(view));
	args[1] = CStringGetTextDatum(d->name);
	args[2] = CStringGetTextDatum(version);
	args[3] = Int32GetDatum(skipped);
	SPI_connect();
	if (SPI_execute_with_args(
			"INSERT INTO vexec_matview.destination_versions AS d(mv,provider,version,files_pruned) "
			"VALUES ($1,$2::name,$3,$4) ON CONFLICT (mv) DO UPDATE SET "
			"provider=excluded.provider,version=excluded.version,files_pruned=excluded.files_pruned,refreshed_at=clock_timestamp()",
			4, types, args, NULL, false, 0) != SPI_OK_INSERT)
		elog(ERROR, "could not record materialized view publication");
	SPI_finish();
}

PG_FUNCTION_INFO_V1(vexec_matview_publish_iceberg);

/* A REST catalog cannot participate in the transaction which clears
 * local change records. Publish a verified, already committed generation
 * in a separate transaction and leave the registry untouched. */
Datum
vexec_matview_publish_iceberg(PG_FUNCTION_ARGS)
{
	Oid			mv = PG_GETARG_OID(0);
	Oid			oid = PG_GETARG_OID(1);
	Relation	view;
	Relation	table;
	Query	   *query;
	List	   *sources;
	const VexecMatviewDestination *d;
	TableScanDesc scan;
	TupleTableSlot *input;
	TupleTableSlot *output;
	int64		rows = 0;

	if (!superuser() || InSecurityRestrictedOperation())
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("Iceberg publication requires a superuser")));
	if (XactReadOnly || TransactionIdIsValid(GetTopTransactionIdIfAny()))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("publish to a REST catalog in a separate writable transaction")));
	view = table_open(mv, AccessShareLock);
	query = vexec_matview_definition(view);
	sources = query ? vexec_matview_sources(query) : NIL;
	foreach_oid(source, sources)
		LockRelationOid(source, AccessShareLock);
	if (!sources || !vexec_matview_candidates(sources, mv, GetActiveSnapshot()))
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("a fresh registered materialized view is required")));
	table = table_open(oid, ExclusiveLock);
	d = *vexec_matview_destination_slot("vexec_parquet");
	if (!d || d->size < sizeof(*d) || !d->replica || !d->replica(table) ||
		table->rd_rel->relrowsecurity || table->rd_rel->relispartition ||
		table->trigdesc || table->rd_rel->relhasindex || table->rd_rel->relchecks ||
		RelationGetNumberOfAttributes(view) != RelationGetNumberOfAttributes(table))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected a matching writable Iceberg REST table")));
	for (int i = 0; i < RelationGetNumberOfAttributes(view); i++)
	{
		Form_pg_attribute a = TupleDescAttr(RelationGetDescr(view), i);
		Form_pg_attribute b = TupleDescAttr(RelationGetDescr(table), i);

		if (a->attisdropped || b->attisdropped || b->attgenerated || b->attidentity ||
			a->atttypid != b->atttypid || a->atttypmod != b->atttypmod ||
			strcmp(NameStr(a->attname), NameStr(b->attname)) != 0)
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("Iceberg publication column %d does not match", i + 1)));
	}
	d->begin(table, true);
	scan = table_beginscan(view, GetActiveSnapshot(), 0, NULL, 0);
	input = table_slot_create(view, NULL);
	output = table_slot_create(table, NULL);
	while (table_scan_getnextslot(scan, ForwardScanDirection, input))
	{
		CHECK_FOR_INTERRUPTS();
		ExecCopySlot(output, input);
		output->tts_tableOid = oid;
		simple_table_tuple_insert(table, output);
		ExecClearTuple(output);
		ExecClearTuple(input);
		rows++;
	}
	ExecDropSingleTupleTableSlot(output);
	ExecDropSingleTupleTableSlot(input);
	table_endscan(scan);
	d->finish(table);
	table_close(table, NoLock);
	table_close(view, NoLock);
	PG_RETURN_INT64(rows);
}
