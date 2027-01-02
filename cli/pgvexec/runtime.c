/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

volatile sig_atomic_t interrupted;

void *allocate(size_t n)
{
    void *p = calloc(1, n ? n : 1);
    if (!p) { perror("pgvexec: allocation"); exit(1); }
    return p;
}

char *duplicate(const char *s)
{
    char *p = strdup(s);
    if (!p) { perror("pgvexec: allocation"); exit(1); }
    return p;
}

char *format(const char *fmt, ...)
{
    if (!fmt) { fputs("pgvexec: missing format string\n", stderr); exit(1); }
    va_list a, b;
    va_start(a, fmt);
    va_copy(b, a);
    int n = vsnprintf(NULL, 0, fmt, a);
    va_end(a);
    if (n < 0) { fputs("pgvexec: formatting failed\n", stderr); exit(1); }
    char *p = allocate((size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, b);
    va_end(b);
    return p;
}

void report(Shell *s, const char *fmt, ...)
{
    va_list a;
    fputs("pgvexec: ", stderr);
    va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a);
    fputc('\n', stderr);
    s->errors++;
}

/* No shell expansion: paths, SQL and user arguments are never shell code. */
static pid_t spawn(char *const args[], const char *log, bool server)
{
    fflush(NULL);
#ifdef __linux__
    pid_t parent = getpid();
#endif
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        if (server) {
            setpgid(0, 0);
#ifdef __linux__
            /* Also stop the server if its supervising CLI is killed. */
            if (prctl(PR_SET_PDEATHSIG, SIGINT) < 0 || getppid() != parent) _exit(126);
#endif
        }
        signal(SIGINT, server ? SIG_DFL : SIG_IGN);
        signal(SIGTERM, SIG_DFL);
        int fd = open(log, O_WRONLY | O_CREAT | O_APPEND, 0600);
        int in = open("/dev/null", O_RDONLY);
        if (fd < 0 || in < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0 || dup2(in, 0) < 0)
            _exit(126);
        close(fd); close(in);
        execv(args[0], args);
        perror(args[0]); _exit(127);
    }
    return pid;
}

static int child(char *const args[], const char *log)
{
    pid_t pid = spawn(args, log, false);
    if (pid < 0) return -1;
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void show_log(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[2048];
    while (fgets(buf, sizeof(buf), f)) fputs(buf, stderr);
    fclose(f);
}

static int remove_entry(const char *p, const struct stat *st, int kind, struct FTW *f)
{
    (void)st; (void)kind; (void)f;
    return remove(p);
}

static bool command_ok(PGconn *conn, const char *sql)
{
    PGresult *q = PQexec(conn, sql);
    bool ok = PQresultStatus(q) == PGRES_COMMAND_OK || PQresultStatus(q) == PGRES_TUPLES_OK;
    if (!ok) fprintf(stderr, "pgvexec: %s", PQerrorMessage(conn));
    PQclear(q);
    return ok;
}

bool runtime_close(Runtime *r)
{
    bool stopped = true;
    if (r->conn) { PQfinish(r->conn); r->conn = NULL; }
    if (r->started) {
        int status;
        pid_t done = waitpid(r->server_pid, &status, WNOHANG);
        if (done == 0) {
            kill(r->server_pid, SIGINT); /* PostgreSQL's fast shutdown. */
            struct timespec pause = {.tv_nsec = 100000000};
            for (int i = 0; i < 300 && done == 0; i++) {
                nanosleep(&pause, NULL);
                done = waitpid(r->server_pid, &status, WNOHANG);
                if (done < 0 && errno == EINTR) done = 0;
                /* A request immediately after fork can reach the inherited
                 * CLI handler before exec resets it. Retry until the owned
                 * child has exited and been reaped. */
                if (done == 0 && i % 5 == 0) kill(r->server_pid, SIGINT);
            }
        }
        if (done == 0 || (done < 0 && errno != ECHILD)) {
            fprintf(stderr, "pgvexec: could not stop PostgreSQL; preserving %s and %s\n", r->data, r->work);
            /* Never remove storage or a live server's socket on stop failure. */
            stopped = false;
        }
        r->started = false;
    }
    if (stopped && r->temporary && r->root && nftw(r->root, remove_entry, 16, FTW_DEPTH | FTW_PHYS)) {
        fprintf(stderr, "pgvexec: cannot remove temporary workspace %s: %s\n", r->root, strerror(errno));
        stopped = false;
    }
    if (stopped && r->work && nftw(r->work, remove_entry, 16, FTW_DEPTH | FTW_PHYS)) {
        fprintf(stderr, "pgvexec: cannot remove temporary runtime %s: %s\n", r->work, strerror(errno));
        stopped = false;
    }
    if (r->lockfd >= 0) close(r->lockfd);
    r->lockfd = -1;
    free(r->root); free(r->work); free(r->data); free(r->bindir);
    r->root = r->work = r->data = r->bindir = NULL;
    extensions_free(&r->extensions);
    return stopped;
}

bool runtime_open(Runtime *r, const char *path, const char *bindir, bool readonly, const Extensions *requested)
{
    memset(r, 0, sizeof(*r)); r->lockfd = -1;
    if (geteuid() == 0) {
        fputs("pgvexec: run as an unprivileged user; PostgreSQL cannot run as root\n", stderr);
        return false;
    }
    r->bindir = duplicate(bindir);
    r->temporary = !path || !strcmp(path, ":memory:") || !*path;
    if (readonly && r->temporary) {
        fputs("pgvexec: -readonly requires an existing workspace directory\n", stderr);
        goto fail;
    }
    r->work = duplicate("/tmp/pgvexec-run-XXXXXX");
    if (!mkdtemp(r->work)) { perror("pgvexec: mkdtemp"); free(r->work); r->work = NULL; goto fail; }
    bool fresh = r->temporary;
    if (r->temporary) {
        r->root = duplicate("/tmp/pgvexec-db-XXXXXX");
        if (!mkdtemp(r->root)) { perror("pgvexec: mkdtemp"); free(r->root); r->root = NULL; goto fail; }
    } else {
        struct stat st;
        if (lstat(path, &st) < 0 && errno == ENOENT && !readonly) {
            if (mkdir(path, 0700) < 0) { perror(path); goto fail; }
            fresh = true;
        } else if (lstat(path, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) {
            fputs("pgvexec: workspace must be an owned directory with permissions 0700\n", stderr);
            goto fail;
        }
        r->root = realpath(path, NULL);
        if (!r->root) { perror(path); goto fail; }
    }
    char *marker = format("%s/PGVEXEC", r->root);
    int m = open(marker, O_RDWR | O_NOFOLLOW | (fresh ? O_CREAT | O_EXCL : 0), 0600);
    free(marker);
    if (m < 0) { fputs("pgvexec: not a pgvexec workspace (use a new directory)\n", stderr); goto fail; }
    r->lockfd = m;
    fcntl(m, F_SETFD, FD_CLOEXEC);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fcntl(m, F_SETLK, &lock) < 0) {
        fputs("pgvexec: workspace is already in use\n", stderr); goto fail;
    }
    if (fresh && write(m, "pgvexec 1\n", 10) != 10) { perror("pgvexec: workspace marker"); goto fail; }
    char signature[11] = {0};
    if (pread(m, signature, 10, 0) != 10 || strcmp(signature, "pgvexec 1\n")) {
        fputs("pgvexec: unsupported workspace format\n", stderr); goto fail;
    }
    r->data = format("%s/data", r->root);
    /* A missing dependency can leave a newly marked workspace uninitialized.
     * Permit retry after its packages have been installed. */
    struct stat data_stat;
    if (!readonly && lstat(r->data,&data_stat)<0 && errno==ENOENT) fresh=true;
    char *preload = NULL;
    if (!extensions_prepare(r, requested, &preload)) goto fail;
    char *log = format("%s/launcher.log", r->work);
    char *init = format("%s/initdb", bindir);
    if (fresh) {
        char *args[] = {init, "-D", r->data, "-U", "postgres", "--auth=trust", "--locale=C", "--encoding=UTF8", "--no-instructions", NULL};
        if (child(args, log)) {
            fputs("pgvexec: initdb failed\n", stderr); show_log(log);
            free(log); free(init); free(preload); goto fail;
        }
    }
    free(init);
    if (interrupted) { free(log); free(preload); goto fail; }
    char *server = format("%s/postgres", bindir);
    char *serverlog = format("%s/postgres.log", r->work);
    char *pidfile = format("%s/postmaster.pid", r->data);
    bool occupied = access(pidfile, F_OK) == 0;
    free(pidfile);
    if (occupied) {
        fputs("pgvexec: workspace contains postmaster.pid; inspect its existing server before opening it\n", stderr);
        free(server); free(serverlog); free(log); free(preload); goto fail;
    }
    char *socket = format("unix_socket_directories=%s", r->work);
    char *args[] = {server, "-D", r->data, "-c", "listen_addresses=", "-c", socket,
        "-c", "unix_socket_permissions=0700", "-c", preload,
        "-c", "vexec.mode=auto", "-c", "max_connections=8", "-c", r->temporary ? "fsync=off" : "fsync=on",
        "-c", r->temporary ? "synchronous_commit=off" : "synchronous_commit=on", "-c", r->temporary ? "full_page_writes=off" : "full_page_writes=on", NULL};
    r->server_pid = spawn(args, serverlog, true);
    r->started = r->server_pid > 0;
    free(server); free(socket); free(preload);
    if (!r->started) { perror("pgvexec: fork postgres"); free(log); free(serverlog); goto fail; }
    const char *keys[] = {"host", "port", "user", "dbname", "connect_timeout", "application_name", "options", NULL};
    const char *values[] = {r->work, "5432", "postgres", "postgres", "1", "pgvexec", "", NULL};
    struct timespec pause = {.tv_nsec = 100000000};
    for (int i = 0; i < 300 && !interrupted; i++) {
        int status;
        if (waitpid(r->server_pid, &status, WNOHANG) == r->server_pid) { r->started = false; break; }
        r->conn = PQconnectdbParams(keys, values, 0);
        if (PQstatus(r->conn) == CONNECTION_OK) break;
        PQfinish(r->conn); r->conn = NULL;
        nanosleep(&pause, NULL);
    }
    if (!r->conn) {
        fputs("pgvexec: PostgreSQL startup failed (PostgreSQL 19, vexec and vexec_parquet must be installed)\n", stderr);
        show_log(log); show_log(serverlog);
    }
    free(log); free(serverlog);
    if (!r->conn || interrupted) goto fail;
    if (PQserverVersion(r->conn) / 10000 != 19) {
        fputs("pgvexec: this version requires PostgreSQL 19\n", stderr); goto fail;
    }
    /* Keep all file references in the caller's working directory. */
    if (!command_ok(r->conn, "SET client_min_messages=warning; SET standard_conforming_strings=on; SET timezone='UTC';")) goto fail;
    if (!extensions_activate(r, readonly) || !extensions_save(r, readonly)) goto fail;
    if (readonly && !command_ok(r->conn, "SET default_transaction_read_only=on")) goto fail;
    return true;
fail:
    runtime_close(r);
    return false;
}
