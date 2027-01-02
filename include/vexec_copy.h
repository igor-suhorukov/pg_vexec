/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2027 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_COPY_H
#define VEXEC_COPY_H
#include <stdint.h>
#include "executor/tuptable.h"

/* Backend-local rendezvous ABI. All input goes through read_at, including
 * Iceberg control and delete files. A NULL output requests the pinned size.
 * The callback can run in Arrow code: return -1 on failure, never longjmp.
 * Calls are synchronous. A batch's pass-by-reference fields live until the
 * consumer returns. The caller owns the storage context for the entire call. */
#define VEXEC_COPY_API "vexec/columnar_copy_v1"
typedef struct VexecCopySplit
{
	int64		snapshot;
	int			file;
	int			first;
	int			count;
} VexecCopySplit;

typedef struct VexecCopyRequest
{
	const char *location;
	bool		iceberg;
	int64		snapshot;	/* -1 for current */
	const char *ref;
	int64		target_bytes;
	TupleDesc	desc;
	void	   *context;
	int64_t		(*read_at) (void *, const char *, int64_t, size_t, void *);
	void		(*begin_file) (void *);
	void		(*emit) (void *, const VexecCopySplit *, const char *path, int64 weight);
	void		(*batch) (void *, TupleTableSlot **, int n);
} VexecCopyRequest;

typedef struct VexecCopyProvider
{
	uint32		version;
	void		(*plan) (const VexecCopyRequest *);
	void		(*scan) (const VexecCopyRequest *, const VexecCopySplit *);
} VexecCopyProvider;
#endif
