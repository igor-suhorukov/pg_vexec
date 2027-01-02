/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef PG_DUMP_PARQUET_COLUMNAR_H
#define PG_DUMP_PARQUET_COLUMNAR_H

#include "pg_backup.h"
#include "pqexpbuffer.h"

extern void global_option(const char *name);
extern bool configure_globals(void);
extern void write_globals(Archive *archive, int fd);
extern void send_block(int fd, const void *data, size_t len);
extern void check_object_size(PGconn *conn, Oid oid, int fd, int64 offset);
extern void append_object_notes(PQExpBuffer header, Oid oid);
extern Archive *large_object_archive(Archive *source, int fd, bool separate);
extern int	decode_large_objects(void);
extern void columnar_option(const char *name, const char *value);
pg_noreturn extern void restore_tables(int argc, char **argv);
extern void export_tables(Archive *archive, const char *argv0,
						  const char *format, const char *destination,
						  bool compression_given);

#endif
