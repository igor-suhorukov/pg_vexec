/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* CSV is only the COPY transport. PostgreSQL parses the unmodified JSON;
 * doubling quotes protects newlines, backslashes, tabs and COPY markers. */
static bool send_quoted(Shell *s, const char *data, size_t len)
{
    char buf[65536]; int used = 0;
    for (size_t i = 0; i < len; i++) {
        if (!data[i]) { report(s, "JSON input contains a zero byte"); return false; }
        if (used + 2 > (int)sizeof(buf)) {
            if (!io_send(s, buf, used)) return false;
            used = 0;
        }
        if (data[i] == '"') buf[used++] = '"';
        buf[used++] = data[i];
    }
    return !used || io_send(s, buf, used);
}

static bool send_line(Shell *s, const char *line, size_t len)
{
    size_t first = 0;
    while (first < len && isspace((unsigned char)line[first])) first++;
    return first == len || (io_send(s, "\"", 1) && send_quoted(s, line, len) && io_send(s, "\"\n", 2));
}

static bool copy_jsonl(Shell *s, FILE *input)
{
    char buf[65536], *line = NULL;
    size_t used = 0, capacity = 0;
    ssize_t n;
    bool ok = true;
    while (ok && (n = io_read(s, input, buf, sizeof(buf))) > 0) {
        size_t offset = 0;
        while (ok && offset < (size_t)n) {
            char *end = memchr(buf + offset, '\n', (size_t)n - offset);
            size_t len = end ? (size_t)(end - buf) - offset + 1 : (size_t)n - offset;
            if (len > SIZE_MAX - used) { report(s, "JSONL record is too large"); ok = false; break; }
            size_t need = used + len;
            if (need > capacity) {
                size_t next = capacity ? capacity : sizeof(buf);
                while (next < need) next = next > SIZE_MAX / 2 ? need : next * 2;
                char *grown = realloc(line, next);
                if (!grown) { report(s, "cannot allocate JSONL record buffer"); ok = false; break; }
                line = grown; capacity = next;
            }
            memcpy(line + used, buf + offset, len); used += len; offset += len;
            if (end) { ok = send_line(s, line, used); used = 0; }
        }
    }
    if (ok && n < 0) ok = false;
    if (ok && used && !interrupted) ok = send_line(s, line, used);
    free(line); return ok;
}

static bool copy_documents(Shell *s, FILE *input, bool lines, const char *raw)
{
    char *sql = format("COPY %s(doc) FROM STDIN WITH (FORMAT csv)", raw);
    PGresult *q = io_query(s, sql, PGRES_COPY_IN);
    free(sql);
    if (!q) return false;
    PQclear(q);
    int flags = fcntl(fileno(input), F_GETFL);
    bool ok = flags >= 0 && fcntl(fileno(input), F_SETFL, flags | O_NONBLOCK) == 0;
    if (!ok) report(s, "cannot configure JSON input: %s", strerror(errno));
    else if (lines) ok = copy_jsonl(s, input);
    else {
        char buf[65536]; ssize_t len = 0;
        ok = io_send(s, "\"", 1);
        while (ok && (len = io_read(s, input, buf, sizeof(buf))) > 0)
            ok = send_quoted(s, buf, (size_t)len);
        if (len < 0) ok = false;
        if (ok && !interrupted) ok = io_send(s, "\"\n", 2);
    }
    if (flags >= 0 && fcntl(fileno(input), F_SETFL, flags) < 0) { report(s, "cannot restore JSON input flags: %s", strerror(errno)); ok = false; }
    if (interrupted) return false;
    if (PQputCopyEnd(s->runtime.conn, ok ? NULL : "JSON input read or transport error") != 1) {
        report(s, "JSON COPY failed: %s", PQerrorMessage(s->runtime.conn)); return false;
    }
    q = io_finish(s, PGRES_COMMAND_OK);
    bool copied = q != NULL;
    PQclear(q); return ok && copied;
}

static bool validate(Shell *s, const char *table, const char *predicate, const char *message)
{
    char *sql = format("SELECT 1 FROM %s WHERE %s LIMIT 1", table, predicate);
    PGresult *q = io_query(s, sql, PGRES_TUPLES_OK); free(sql);
    if (!q) return false;
    bool ok = !PQntuples(q);
    if (!ok) report(s, "%s", message);
    PQclear(q); return ok;
}

bool import_json(Shell *s, const char *table, const char *path, bool lines, bool temporary)
{
    static unsigned sequence;
    PGconn *c = s->runtime.conn;
    PGTransactionStatusType state = PQtransactionStatus(c);
    if (state != PQTRANS_IDLE && state != PQTRANS_INTRANS) {
        report(s, "JSON import requires an idle connection or a non-aborted transaction");
        return false;
    }
    FILE *input = !strcmp(path, "-") || !strcmp(path, "/dev/stdin") ? stdin : fopen(path, "rb");
    if (!input) { report(s, "%s: %s", path, strerror(errno)); return false; }
    char *id = PQescapeIdentifier(c, table, strlen(table));
    char *reg = id ? PQescapeLiteral(c, id, strlen(id)) : NULL;
    char *raw = format("pg_temp._pgvexec_json_%ld_%u", (long)getpid(), ++sequence);
    char *rows = format("%s_rows", raw);
    char *savepoint = format("pgvexec_json_%u", sequence);
    char *sql = NULL;
    PGresult *q = NULL;
    bool ok = false, begun = false;
    if (!id || !reg) { report(s, "cannot quote JSON destination: %s", PQerrorMessage(c)); goto done; }
    sql = state == PQTRANS_IDLE ? duplicate("BEGIN") : format("SAVEPOINT %s", savepoint);
    begun = io_command(s, sql); free(sql); sql = NULL;
    if (!begun) goto done;
    sql = format("CREATE TEMP TABLE %s (row_no bigint GENERATED ALWAYS AS IDENTITY, doc jsonb NOT NULL)", raw);
    if (!io_command(s, sql)) goto done;
    free(sql); sql = NULL;
    if (!copy_documents(s, input, lines, raw)) goto done;
    if (!validate(s, raw, lines ? "jsonb_typeof(doc) <> 'object'" : "jsonb_typeof(doc) NOT IN ('object','array')",
                  lines ? "JSONL records must be objects, one per line" : "JSON input must be an object or an array of objects")) goto done;
    sql = format("CREATE TEMP TABLE %s AS SELECT j.row_no, e.ordinality AS element_no, e.doc FROM %s AS j CROSS JOIN LATERAL jsonb_array_elements(CASE WHEN jsonb_typeof(j.doc)='array' THEN j.doc ELSE jsonb_build_array(j.doc) END) WITH ORDINALITY AS e(doc, ordinality)", rows, raw);
    if (!io_command(s, sql)) goto done;
    free(sql); sql = NULL;
    if (!validate(s, rows, "jsonb_typeof(doc) <> 'object'", "JSON array elements must be objects")) goto done;

    sql = format("SELECT to_regclass(%s) IS NOT NULL", reg);
    q = io_query(s, sql, PGRES_TUPLES_OK); free(sql); sql = NULL;
    if (!q) goto done;
    bool exists = !temporary && !strcmp(PQgetvalue(q, 0, 0), "t");
    PQclear(q); q = NULL;
    if (!exists) {
        /* Examine every object so fields or type changes late in JSONL cannot
         * silently disappear. Numeric precision stays in PostgreSQL numeric. */
        sql = format(
            "WITH fields AS (SELECT f.key, f.value, CASE jsonb_typeof(f.value) "
            "WHEN 'null' THEN 0 WHEN 'boolean' THEN 1 WHEN 'number' THEN "
            "CASE WHEN f.value::text ~ '^-?[0-9]+$' AND f.value::text::numeric BETWEEN -9223372036854775808 AND 9223372036854775807 THEN 2 ELSE 3 END "
            "WHEN 'string' THEN 4 ELSE 5 END AS kind FROM %s j CROSS JOIN LATERAL jsonb_each(j.doc) f), "
            "types AS (SELECT key, min(kind) FILTER (WHERE kind>0) AS lo, max(kind) AS hi FROM fields GROUP BY key) "
            "SELECT string_agg(format('%%I %%s',key,CASE WHEN hi=0 THEN 'text' WHEN lo=1 AND hi=1 THEN 'boolean' "
            "WHEN lo=2 AND hi=2 THEN 'bigint' WHEN lo>=2 AND hi<=3 THEN 'numeric' WHEN lo=4 AND hi=4 THEN 'text' ELSE 'jsonb' END), ', ' ORDER BY key COLLATE \"C\"), "
            "coalesce(bool_or(key='' OR octet_length(key)>current_setting('max_identifier_length')::int),false) FROM types", rows);
        q = io_query(s, sql, PGRES_TUPLES_OK); free(sql); sql = NULL;
        if (!q) goto done;
        if (!strcmp(PQgetvalue(q, 0, 1), "t")) { report(s, "JSON keys must be nonempty and fit PostgreSQL's identifier length"); goto done; }
        if (PQgetisnull(q, 0, 0)) { report(s, "cannot infer columns from empty JSON input or objects; create the destination table before importing"); goto done; }
        sql = format("CREATE %sTABLE %s (%s)", temporary ? "TEMP " : "", id, PQgetvalue(q, 0, 0));
        PQclear(q); q = NULL;
        if (!io_command(s, sql)) goto done;
        free(sql); sql = NULL;
    }
    /* Let the target's PostgreSQL row type perform conversions by column name.
     * Generated columns and ALWAYS identity columns are left to PostgreSQL. */
    sql = format("SELECT string_agg(format('%%I',attname),', ' ORDER BY attnum), string_agg(format('r.%%I',attname),', ' ORDER BY attnum) FROM pg_attribute WHERE attrelid=%s::regclass AND attnum>0 AND NOT attisdropped AND attgenerated='' AND attidentity<>'a'", reg);
    q = io_query(s, sql, PGRES_TUPLES_OK); free(sql); sql = NULL;
    if (!q) goto done;
    if (PQgetisnull(q, 0, 0)) { report(s, "JSON destination has no writable columns"); goto done; }
    sql = format("INSERT INTO %s (%s) SELECT %s FROM %s AS j CROSS JOIN LATERAL jsonb_populate_record(NULL::%s,j.doc) AS r ORDER BY j.row_no,j.element_no", id, PQgetvalue(q, 0, 0), PQgetvalue(q, 0, 1), rows, id);
    PQclear(q); q = NULL;
    if (!io_command(s, sql)) goto done;
    free(sql);
    sql = format("DROP TABLE %s, %s", rows, raw);
    if (!io_command(s, sql)) goto done;
    ok = true;
done:
    PQclear(q); free(sql);
    if (begun && !interrupted) {
        if (ok) {
            sql = state == PQTRANS_IDLE ? duplicate("COMMIT") : format("RELEASE SAVEPOINT %s", savepoint);
            ok = io_command(s, sql); free(sql);
        } else {
            sql = state == PQTRANS_IDLE ? duplicate("ROLLBACK") : format("ROLLBACK TO SAVEPOINT %s", savepoint);
            io_command(s, sql); free(sql);
            if (state == PQTRANS_INTRANS) { sql = format("RELEASE SAVEPOINT %s", savepoint); io_command(s, sql); free(sql); }
        }
    }
    if (input != stdin) fclose(input);
    PQfreemem(id); PQfreemem(reg); free(raw); free(rows); free(savepoint);
    return ok && !interrupted;
}
