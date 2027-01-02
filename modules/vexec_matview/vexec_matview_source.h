/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_MATVIEW_SOURCE_H
#define VEXEC_MATVIEW_SOURCE_H

#include "fmgr.h"
#include "utils/rel.h"
#include "utils/snapshot.h"

/*
 * A provider owns the identity and consistency of its read snapshot.
 * Return an opaque, non-secret, NUL-terminated identity in CurrentMemoryContext
 * or NULL if the binding cannot be verified. Register static descriptors
 * in _PG_init. No link against the consumer is required.
 */
/* Optional incremental providers emit a complete multiset of stable
 * file identities and conservative inclusive key bounds. False requests
 * a full rebuild. NULL keys are always reconsidered on any difference. */
typedef void (*VexecMatviewEmit) (void *state, const char *identity, int64 lo, int64 hi);

typedef struct VexecMatviewSource
{
	uint32		size;
	const char *name;
	char	   *(*version) (Relation source, Oid version_relation, Snapshot snapshot);
	bool		(*ranges) (Relation source, Snapshot snapshot, AttrNumber key,
						   VexecMatviewEmit emit, void *state);
} VexecMatviewSource;

static inline const VexecMatviewSource **
vexec_matview_slot(const char *name)
{
	char		slot[NAMEDATALEN + 32];

	snprintf(slot, sizeof(slot), "vexec_matview/source_v1/%s", name);
	return (const VexecMatviewSource **) find_rendezvous_variable(slot);
}

static inline void
vexec_matview_publish(const VexecMatviewSource *provider)
{
	const VexecMatviewSource **slot = vexec_matview_slot(provider->name);

	if (*slot && *slot != provider)
		elog(ERROR, "duplicate materialized view provider %s", provider->name);
	*slot = provider;
}
#endif
