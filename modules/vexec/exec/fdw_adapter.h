/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_FDW_ADAPTER_H
#define VEXEC_FDW_ADAPTER_H
#include "vexec_fdw.h"
extern const VexecFdwAdapter *vexec_fdw_adapter(const FdwRoutine *fdw);
extern const VexecFdwCapabilities *vexec_reader_capabilities(const FdwRoutine *fdw,
															const VexecFdwAdapter *adapter);
/* Expression ordering is independent of how many physical lanes can be
 * fetched. In particular a pure, non-throwing source can fill a batch
 * before a volatile projection is called on any of its selected rows. */
static inline bool
vexec_fdw_single_read(uint32 caps, bool may_raise, bool effects, bool errors)
{
	return (effects && !(caps & VEXEC_FDW_SAFE_READAHEAD)) ||
		(may_raise && !(caps & VEXEC_FDW_ORDERED_ERRORS) && (effects || errors));
}
#endif
