/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
/*
 * Use pg_dumpall's role and tablespace emitters on pg_dump's connection.
 * Capture statement boundaries when they are known, so restore can skip
 * duplicate CREATE ROLEs and remap locations without parsing arbitrary SQL.
 */
#include "postgres_fe.h"

#include "columnar.h"

static void record_role(const char *name, size_t create_len,
						size_t password_start, size_t password_end);
static void record_tablespace(const char *name, const char *path,
							  size_t location_start, size_t create_len);

/* The PostgreSQL emitters and their configuration have file scope. */
#define main pg_dumpall_main
extern int pg_dumpall_main(int argc, char *argv[]);
#include "build/pg_dumpall.c"
#undef main

static bool include_roles;
static bool include_tablespaces;
static PQExpBufferData role_ranges;
static PQExpBufferData tablespace_ranges;

void
global_option(const char *name)
{
	if (strcmp(name, "include-globals") == 0)
		include_roles = include_tablespaces = true;
	else if (strcmp(name, "include-roles") == 0)
		include_roles = true;
	else if (strcmp(name, "include-tablespaces") == 0)
		include_tablespaces = true;
	else if (strcmp(name, "no-role-passwords") == 0)
		no_role_passwords = 1;
}

bool
configure_globals(void)
{
	if (no_role_passwords && !include_roles)
		pg_fatal("--no-role-passwords requires --include-roles or --include-globals");
	if (!include_roles && !include_tablespaces)
		return false;
	columnar_option("globals", include_roles ?
					(include_tablespaces ? "all" : "roles") : "tablespaces");
	return true;
}

static size_t
position(void)
{
	off_t		offset = ftello(OPF);

	if (offset < 0)
		pg_fatal("could not determine globals output position: %m");
	return (size_t) offset;
}

static void
record_role(const char *name, size_t create_len,
			size_t password_start, size_t password_end)
{
	size_t		start = position();

	appendPQExpBuffer(&role_ranges, "%s%c%zu%c%zu%c%zu%c%zu%c",
					  name, 0, start, 0, start + create_len, 0,
					  start + password_start, 0, start + password_end, 0);
}

static void
record_tablespace(const char *name, const char *path,
				  size_t location_start, size_t create_len)
{
	size_t		start = position();

	appendPQExpBuffer(&tablespace_ranges, "%s%c%s%c%zu%c%zu%c%zu%c",
					  name, 0, path, 0, start, 0, start + location_start, 0,
					  start + create_len, 0);
}

void
write_globals(Archive *archive, int fd)
{
	PGconn	   *conn = GetConnection(archive);
	char	   *script;
	size_t		size;

	server_version = PQserverVersion(conn);
	skip_acls = archive->dopt->aclsSkip;
	no_comments = archive->dopt->no_comments;
	no_security_labels = archive->dopt->no_security_labels;
	strcpy(role_catalog, no_role_passwords ? PG_ROLES : PG_AUTHID);
	initPQExpBuffer(&role_ranges);
	initPQExpBuffer(&tablespace_ranges);
	OPF = open_memstream(&script, &size);
	if (!OPF)
		pg_fatal("could not open globals output: %m");
	fprintf(OPF, "SET client_encoding = 'UTF8';\nSET standard_conforming_strings = on;\n\n");
	if (include_roles)
	{
		dumpRoles(conn);
		dumpRoleMembership(conn);
		if (server_version >= 150000 && !skip_acls)
			dumpRoleGUCPrivs(conn);
	}
	if (include_tablespaces)
		dumpTablespaces(conn);
	if (ferror(OPF) || fclose(OPF) != 0 ||
		PQExpBufferBroken(&role_ranges) || PQExpBufferBroken(&tablespace_ranges))
		pg_fatal("could not assemble globals output");

	/* No passwords or connection strings in argv or the manifest. */
	send_block(fd, role_ranges.data, role_ranges.len);
	send_block(fd, tablespace_ranges.data, tablespace_ranges.len);
	send_block(fd, script, size);
	free(script);
	termPQExpBuffer(&role_ranges);
	termPQExpBuffer(&tablespace_ranges);
}
