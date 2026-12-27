/* SPDX-License-Identifier: Apache-2.0 */
#include "postgres.h"

#include "access/table.h"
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
