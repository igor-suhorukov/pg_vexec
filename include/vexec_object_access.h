/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_OBJECT_ACCESS_H
#define VEXEC_OBJECT_ACCESS_H

#include "catalog/objectaccess.h"
#include "fmgr.h"

/*
 * Parquet observes relation creation and drops only. Publish its identity
 * only when it wraps no other hook. Comparing the live pointer also catches
 * a policy or audit plugin installed after it, in either preload order.
 */
static inline object_access_hook_type *
vexec_parquet_observer_slot(void)
{
	static object_access_hook_type *slot;

	if (!slot)
		slot = (object_access_hook_type *) find_rendezvous_variable("vexec/parquet_relation_observer_v1");
	return slot;
}

static inline bool
vexec_other_access_hook(void)
{
	return object_access_hook && object_access_hook != *vexec_parquet_observer_slot();
}

#endif
