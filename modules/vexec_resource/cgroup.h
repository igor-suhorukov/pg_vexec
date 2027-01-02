/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef VEXEC_CGROUP_H
#define VEXEC_CGROUP_H

typedef struct VexecCgroup
{
	const char *name;
	char	   *controllers;
	unsigned	mask;
} VexecCgroup;

extern void vexec_cgroup_init(void);
extern void vexec_cgroup_pool_init(VexecCgroup *group, const char *name);
extern void vexec_cgroup_enter(const VexecCgroup *group);
extern void vexec_cgroup_leave(void);
extern void vexec_cgroup_stats(const VexecCgroup *group, int64 *stats);

#endif
