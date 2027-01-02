/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include <errno.h>
#include <poll.h>
#include <string.h>

/* Internal statements do not consume .once, echo input, or print results.
 * Poll rather than PQexec so signals can terminate a long import promptly. */
PGresult *io_finish(Shell *s, ExecStatusType expected)
{
    PGconn *c = s->runtime.conn;
    PGresult *result = NULL;
    bool failed = false;
    while (!interrupted) {
        while (PQisBusy(c) && !interrupted) {
            struct pollfd fd = {.fd = PQsocket(c), .events = POLLIN};
            int rc = poll(&fd, 1, 100);
            if (rc < 0 && errno != EINTR) { report(s, "input poll: %s", strerror(errno)); goto fail; }
            if (rc > 0 && !PQconsumeInput(c)) { report(s, "SQL: %s", PQerrorMessage(c)); goto fail; }
        }
        if (interrupted) break;
        PGresult *q = PQgetResult(c);
        if (!q) {
            if (!failed) return result;
            break;
        }
        ExecStatusType status = PQresultStatus(q);
        if (status == expected) {
            PQclear(result); result = q;
            if (status == PGRES_COPY_IN) return result;
        } else {
            report(s, "SQL: %s", PQresultErrorMessage(q));
            PQclear(q); failed = true;
        }
    }
fail:
    PQclear(result);
    return NULL;
}

PGresult *io_query(Shell *s, const char *sql, ExecStatusType expected)
{
    if (interrupted) return NULL;
    if (!PQsendQuery(s->runtime.conn, sql)) {
        report(s, "SQL: %s", PQerrorMessage(s->runtime.conn));
        return NULL;
    }
    return io_finish(s, expected);
}

bool io_command(Shell *s, const char *sql)
{
    PGresult *q = io_query(s, sql, PGRES_COMMAND_OK);
    bool ok = q != NULL;
    PQclear(q); return ok;
}

bool io_send(Shell *s, const char *data, int len)
{
    return !interrupted && PQputCopyData(s->runtime.conn, data, len) == 1;
}

/* A blocking stdio read can start just after a signal was handled and then
 * wait forever for an open producer. Nonblocking reads plus bounded polling
 * also preserve any bytes already buffered by the SQL script reader. */
ssize_t io_read(Shell *s, FILE *input, char *buf, size_t cap)
{
    while (!interrupted) {
        errno = 0;
        size_t n = fread(buf, 1, cap, input);
        int error = errno;
        if (ferror(input)) {
            if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR) clearerr(input);
            else { report(s, "input read failed: %s", strerror(error)); return -1; }
        }
        if (n) return (ssize_t)n;
        if (feof(input)) return 0;
        struct pollfd fd = {.fd = fileno(input), .events = POLLIN};
        if (poll(&fd, 1, 100) < 0 && errno != EINTR) {
            report(s, "input poll failed: %s", strerror(errno)); return -1;
        }
    }
    return 0;
}
