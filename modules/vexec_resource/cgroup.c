/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/* The administrator owns the hierarchy and limits. Only migrate the calling
 * backend, and only between sibling leaves in a delegated cgroup v2 tree. */
#include "postgres.h"

#ifdef __linux__
#include <ctype.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>
#endif

#include "utils/guc.h"
#include "utils/varlena.h"

#include "cgroup.h"

#define CG_MOUNT "/sys/fs/cgroup"
#define CG_CPU		1
#define CG_MEMORY	2
#define CG_IO		4
#define CG_CPUSET	8

static char *root;

void
vexec_cgroup_init(void)
{
	DefineCustomStringVariable("vexec_resource.cgroup_root",
							   "Delegated Linux cgroup v2 directory containing baseline and pool leaves.",
							   NULL, &root, "", PGC_POSTMASTER, GUC_SUPERUSER_ONLY,
							   NULL, NULL, NULL);
}

void
vexec_cgroup_pool_init(VexecCgroup *group, const char *name)
{
	List	   *parts;
	char	   *copy;

	group->name = name;
	DefineCustomStringVariable(psprintf("vexec_resource.%s_controllers", name),
							   "Required cgroup controllers for this pool (empty disables placement).",
							   NULL, &group->controllers, "", PGC_POSTMASTER, GUC_LIST_INPUT,
							   NULL, NULL, NULL);
	if (!group->controllers[0])
		return;
#ifndef __linux__
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("vexec resource cgroups require Linux")));
#endif
	if (strncmp(root, CG_MOUNT "/", strlen(CG_MOUNT "/")) != 0 ||
		strlen(root) >= MAXPGPATH - 32 || root[strlen(root) - 1] == '/' ||
		strstr(root, "//") || strstr(root, "/.") || strchr(root, '\n'))
		elog(ERROR, "vexec_resource.cgroup_root must name a delegated directory below " CG_MOUNT);
	copy = pstrdup(group->controllers);
	if (!SplitIdentifierString(copy, ',', &parts) || parts == NIL)
		elog(ERROR, "invalid vexec resource controller list for pool \"%s\"", name);
	foreach_ptr(char, part, parts)
	{
		if (strcmp(part, "cpu") == 0)
			group->mask |= CG_CPU;
		else if (strcmp(part, "memory") == 0)
			group->mask |= CG_MEMORY;
		else if (strcmp(part, "io") == 0)
			group->mask |= CG_IO;
		else if (strcmp(part, "cpuset") == 0)
			group->mask |= CG_CPUSET;
		else
			elog(ERROR, "unknown vexec resource controller \"%s\"", part);
	}
	list_free(parts);
	pfree(copy);
}

#ifdef __linux__

/* Keep the return path open across a query, even if it runs out of file
 * descriptors. No allocation, ereport or interrupt checks while moving. */
static int	baseline_fd = -1;
static const VexecCgroup *active;

/* Validate both the directory and the file we are about to write. */
static int
check_cgroup_fd(int fd)
{
	struct statfs fs;

	if (fd >= 0 && (fstatfs(fd, &fs) != 0 || fs.f_type != CGROUP2_SUPER_MAGIC))
	{
		close(fd);
		errno = ENODEV;
		return -1;
	}
	return fd;
}

static int
open_cgroup(const char *leaf)
{
	char		path[MAXPGPATH];

	snprintf(path, sizeof(path), "%s/%s", root, leaf);
	return check_cgroup_fd(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
}

static bool
read_file(int dir, const char *name, char *buf, size_t size)
{
	int			fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t		n;

	if (fd < 0)
		return false;
	do
		n = read(fd, buf, size - 1);
	while (n < 0 && errno == EINTR);
	close(fd);
	if (n <= 0 || n == size - 1)
		return false;
	buf[n] = '\0';
	return true;
}

static bool
in_group(const char *leaf)
{
	char		buf[4096];
	char		expected[MAXPGPATH];
	char	   *line;

	if (!read_file(AT_FDCWD, "/proc/self/cgroup", buf, sizeof(buf)))
		return false;
	snprintf(expected, sizeof(expected), "0::%s/%s\n", root + strlen(CG_MOUNT), leaf);
	line = strstr(buf, expected);
	return line && (line == buf || line[-1] == '\n');
}

static bool
finite_limit(int dir, const char *name)
{
	char		buf[4096];

	return read_file(dir, name, buf, sizeof(buf)) && isdigit((unsigned char) buf[0]);
}

/* Check a real configured limit, not just the presence of a controller.
 * io.max lists one device per line, with omitted fields defaulting to max. */
static const char *
missing_controller(int dir, unsigned mask)
{
	if ((mask & CG_CPU) && !finite_limit(dir, "cpu.max"))
		return "cpu.max";
	if ((mask & CG_MEMORY) && !finite_limit(dir, "memory.high") &&
		!finite_limit(dir, "memory.max"))
		return "memory.high or memory.max";
	if ((mask & CG_CPUSET) && !finite_limit(dir, "cpuset.cpus"))
		return "cpuset.cpus";
	if (mask & CG_IO)
	{
		char		buf[4096];
		char	   *p;

		if (read_file(dir, "io.max", buf, sizeof(buf)))
			for (p = buf; *p; p++)
				if (*p == '=' && isdigit((unsigned char) p[1]))
					return NULL;
		return "io.max";
	}
	return NULL;
}

static int
membership_fd(int dir)
{
	int			fd;
	int			save_errno;

	if (dir < 0)
		return -1;
	fd = check_cgroup_fd(openat(dir, "cgroup.procs", O_WRONLY | O_NOFOLLOW | O_CLOEXEC));
	save_errno = errno;
	close(dir);
	errno = save_errno;
	return fd;
}

/* Linux treats zero in cgroup.procs as the writing process. */
static bool
move_self(int fd)
{
	ssize_t		n;
	int			save_errno;

	do
		n = write(fd, "0\n", 2);
	while (n < 0 && errno == EINTR);
	save_errno = n < 0 ? errno : EIO;
	close(fd);
	if (n != 2)
		errno = save_errno;
	return n == 2;
}

void
vexec_cgroup_leave(void)
{
	int			fd = baseline_fd;

	if (fd < 0)
		return;
	baseline_fd = -1;
	active = NULL;
	if (!move_self(fd) || !in_group("baseline"))
		ereport(FATAL,
				(errcode(ERRCODE_SYSTEM_ERROR),
				 errmsg("could not restore vexec backend to its baseline cgroup")));
}

void
vexec_cgroup_enter(const VexecCgroup *group)
{
	int			dir;
	int			target;
	int			back;
	const char *missing;

	if (!group->mask || active == group)
		return;
	if (active || !in_group("baseline"))
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("vexec backend must start in the delegated baseline cgroup")));
	dir = open_cgroup(group->name);
	if (dir < 0)
		ereport(ERROR, (errcode_for_file_access(),
						errmsg("cannot open vexec cgroup for pool \"%s\": %m", group->name)));
	missing = missing_controller(dir, group->mask);
	if (missing)
	{
		close(dir);
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("vexec pool \"%s\" requires a configured %s limit",
							   group->name, missing)));
	}
	target = membership_fd(dir);
	if (target < 0)
		ereport(ERROR, (errcode_for_file_access(),
						errmsg("cannot open vexec pool \"%s\" membership: %m", group->name)));
	back = membership_fd(open_cgroup("baseline"));
	if (back < 0 || !move_self(target))
	{
		int			save_errno = errno;

		close(back < 0 ? target : back);
		errno = save_errno;
		ereport(ERROR, (errcode_for_file_access(),
						errmsg("cannot enter vexec pool \"%s\" cgroup: %m", group->name)));
	}
	baseline_fd = back;
	active = group;
	if (!in_group(group->name))
	{
		vexec_cgroup_leave();
		ereport(ERROR, (errcode(ERRCODE_SYSTEM_ERROR),
						errmsg("could not verify vexec pool \"%s\" membership", group->name)));
	}
}

static int64
read_counter(int dir, const char *file, const char *field)
{
	char		buf[4096];
	char	   *line;

	if (!read_file(dir, file, buf, sizeof(buf)))
		return -1;
	for (line = buf; line && *line;)
	{
		if (strncmp(line, field, strlen(field)) == 0)
			return strtoll(line + strlen(field), NULL, 10);
		line = strchr(line, '\n');
		if (line)
			line++;
	}
	return -1;
}

void
vexec_cgroup_stats(const VexecCgroup *group, int64 *stats)
{
	int			dir;

	if (!group->mask)
		return;
	dir = open_cgroup(group->name);
	if (dir < 0)
		return;
	stats[0] = read_counter(dir, "cpu.stat", "nr_throttled ");
	stats[1] = read_counter(dir, "memory.current", "");
	stats[2] = read_counter(dir, "memory.events", "high ");
	stats[3] = read_counter(dir, "memory.events", "oom_kill ");
	close(dir);
}

#else

void vexec_cgroup_enter(const VexecCgroup *group) {}
void vexec_cgroup_leave(void) {}
void vexec_cgroup_stats(const VexecCgroup *group, int64 *stats) {}

#endif
