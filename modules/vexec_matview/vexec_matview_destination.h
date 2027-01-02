/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_MATVIEW_DESTINATION_H
#define VEXEC_MATVIEW_DESTINATION_H

#include "fmgr.h"
#include "access/tableam.h"
#include "utils/rel.h"

typedef struct VexecMatviewEstimate
{
	int			files;
	int64		bytes;
	int64		snapshot;
	bool		remote;
} VexecMatviewEstimate;

/* One optional provider per access method. The consumer owns the relation
 * lock and snapshot. begin/finish bracket table-AM writes. Providers must
 * discard staged files on abort, including rollback to a savepoint. */
typedef struct VexecMatviewDestination
{
	uint32		size;
	const char *am;
	const char *name;
	bool		(*accepts) (Relation rel);
	char	   *(*version) (Relation rel);
	void		(*begin) (Relation rel, bool overwrite, bool expire);
	void		(*finish) (Relation rel);
	/* Conservative file pruning only. The caller rechecks every row. */
	int			(*prune) (TableScanDesc scan, Expr *predicate);
	bool		(*replica) (Relation rel);
	/* Optional maintenance of private, immutable generations. */
	List	   *(*take_files) (Oid relid);
	void		(*retire) (Relation rel, List *paths);
	void		(*estimate) (Relation rel, VexecMatviewEstimate *estimate);
} VexecMatviewDestination;

static inline const VexecMatviewDestination **
vexec_matview_destination_slot(const char *am)
{
	char		slot[NAMEDATALEN + 40];

	snprintf(slot, sizeof(slot), "vexec_matview/destination_v1/%s", am);
	return (const VexecMatviewDestination **) find_rendezvous_variable(slot);
}

static inline void
vexec_matview_publish_destination(const VexecMatviewDestination *d)
{
	const VexecMatviewDestination **slot = vexec_matview_destination_slot(d->am);

	if ((*slot && *slot != d) || d->size < sizeof(*d) || !d->name ||
		!d->accepts || !d->version || !d->begin || !d->finish)
		elog(ERROR, "invalid or duplicate materialized view destination for %s", d->am);
	*slot = d;
}
#endif
