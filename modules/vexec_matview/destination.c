/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include "access/table.h"
#include "access/xact.h"
#include "executor/spi.h"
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
	view = table_open(id, concurrent ? ExclusiveLock : AccessExclusiveLock);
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
	PG_RETURN_INT64(vexec_matview_refresh_target(PG_GETARG_OID(0), false));
}
