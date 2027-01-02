/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* Optional backend-local counters for the batch execution path. */
#ifndef VEXEC_PROFILE_H
#define VEXEC_PROFILE_H

#include "access/detoast.h"

typedef struct VexecWorkProfile
{
	int64		cpu_us;
	int64		allocated_bytes;
	int64		copy_bytes;
	int64		short_expanded;
	int64		toast_fetches;
	int64		toast_decompressions;
	int64		heap_examined;
	int64		columns_deformed;
	int64		batch_reuses;
	int64		heap_rows_avoided;
	int64		rejected[9];	/* indexed by VexecHeapCheckKind */
	int64		hash_probes;
	int64		hash_collisions;
	int64		sort_rows;
	int64		partition_probes;
	int64		partition_cache_hits;
	int64		batch_to_slot_rows;
	int64		slot_to_batch_rows;
	int64		agg_scalar_calls;
	bool		heap_read;
	bool		sampled;
} VexecWorkProfile;

extern bool vexec_profile_work;
extern VexecWorkProfile *vexec_active_profile;

#define VEXEC_COUNT_WORK(field, amount) \
	do { \
		if (unlikely(vexec_active_profile != NULL)) \
			vexec_active_profile->field += (amount); \
	} while (0)

extern struct varlena *vexec_detoast_profiled(struct varlena *vl);

#endif
