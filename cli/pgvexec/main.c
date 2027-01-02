/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026-2027 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include "../../include/vexec_project.h"
#include <errno.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef PG_BINDIR
#define PG_BINDIR "/usr/local/pgsql/bin"
#endif

static Shell shell;
static void cleanup(void) { runtime_close(&shell.runtime); }
static void on_signal(int sig) { interrupted = sig; }

void print_help(FILE *out)
{
    fputs("Usage: pgvexec [OPTIONS] [WORKSPACE|:memory:] [SQL]\n"
          "Local PostgreSQL 19 SQL with vexec and vexec_parquet.\n"
          "Without WORKSPACE, a private temporary cluster is removed on exit.\n\n"
          "DuckDB-compatible options (processed in order):\n"
          "  -c SQL, -s SQL          Execute SQL or dot commands and exit\n"
          "  -cmd SQL                Execute before reading stdin\n"
          "  -init FILE              Read startup script before commands\n"
          "  -no-init                Skip startup script (~/.pgvexecrc by default)\n"
          "  -no-stdin               Exit after processing options\n"
          "  -csv -json -jsonlines -list -tabs -line -column -table\n"
          "  -box -duckbox -markdown -html -latex -quote -ascii\n"
          "  -insert TABLE           Output INSERT statements\n"
          "  -header, -noheader      Enable/disable column headers\n"
          "  -separator TEXT         Column separator for list output\n"
          "  -newline TEXT           Row separator for list/CSV output\n"
          "  -nullvalue TEXT         NULL display (CSV default: empty unquoted field)\n"
          "  -bail -echo             Stop on errors / echo input\n"
          "  -batch -interactive     Disable/enable prompts\n"
          "  -readonly               Open existing workspace; SQL read-only by default\n"
          "  -help, -version         Show help/version\n\n"
          "Additional options:\n"
          "  --pg-bindir DIR         PostgreSQL binaries (or PGVEXEC_BINDIR)\n"
          "  --extension NAME       Enable an installed extension (repeatable)\n"
          "  --profile NAME         base, vector, gis, ml or full (repeatable)\n"
          "  --param NAME=VALUE     Pass a named value to UDFs (repeatable)\n"
          "  --preload LIB          Preload an installed library (repeatable)\n"
          "  --list-extensions      List available/enabled extensions and integration\n"
          "  --parquet TABLE=PATH    Attach external Parquet without importing it\n"
          "  --read-json TABLE=PATH  Read JSON object/array into a temporary table\n"
          "  --read-jsonl TABLE=PATH Read JSONL/NDJSON into a temporary table\n"
          "  --read-csv TABLE=PATH   Read CSV, inferring names and types\n"
          "  --read-tsv TABLE=PATH   Read tab-delimited CSV\n"
          "  --input-header auto|true|false  Input header handling (default: auto)\n"
          "  --schema SQL           Explicit input column definitions\n"
          "  --null TEXT            Unquoted input NULL marker (default: empty)\n"
          "  --output-format MODE   Select output mode, including parquet\n"
          "  --write-parquet FILE   Export one result atomically; - writes stdout\n"
          "                         Use - or /dev/stdin as PATH for piped data\n\n"
          "Dot commands:\n"
          "  .help  .quit [CODE]  .exit [CODE]  .version  .show\n"
          "  .mode MODE [TABLE]  .headers on|off  .separator COL [ROW]\n"
          "  .nullvalue TEXT  .bail on|off  .echo on|off  .timer on|off\n"
          "  .read FILE  .output [FILE|stdout]  .once FILE  .print TEXT...\n"
          "  .open [--readonly] [WORKSPACE|:memory:]  .cd DIRECTORY\n"
          "  .tables [LIKE_PATTERN]  .schema [LIKE_PATTERN]  .databases  .extensions\n"
          "  .parquet TABLE PATH    Attach file, directory, glob or S3 URI\n"
          "  .json TABLE PATH       Read a JSON object or array of objects\n"
          "  .jsonl TABLE PATH      Read JSONL/NDJSON objects, one per line\n"
          "  .csv TABLE PATH        Read CSV with optional schema inference\n"
          "  .tsv TABLE PATH        Read tab-delimited CSV\n"
          "  .import FILE TABLE [--csv|--tsv|--parquet|--json|--jsonl]\n"
          "                     [--header auto|true|false] [--schema SQL]\n"
          "                     [--delimiter CHAR] [--null TEXT] [--skip 0|1]\n\n"
          "Use PostgreSQL SQL, including COPY ... FROM STDIN / TO STDOUT.\n"
          "SQL stdin and data stdin share one stream; use -c/-cmd for piped data.\n"
          "Workspace is a PostgreSQL directory, not a DuckDB database file.\n", out);
}

typedef struct { char *name; const char *value; } Argument;

static bool takes_value(const char *n)
{
    const char *names[] = {"c", "s", "cmd", "init", "separator", "newline", "nullvalue", "insert", "pg-bindir", "parquet", "read-json", "read-jsonl", "read-csv", "read-tsv", "schema", "null", "output-format", "write-parquet", "input-header", "extension", "profile", "preload", "param", NULL};
    for (int i = 0; names[i]; i++) if (!strcmp(n, names[i])) return true;
    return false;
}

static bool known_flag(const char *n)
{
    const char *names[] = {"csv", "json", "jsonlines", "list", "tabs", "line", "column", "table", "box", "duckbox", "markdown", "html", "latex", "quote", "ascii", "header", "noheader", "bail", "echo", "batch", "interactive", "readonly", "no-init", "no-stdin", "list-extensions", NULL};
    for (int i = 0; names[i]; i++) if (!strcmp(n, names[i])) return true;
    return false;
}

int main(int argc, char **argv)
{
    setlocale(LC_CTYPE, "");
    shell.runtime.lockfd = -1;
    shell.out = stdout; shell.input = stdin;
    shell.mode = duplicate("duckbox"); shell.separator = duplicate("|");
    shell.newline = duplicate("\n"); shell.nullvalue = duplicate("NULL");
    shell.insert_table = duplicate("table"); shell.headers = true;
    shell.input_header = -1; shell.input_null = duplicate("");
    shell.program_path = realpath(argv[0], NULL);
    shell.interactive = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    Argument *args = allocate((size_t)argc * sizeof(*args));
    int count = 0, positional = 0, result = 0;
    char *default_init = NULL;
    const char *path = NULL, *init = NULL;
    const char *bindir = getenv("PGVEXEC_BINDIR");
    if (!bindir || !*bindir) bindir = PG_BINDIR;
    bool no_init = false, no_stdin = false, end_options = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!end_options && !strcmp(a, "--")) { end_options = true; continue; }
        if (!end_options && a[0] == '-' && a[1]) {
            while (*a == '-') a++;
            char *name = duplicate(a), *eq = strchr(name, '=');
            const char *value = NULL;
            if (eq) { *eq = 0; value = eq + 1; }
            if (!strcmp(name, "help") || !strcmp(name, "h")) { print_help(stdout); free(name); goto done; }
            if (!strcmp(name, "version")) {
                printf("pgvexec %s (PostgreSQL SQL)\npg_vexec by %s\n%s\n",
                       PGVEXEC_VERSION, VEXEC_AUTHOR, VEXEC_HOMEPAGE);
                free(name);
                goto done;
            }
            if (takes_value(name)) {
                if (!value && i + 1 < argc) value = argv[++i];
                if (!value) { fprintf(stderr, "pgvexec: -%s requires an argument\n", name); free(name); result=2; goto done; }
            } else if (!known_flag(name) || value) {
                fprintf(stderr, "pgvexec: unsupported option: %s (see -help)\n", argv[i]); free(name); result=2; goto done;
            }
            args[count++] = (Argument){name, value};
            if ((!strcmp(name,"extension") && !extension_request(&shell.requested,value)) ||
                (!strcmp(name,"profile") && !extension_profile(&shell.requested,value)) ||
                (!strcmp(name,"preload") && !extension_preload(&shell.requested,value)) ||
                (!strcmp(name,"param") && !parameter_request(&shell.requested,value))) { result=2; goto done; }
            if (!strcmp(name, "pg-bindir")) bindir = value;
            if (!strcmp(name, "init")) init = value;
            if (!strcmp(name, "no-init")) no_init = true;
            if (!strcmp(name, "readonly")) shell.readonly = true;
            if (!strcmp(name, "c") || !strcmp(name, "s") || !strcmp(name, "no-stdin") || !strcmp(name,"list-extensions")) no_stdin = true;
        } else {
            if (positional++ == 0) path = a;
            else if (positional == 2) { args[count++] = (Argument){duplicate("c"), a}; no_stdin = true; }
            else { fputs("pgvexec: too many positional arguments\n", stderr); result=2; goto done; }
        }
    }
    struct sigaction sa = {0};
    sa.sa_handler = on_signal; sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
    /* EPIPE is handled as an output error, so a closed pipe still cleans up. */
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    atexit(cleanup);
    if (!runtime_open(&shell.runtime, path, bindir, shell.readonly, &shell.requested)) { result=1; goto done; }
    if (!no_init) {
        if (!init && getenv("HOME")) { default_init = format("%s/.pgvexecrc", getenv("HOME")); init = default_init; }
        if (init) {
            FILE *f = fopen(init, "r");
            if (f) { run_file(&shell, f, false); fclose(f); }
            else if (!default_init || errno != ENOENT) { report(&shell, "%s: %s", init, strerror(errno)); shell.quit = true; }
        }
    }
    for (int i = 0; i < count && !shell.quit && !interrupted && !(shell.bail && shell.errors); i++) {
        char *n = args[i].name;
        const char *v = args[i].value;
        if (!strcmp(n, "c") || !strcmp(n, "s") || !strcmp(n, "cmd")) run_text(&shell, v);
        else if (!strcmp(n,"list-extensions")) extensions_list(&shell);
        else if (!strcmp(n,"extension") || !strcmp(n,"profile") || !strcmp(n,"preload") || !strcmp(n,"param")) { /* Applied before startup. */ }
        else if (!strcmp(n, "header")) shell.headers = true;
        else if (!strcmp(n, "noheader")) shell.headers = false;
        else if (!strcmp(n, "bail")) shell.bail = true;
        else if (!strcmp(n, "echo")) shell.echo = true;
        else if (!strcmp(n, "batch")) shell.interactive = false;
        else if (!strcmp(n, "interactive")) shell.interactive = true;
        else if (!strcmp(n, "separator")) { free(shell.separator); shell.separator = duplicate(v); }
        else if (!strcmp(n, "newline")) { free(shell.newline); shell.newline = duplicate(v); }
        else if (!strcmp(n, "nullvalue")) { free(shell.nullvalue); shell.nullvalue = duplicate(v); shell.nullvalue_set = true; }
        else if (!strcmp(n, "schema")) { free(shell.input_schema); shell.input_schema = duplicate(v); }
        else if (!strcmp(n, "null")) { free(shell.input_null); shell.input_null = duplicate(v); }
        else if (!strcmp(n, "input-header")) {
            if (!strcmp(v, "auto")) shell.input_header = -1;
            else if (!strcmp(v,"true") || !strcmp(v,"on") || !strcmp(v,"1")) shell.input_header = 1;
            else if (!strcmp(v,"false") || !strcmp(v,"off") || !strcmp(v,"0")) shell.input_header = 0;
            else report(&shell, "--header expects auto, true or false");
        }
        else if (!strcmp(n, "output-format")) set_mode(&shell, v);
        else if (!strcmp(n, "write-parquet")) { set_mode(&shell, "parquet"); free(shell.parquet_path); shell.parquet_path = duplicate(v); }
        else if (!strcmp(n, "insert")) { set_mode(&shell, "insert"); free(shell.insert_table); shell.insert_table = duplicate(v); }
        else if (!strcmp(n, "parquet") || !strcmp(n, "read-json") || !strcmp(n, "read-jsonl") || !strcmp(n, "read-csv") || !strcmp(n, "read-tsv")) {
            char *spec = duplicate(v), *eq = strchr(spec, '=');
            if (!eq || eq == spec || !eq[1]) report(&shell, "--%s expects TABLE=PATH", n);
            else {
                *eq++ = 0;
                if (!strcmp(n, "parquet")) mount_parquet(&shell, spec, eq);
                else if (!strcmp(n,"read-csv") || !strcmp(n,"read-tsv")) import_delimited(&shell,spec,eq,!strcmp(n,"read-tsv")?'\t':',',shell.input_header,shell.input_schema,shell.input_null,true);
                else import_json(&shell, spec, eq, !strcmp(n, "read-jsonl"), true);
            }
            free(spec);
        }
        else if (strcmp(n, "readonly") && strcmp(n, "init") && strcmp(n, "no-init") && strcmp(n, "no-stdin") && strcmp(n, "pg-bindir")) set_mode(&shell, n);
    }
    if (!no_stdin && !shell.quit && !interrupted && !(shell.bail && shell.errors)) {
        if (shell.interactive) fprintf(stderr, "pgvexec %s — PostgreSQL 19 + pg_vexec + Parquet\n.help for help\n", PGVEXEC_VERSION);
        run_file(&shell, stdin, shell.interactive);
    }
done:
    if (!result && !interrupted && !strcmp(shell.mode,"parquet") && !shell.parquet_results)
        report(&shell,"Parquet output requires a query returning a result set");
    free(default_init);
    if (fflush(shell.out) || ferror(shell.out)) report(&shell, "output write failed: %s", strerror(errno));
    if (shell.out != stdout && fclose(shell.out)) report(&shell, "output close failed");
    if (shell.once && shell.once != stdout) fclose(shell.once);
    for (int i = 0; i < count; i++) free(args[i].name);
    free(args); free(shell.mode); free(shell.separator); free(shell.newline); free(shell.nullvalue); free(shell.insert_table);
    free(shell.input_schema); free(shell.input_null); free(shell.program_path); free(shell.parquet_path);
    extensions_free(&shell.requested);
    if (!runtime_close(&shell.runtime)) shell.errors++;
    return interrupted ? 128 + interrupted : result ? result : shell.exitcode ? shell.exitcode : shell.errors ? 1 : 0;
}
