/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include "../../include/vexec_project.h"
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static bool stopped(Shell *s) { return s->quit || interrupted || (s->bail && s->errors); }

bool set_mode(Shell *s, const char *name)
{
    const char *modes[] = {"csv", "json", "jsonlines", "list", "tabs", "line", "column", "table", "box", "duckbox", "markdown", "html", "latex", "quote", "ascii", "insert", "parquet", NULL};
    for (int i = 0; modes[i]; i++) if (!strcmp(name, modes[i])) {
        free(s->mode); s->mode = duplicate(name);
        if (!strcmp(name, "tabs")) { free(s->separator); s->separator = duplicate("\t"); }
        else if (!strcmp(name, "ascii")) { free(s->separator); s->separator = duplicate("\037"); free(s->newline); s->newline = duplicate("\036"); }
        else if (!strcmp(name, "csv")) { free(s->separator); s->separator = duplicate(","); free(s->newline); s->newline = duplicate("\n"); }
        else if (!strcmp(name, "list")) { free(s->separator); s->separator = duplicate("|"); }
        return true;
    }
    report(s, "unsupported output mode: %s", name); return false;
}

static bool copy_input(Shell *s)
{
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    bool ok = true;
    /* A line containing \\. terminates COPY in SQL scripts, as in psql. */
    while (!interrupted && (n = getline(&line, &cap, s->input)) >= 0) {
        if (s->copy_markers && ((n == 3 && !memcmp(line, "\\.\n", 3)) || (n == 4 && !memcmp(line, "\\.\r\n", 4)) || (n == 2 && !memcmp(line, "\\.", 2)))) break;
        if (PQputCopyData(s->runtime.conn, line, (int)n) != 1) { ok = false; break; }
    }
    if (ferror(s->input)) { report(s, "COPY input read failed"); ok = false; }
    free(line);
    if (PQputCopyEnd(s->runtime.conn, interrupted ? "interrupted" : ok ? NULL : "input error") != 1) ok = false;
    return ok;
}

bool execute(Shell *s, const char *sql)
{
    PGconn *c = s->runtime.conn;
    if (!c || !*sql || interrupted) return !interrupted;
    if (s->echo) fprintf(!strcmp(s->mode,"parquet") ? stderr : s->out, "%s%s", sql, sql[strlen(sql)-1] == '\n' ? "" : "\n");
    FILE *saved = s->out;
    if (s->once) { s->out = s->once; s->once = NULL; }
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    bool ok = PQsendQuery(c, sql) != 0;
    if (!ok) report(s, "%s", PQerrorMessage(c));
    if (ok) PQsetSingleRowMode(c);
    Render *render = NULL;
    PGresult *q;
    while (ok) {
        /* Exit is terminal for this private server. Disconnect and fast-stop
         * it during cleanup instead of waiting for an advisory cancel request
         * that can arrive before the query itself and be ignored. */
        if (interrupted) { ok = false; break; }
        while (PQisBusy(c)) {
            if (interrupted) { ok = false; break; }
            struct pollfd fd = {.fd = PQsocket(c), .events = POLLIN};
            int rc = poll(&fd, 1, 100);
            if (rc < 0 && errno != EINTR) { report(s, "poll: %s", strerror(errno)); ok = false; break; }
            if (rc > 0 && !PQconsumeInput(c)) { report(s, "%s", PQerrorMessage(c)); ok = false; break; }
        }
        if (!ok || !(q = PQgetResult(c))) break;
        ExecStatusType status = PQresultStatus(q);
        if (status == PGRES_SINGLE_TUPLE) {
            if (!render) render = render_begin(s, q);
            render_row(render, q, 0);
        } else if (status == PGRES_TUPLES_OK) {
            if (!render) render = render_begin(s, q);
            for (int row = 0; row < PQntuples(q); row++) render_row(render, q, row);
            render_end(render, true); render = NULL;
        } else if (status == PGRES_COPY_IN) {
            copy_input(s);
        } else if (status == PGRES_COPY_OUT) {
            char *buf;
            int n = 0;
            while (!interrupted && (n = PQgetCopyData(c, &buf, 1)) >= 0) {
                if (!n) {
                    struct pollfd fd = {.fd = PQsocket(c), .events = POLLIN};
                    poll(&fd, 1, 100); PQconsumeInput(c);
                    continue;
                }
                if (fwrite(buf, 1, (size_t)n, s->out) != (size_t)n) {
                    interrupted = SIGPIPE;
                }
                PQfreemem(buf);
            }
            if (n == -2) report(s, "%s", PQerrorMessage(c));
        } else if (status != PGRES_COMMAND_OK && status != PGRES_EMPTY_QUERY) {
            report(s, "%s", PQresultErrorMessage(q));
            /* Drain all results, including after a failing statement. */
        }
        PQclear(q);
        if (ferror(s->out)) { interrupted = SIGPIPE; }
    }
    if (render) render_end(render, false);
    if (fflush(s->out) || ferror(s->out)) { report(s, "output write failed"); ok = false; }
    if (s->out != saved) { if (s->out != stdout && fclose(s->out)) report(s, "output close failed"); s->out = saved; }
    if (s->timer) {
        clock_gettime(CLOCK_MONOTONIC, &end);
        fprintf(stderr, "Run Time (s): real %.6f\n", (double)(end.tv_sec-start.tv_sec) + (end.tv_nsec-start.tv_nsec)/1e9);
    }
    return ok;
}

static char *literal(Shell *s, const char *value)
{
    char *v = PQescapeLiteral(s->runtime.conn, value, strlen(value));
    if (!v) { report(s, "%s", PQerrorMessage(s->runtime.conn)); return NULL; }
    return v;
}

static char *identifier(Shell *s, const char *value)
{
    char *v = PQescapeIdentifier(s->runtime.conn, value, strlen(value));
    if (!v) report(s, "%s", PQerrorMessage(s->runtime.conn));
    return v;
}

static char *file_location(Shell *s, const char *path)
{
    if (!strcmp(path, "-") || !strcmp(path, "/dev/stdin")) {
        char *temp = format("%s/input-XXXXXX", s->runtime.work);
        int fd = mkstemp(temp);
        FILE *out = fd < 0 ? NULL : fdopen(fd, "wb");
        if (!out) { if (fd >= 0) close(fd); report(s, "cannot spool stdin: %s", strerror(errno)); free(temp); return NULL; }
        char buf[65536]; size_t n;
        bool ok = true;
        while (!interrupted && (n = fread(buf, 1, sizeof(buf), stdin)))
            if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
        if (ferror(stdin)) ok = false;
        if (fclose(out)) ok = false;
        if (!ok || interrupted) { report(s, "cannot spool stdin"); free(temp); return NULL; }
        return temp;
    }
    if (*path == '/' || strstr(path, "://")) return duplicate(path);
    char *cwd = getcwd(NULL, 0);
    if (!cwd) { report(s, "getcwd: %s", strerror(errno)); return NULL; }
    char *result = format("%s/%s", cwd, path);
    free(cwd); return result;
}

bool mount_parquet(Shell *s, const char *table, const char *path)
{
    char *loc = file_location(s, path);
    char *id = identifier(s, table);
    char *quoted = loc ? literal(s, loc) : NULL;
    bool ok = false;
    if (id && quoted) {
        char *sql = format("SELECT vexec_parquet.column_list(%s)", quoted);
        PGresult *q = PQexec(s->runtime.conn, sql); free(sql);
        if (PQresultStatus(q) != PGRES_TUPLES_OK || !PQntuples(q) || PQgetisnull(q, 0, 0))
            report(s, "cannot determine Parquet columns: %s", PQerrorMessage(s->runtime.conn));
        else {
            sql = format("CREATE TEMP TABLE %s (%s) USING vexec_parquet WITH (location=%s)", id, PQgetvalue(q, 0, 0), quoted);
            int before = s->errors;
            execute(s, sql); free(sql); ok = before == s->errors;
        }
        PQclear(q);
    }
    PQfreemem(id); PQfreemem(quoted); free(loc); return ok;
}

/* Dot arguments use shell-like quoting but never expansion or execution. */
static int words(Shell *s, const char *line, char ***out)
{
    int argc = 0;
    char **argv = allocate((strlen(line) + 1) * sizeof(char *));
    while (*line) {
        while (isspace((unsigned char)*line)) line++;
        if (!*line) break;
        char quote = 0, *arg = allocate(strlen(line) + 1), *p = arg;
        while (*line && (quote || !isspace((unsigned char)*line))) {
            char c = *line++;
            if ((c == '\'' || c == '"') && (!quote || quote == c)) { quote = quote ? 0 : c; continue; }
            if (c == '\\' && quote != '\'' && *line) {
                c = *line++;
                if (c == 'n') c = '\n'; else if (c == 't') c = '\t'; else if (c == 'r') c = '\r';
            }
            *p++ = c;
        }
        if (quote) { report(s, "unterminated quote in dot command"); free(arg); for (int i=0;i<argc;i++) free(argv[i]); free(argv); return -1; }
        *p = 0; argv[argc++] = arg;
    }
    *out = argv; return argc;
}

static bool boolean(Shell *s, const char *v, bool *target)
{
    if (!strcmp(v, "on") || !strcmp(v, "1") || !strcmp(v, "true")) *target = true;
    else if (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "false")) *target = false;
    else { report(s, "expected on or off, got %s", v); return false; }
    return true;
}

static void import_file(Shell *s, int argc, char **argv)
{
    enum {CSV, PARQUET, JSON, JSONL} kind = CSV;
    int header = s->input_header;
    bool csv_options = false;
    const char *schema = s->input_schema, *nullvalue = s->input_null;
    const char *delimiter = ",";
    size_t len = strlen(argv[1]);
    if (len >= 8 && !strcmp(argv[1]+len-8, ".parquet")) kind = PARQUET;
    else if (len >= 5 && !strcmp(argv[1]+len-5, ".json")) kind = JSON;
    else if ((len >= 6 && !strcmp(argv[1]+len-6, ".jsonl")) || (len >= 7 && !strcmp(argv[1]+len-7, ".ndjson"))) kind = JSONL;
    else if (len >= 4 && !strcmp(argv[1]+len-4,".tsv")) delimiter = "\t";
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--parquet")) kind = PARQUET;
        else if (!strcmp(argv[i], "--csv")) kind = CSV;
        else if (!strcmp(argv[i], "--tsv")) { kind = CSV; delimiter = "\t"; }
        else if (!strcmp(argv[i], "--json")) kind = JSON;
        else if (!strcmp(argv[i], "--jsonl") || !strcmp(argv[i], "--ndjson")) kind = JSONL;
        else if (!strcmp(argv[i], "--skip") && i+1 < argc) {
            i++; csv_options = true;
            if (strcmp(argv[i], "0") && strcmp(argv[i], "1")) { report(s, ".import --skip supports 0 or 1 CSV header record"); return; }
            header = !strcmp(argv[i], "1");
        } else if (!strcmp(argv[i], "--header") && i+1 < argc) {
            csv_options = true;
            const char *value = argv[++i]; bool flag;
            if (!strcmp(value,"auto")) header=-1;
            else { if (!boolean(s,value,&flag)) return; header=flag; }
        } else if (!strcmp(argv[i], "--delimiter") && i+1 < argc) { delimiter = argv[++i]; csv_options = true; }
        else if (!strcmp(argv[i], "--schema") && i+1 < argc) { schema = argv[++i]; csv_options = true; }
        else if (!strcmp(argv[i], "--null") && i+1 < argc) { nullvalue = argv[++i]; csv_options = true; }
        else { report(s, "unsupported .import option: %s", argv[i]); return; }
    }
    if ((kind == JSON || kind == JSONL) && csv_options) { report(s, "CSV header, skip and delimiter options do not apply to JSON"); return; }
    if (kind == JSON || kind == JSONL) { import_json(s, argv[2], argv[1], kind == JSONL, false); return; }
    if (kind == PARQUET) {
        char *temp = format("_pgvexec_import_%ld", (long)getpid());
        if (mount_parquet(s, temp, argv[1])) {
            char *id = identifier(s, argv[2]), *src = identifier(s, temp);
            if (id && src) {
                char *reg = literal(s, id);
                char *sql = format("SELECT to_regclass(%s) IS NOT NULL", reg);
                PGresult *q = PQexec(s->runtime.conn, sql);
                bool exists = PQresultStatus(q) == PGRES_TUPLES_OK && !strcmp(PQgetvalue(q, 0, 0), "t");
                free(sql); PQclear(q); PQfreemem(reg);
                sql = exists ? format("INSERT INTO %s SELECT * FROM %s", id, src)
                    : format("CREATE TABLE %s USING vexec_parquet AS SELECT * FROM %s", id, src);
                execute(s, sql); free(sql);
                sql = format("DROP TABLE %s", src); execute(s, sql); free(sql);
            }
            PQfreemem(id); PQfreemem(src);
        }
        free(temp); return;
    }
    if (strlen(delimiter) != 1) { report(s, "CSV delimiter must be one byte"); return; }
    import_delimited(s,argv[2],argv[1],delimiter[0],header,schema,nullvalue,false);
}

bool dot_command(Shell *s, const char *line)
{
    char **v;
    int n = words(s, line, &v);
    if (n <= 0) return n == 0;
    const char *cmd = v[0];
    int before = s->errors;
    if (!strcmp(cmd, ".help")) print_help(s->out);
    else if ((!strcmp(cmd, ".quit") || !strcmp(cmd, ".exit")) && n <= 2) {
        if (n == 2) {
            char *end; long code = strtol(v[1], &end, 10);
            if (*end || code < 0 || code > 255) report(s, "exit code must be 0..255");
            else { s->exitcode = (int)code; s->quit = true; }
        } else s->quit = true;
    }
    else if (!strcmp(cmd, ".version"))
        fprintf(s->out, "pgvexec %s; %s\npg_vexec by %s\n%s\n", PGVEXEC_VERSION,
                PQparameterStatus(s->runtime.conn, "server_version"), VEXEC_AUTHOR, VEXEC_HOMEPAGE);
    else if (!strcmp(cmd, ".mode") && (n == 2 || n == 3)) {
        if (set_mode(s, v[1]) && n == 3) { free(s->insert_table); s->insert_table = duplicate(v[2]); }
    }
    else if ((!strcmp(cmd, ".headers") || !strcmp(cmd, ".header")) && n == 2) boolean(s, v[1], &s->headers);
    else if (!strcmp(cmd, ".bail") && n == 2) boolean(s, v[1], &s->bail);
    else if (!strcmp(cmd, ".echo") && n == 2) boolean(s, v[1], &s->echo);
    else if (!strcmp(cmd, ".timer") && n == 2) boolean(s, v[1], &s->timer);
    else if (!strcmp(cmd, ".separator") && (n == 2 || n == 3)) {
        free(s->separator); s->separator = duplicate(v[1]);
        if (n == 3) { free(s->newline); s->newline = duplicate(v[2]); }
    }
    else if (!strcmp(cmd, ".nullvalue") && n == 2) { free(s->nullvalue); s->nullvalue = duplicate(v[1]); s->nullvalue_set = true; }
    else if (!strcmp(cmd, ".read") && n == 2) {
        FILE *in = fopen(v[1], "r");
        if (!in) report(s, "%s: %s", v[1], strerror(errno));
        else { run_file(s, in, false); fclose(in); }
    }
    else if ((!strcmp(cmd, ".output") && n <= 2) || (!strcmp(cmd, ".once") && n == 2)) {
        FILE *out = n == 1 || !strcmp(v[1], "stdout") ? stdout : fopen(v[1], "w");
        if (!out) report(s, "%s: %s", v[1], strerror(errno));
        else if (!strcmp(cmd, ".once")) { if (s->once && s->once != stdout) fclose(s->once); s->once = out; }
        else { if (s->out != stdout) fclose(s->out); s->out = out; }
    }
    else if (!strcmp(cmd, ".print")) { for (int i=1;i<n;i++) fprintf(s->out, "%s%s", i == 1 ? "" : " ", v[i]); fputc('\n', s->out); }
    else if (!strcmp(cmd, ".cd") && n == 2) { if (chdir(v[1])) report(s, "%s: %s", v[1], strerror(errno)); }
    else if (!strcmp(cmd, ".parquet") && n == 3) mount_parquet(s, v[1], v[2]);
    else if ((!strcmp(cmd,".csv") || !strcmp(cmd,".tsv")) && n==3) import_delimited(s,v[1],v[2],!strcmp(cmd,".tsv")?'\t':',',s->input_header,s->input_schema,s->input_null,true);
    else if ((!strcmp(cmd, ".json") || !strcmp(cmd, ".jsonl")) && n == 3) import_json(s, v[1], v[2], !strcmp(cmd, ".jsonl"), true);
    else if (!strcmp(cmd, ".import") && n >= 3) import_file(s, n, v);
    else if (!strcmp(cmd, ".open") && n <= 3) {
        bool ro = n >= 2 && !strcmp(v[1], "--readonly");
        if ((!ro && n == 3) || (!ro && n >= 2 && !strncmp(v[1], "--", 2)))
            report(s, "usage: .open [--readonly] [WORKSPACE|:memory:]");
        else {
            const char *path = n > (ro ? 2 : 1) ? v[ro ? 2 : 1] : ":memory:";
            Runtime next;
            if (runtime_open(&next, path, s->runtime.bindir, ro, &s->requested)) {
                if (runtime_close(&s->runtime)) { s->runtime = next; s->readonly = ro; }
                else { runtime_close(&next); report(s, "could not close previous workspace"); s->quit = true; }
            }
            else report(s, "could not open workspace");
        }
    }
    else if (!strcmp(cmd, ".show")) fprintf(s->out, "mode: %s\nheaders: %s\nseparator: %s\nnullvalue: %s\nbail: %s\nworkspace: %s\n", s->mode, s->headers ? "on" : "off", s->separator, s->nullvalue, s->bail ? "on" : "off", s->runtime.temporary ? ":memory:" : s->runtime.root);
    else if (!strcmp(cmd, ".databases") && n == 1) execute(s, "SELECT current_database() AS name, current_setting('data_directory') AS directory");
    else if (!strcmp(cmd, ".extensions") && n == 1) extensions_list(s);
    else if ((!strcmp(cmd, ".tables") || !strcmp(cmd, ".schema")) && n <= 2) {
        char *pattern = literal(s, n == 2 ? v[1] : "%");
        if (pattern) {
            const char *query = !strcmp(cmd, ".tables") ?
                "SELECT schemaname AS schema, tablename AS name FROM pg_tables WHERE schemaname NOT IN ('pg_catalog','information_schema','vexec_parquet') AND tablename LIKE %s ORDER BY 1,2" :
                "SELECT format('CREATE TABLE %%I.%%I (%%s) USING %%I;', n.nspname, c.relname, string_agg(format('%%I %%s%%s', a.attname, format_type(a.atttypid,a.atttypmod), CASE WHEN a.attnotnull THEN ' NOT NULL' ELSE '' END), ', ' ORDER BY a.attnum), am.amname) AS definition FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace JOIN pg_am am ON am.oid=c.relam JOIN pg_attribute a ON a.attrelid=c.oid AND a.attnum>0 AND NOT a.attisdropped WHERE c.relkind IN ('r','p') AND n.nspname NOT IN ('pg_catalog','information_schema','vexec_parquet') AND c.relname LIKE %s GROUP BY n.nspname,c.relname,am.amname ORDER BY 1";
            char *sql = format(query, pattern); execute(s, sql); free(sql); PQfreemem(pattern);
        }
    }
    else report(s, "unknown dot command or invalid arguments: %s (see .help)", cmd);
    for (int i=0;i<n;i++) free(v[i]);
    free(v);
    return before == s->errors;
}

/* Find statement boundaries using PostgreSQL quoting, not a split on ';'. */
static size_t boundary(Shell *s, const char *p, bool *has_sql)
{
    enum {NORMAL, SINGLE, DOUBLE, DOLLAR, COMMENT, BLOCK} state = NORMAL;
    size_t dollar_start = 0, dollar_len = 0;
    int nesting = 0;
    bool escape = false;
    const char *strings = PQparameterStatus(s->runtime.conn, "standard_conforming_strings");
    bool legacy_strings = strings && !strcmp(strings, "off");
    *has_sql = false;
    for (size_t i=0;p[i];i++) {
        char c = p[i], next = p[i+1];
        if (state == COMMENT) { if (c == '\n') state = NORMAL; continue; }
        if (state == BLOCK) {
            if (c == '/' && next == '*') { nesting++; i++; }
            else if (c == '*' && next == '/') { if (!--nesting) state = NORMAL; i++; }
            continue;
        }
        if (state == SINGLE || state == DOUBLE) {
            char quote = state == SINGLE ? '\'' : '"';
            if (escape && c == '\\' && next) i++;
            else if (c == quote) { if (next == quote) i++; else state = NORMAL; }
            continue;
        }
        if (state == DOLLAR) {
            if (c == '$' && !strncmp(p+i, p+dollar_start, dollar_len)) { i += dollar_len-1; state = NORMAL; }
            continue;
        }
        if (c == '-' && next == '-') { state = COMMENT; i++; continue; }
        if (c == '/' && next == '*') { state = BLOCK; nesting = 1; i++; continue; }
        if (c == ';') return i+1;
        if (!isspace((unsigned char)c)) *has_sql = true;
        if (c == '\'') { state = SINGLE; escape = legacy_strings || (i > 0 && (p[i-1] == 'e' || p[i-1] == 'E') && (i < 2 || !(isalnum((unsigned char)p[i-2]) || p[i-2] == '_'))); }
        else if (c == '"') { state = DOUBLE; escape = false; }
        else if (c == '$' && (i == 0 || !(isalnum((unsigned char)p[i-1]) || p[i-1] == '_' || p[i-1] == '$'))) {
            size_t j = i+1;
            if (p[j] == '_' || isalpha((unsigned char)p[j])) while (p[j] == '_' || isalnum((unsigned char)p[j])) j++;
            if (p[j] == '$') { dollar_start=i; dollar_len=j-i+1; state=DOLLAR; i=j; }
        }
    }
    return 0;
}

static bool process_line(Shell *s, const char *line, char **pending)
{
    bool has_sql;
    boundary(s, *pending, &has_sql);
    if (!has_sql && line[0] == '.') { **pending = 0; return dot_command(s, line); }
    size_t old = strlen(*pending), add = strlen(line);
    char *next = realloc(*pending, old+add+1);
    if (!next) { perror("pgvexec: allocation"); exit(1); }
    memcpy(next+old, line, add+1); *pending=next;
    size_t end;
    while (!stopped(s) && (end=boundary(s, *pending, &has_sql))) {
        char saved=(*pending)[end]; (*pending)[end]=0;
        if (has_sql) execute(s, *pending);
        (*pending)[end]=saved;
        memmove(*pending, *pending+end, strlen(*pending+end)+1);
    }
    return !stopped(s);
}

bool run_file(Shell *s, FILE *file, bool interactive)
{
    if (++s->depth > 16) { s->depth--; report(s, ".read nesting exceeds 16"); return false; }
    FILE *saved=s->input; s->input=file;
    bool markers=s->copy_markers; s->copy_markers=true;
    char *line=NULL, *pending=duplicate(""); size_t cap=0;
    int before=s->errors;
    while (!stopped(s)) {
        if (interactive) { fprintf(stderr, "%s", *pending ? "...> " : "pgvexec> "); fflush(stderr); }
        if (getline(&line, &cap, file) < 0) break;
        process_line(s, line, &pending);
    }
    bool has_sql; boundary(s, pending, &has_sql);
    if (!stopped(s) && has_sql) execute(s, pending);
    if (ferror(file) && !interrupted) report(s, "input read failed: %s", strerror(errno));
    free(line); free(pending); s->input=saved; s->copy_markers=markers; s->depth--;
    return before==s->errors;
}

bool run_text(Shell *s, const char *text)
{
    /* Text arguments contain SQL, not COPY data; COPY consumes shell.input. */
    char *copy=duplicate(text), *p=copy, *pending=duplicate("");
    int before=s->errors;
    while (*p && !stopped(s)) {
        char *end=strchr(p, '\n');
        if (end) {
            char saved=end[1]; end[1]=0;
            process_line(s, p, &pending); end[1]=saved; p=end+1;
        } else { process_line(s, p, &pending); break; }
    }
    bool has_sql; boundary(s, pending, &has_sql);
    if (!stopped(s) && has_sql) execute(s, pending);
    free(copy); free(pending); return before==s->errors;
}
