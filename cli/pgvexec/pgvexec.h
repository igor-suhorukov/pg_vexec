/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#ifndef PGVEXEC_H
#define PGVEXEC_H
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include <libpq-fe.h>
#include <stdbool.h>
#include <stdio.h>
#include <signal.h>
#include <stddef.h>
#include <sys/types.h>

#define PGVEXEC_VERSION "0.1.0"
typedef struct { char **items; size_t count; } Names;
typedef struct { char *name, *value; } Parameter;
typedef struct { Names sql, preload; Parameter *params; size_t nparams; } Extensions;
typedef struct {
    char *data, *work, *root, *bindir;
    int lockfd;
    pid_t server_pid;
    bool temporary, started;
    PGconn *conn;
    Extensions extensions;
} Runtime;

typedef struct {
    Runtime runtime;
    Extensions requested;
    char *mode, *separator, *newline, *nullvalue, *insert_table;
    char *input_schema, *input_null, *program_path, *parquet_path;
    FILE *out, *once, *input;
    bool headers, bail, echo, timer, readonly, quit, interactive, copy_markers, nullvalue_set;
    int input_header, parquet_results;
    int errors, exitcode, depth;
} Shell;

extern volatile sig_atomic_t interrupted;
void *allocate(size_t n);
char *duplicate(const char *s);
char *format(const char *fmt, ...);
void report(Shell *s, const char *fmt, ...);
bool runtime_open(Runtime *r, const char *path, const char *bindir, bool readonly, const Extensions *requested);
bool runtime_close(Runtime *r);
bool extension_request(Extensions *e, const char *name);
bool extension_preload(Extensions *e, const char *name);
bool extension_profile(Extensions *e, const char *profile);
bool parameter_request(Extensions *e, const char *spec);
void extensions_free(Extensions *e);
bool extensions_prepare(Runtime *r, const Extensions *requested, char **preload);
bool extensions_activate(Runtime *r, bool readonly);
bool extensions_save(Runtime *r, bool readonly);
bool extensions_list(Shell *s);
bool execute(Shell *s, const char *sql);
bool run_text(Shell *s, const char *text);
bool run_file(Shell *s, FILE *file, bool interactive);
bool dot_command(Shell *s, const char *line);
bool set_mode(Shell *s, const char *name);
bool mount_parquet(Shell *s, const char *table, const char *path);
bool import_json(Shell *s, const char *table, const char *path, bool lines, bool temporary);
bool import_delimited(Shell *s, const char *table, const char *path, char delimiter,
                      int header, const char *schema, const char *nullvalue, bool temporary);
PGresult *io_query(Shell *s, const char *sql, ExecStatusType expected);
PGresult *io_finish(Shell *s, ExecStatusType expected);
bool io_command(Shell *s, const char *sql);
bool io_send(Shell *s, const char *data, int len);
ssize_t io_read(Shell *s, FILE *input, char *buf, size_t cap);
typedef struct ParquetResult ParquetResult;
ParquetResult *parquet_begin(Shell *s, PGresult *r);
bool parquet_row(ParquetResult *writer, PGresult *r, int row);
void parquet_end(ParquetResult *writer, bool complete);
void print_help(FILE *out);

typedef struct Render Render;
Render *render_begin(Shell *s, PGresult *r);
void render_row(Render *v, PGresult *r, int row);
void render_end(Render *v, bool complete);
#endif
