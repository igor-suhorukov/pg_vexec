/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec) */
#include "pgvexec.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { char *value; size_t len, cap; bool quoted; } Field;
typedef struct { Field *fields; int count; } Record;
typedef struct {
    Shell *s; FILE *file;
    char buffer[65536]; size_t pos, len;
    int pushed[4], npushed;
    unsigned long long record;
    bool failed;
} Reader;

static char *cat(char *left, const char *right)
{
    size_t n = strlen(left), m = strlen(right);
    char *p = realloc(left, n + m + 1);
    if (!p) { perror("pgvexec: allocation"); exit(1); }
    memcpy(p + n, right, m + 1); return p;
}

static int next(Reader *r)
{
    if (interrupted) return EOF;
    if (r->npushed) return r->pushed[--r->npushed];
    if (r->pos == r->len) {
        ssize_t n = io_read(r->s, r->file, r->buffer, sizeof(r->buffer));
        if (n < 0) r->failed = true;
        if (n <= 0) return EOF;
        r->pos = 0; r->len = (size_t)n;
    }
    return (unsigned char)r->buffer[r->pos++];
}

static void clear_record(Record *row)
{
    for (int i = 0; i < row->count; i++) free(row->fields[i].value);
    free(row->fields); row->fields = NULL; row->count = 0;
}

static void append(Field *f, int c)
{
    if (f->len + 2 > f->cap) {
        f->cap = f->cap ? f->cap * 2 : 64;
        char *p = realloc(f->value, f->cap);
        if (!p) { perror("pgvexec: allocation"); exit(1); }
        f->value = p;
    }
    f->value[f->len++] = (char)c; f->value[f->len] = 0;
}

static bool add_field(Reader *r, Record *row, Field *f)
{
    if (row->count >= 1600) { report(r->s, "CSV/TSV has more than 1600 columns"); return false; }
    Field *p = realloc(row->fields, (size_t)(row->count + 1) * sizeof(Field));
    if (!p) { perror("pgvexec: allocation"); exit(1); }
    row->fields = p;
    if (!f->value) f->value = duplicate("");
    row->fields[row->count++] = *f; memset(f, 0, sizeof(*f)); return true;
}

/* RFC-style quoting for CSV and tab-delimited CSV: doubled quotes, embedded
 * newlines, CRLF and final records without a newline. Keep quotedness so NULL
 * and a quoted empty string stay distinct. */
static int read_record(Reader *r, char delimiter, Record *row)
{
    enum {START, BARE, QUOTED, CLOSED} state = START;
    Field f = {0}; bool any = false;
    while (!interrupted) {
        int c = next(r);
        if (c == EOF) {
            if (r->failed || interrupted) goto fail;
            if (!any && !row->count) return 0;
            if (state == QUOTED) { report(r->s, "unterminated CSV quote in record %llu", r->record + 1); goto fail; }
            if (!add_field(r, row, &f)) goto fail;
            r->record++; return 1;
        }
        any = true;
        if (!c) { report(r->s, "CSV/TSV input contains a zero byte"); goto fail; }
        if (state == QUOTED) {
            if (c == '"') state = CLOSED; else append(&f, c);
            continue;
        }
        if (state == CLOSED && c == '"') { append(&f, c); state = QUOTED; continue; }
        if (c == delimiter) {
            if (!add_field(r, row, &f)) goto fail;
            state = START; continue;
        }
        if (c == '\n' || c == '\r') {
            if (c == '\r') { int following = next(r); if (following != '\n' && following != EOF) r->pushed[r->npushed++] = following; }
            if (!add_field(r, row, &f)) goto fail;
            r->record++; return 1;
        }
        if (state == CLOSED || (state == BARE && c == '"')) {
            report(r->s, "invalid CSV quoting in record %llu", r->record + 1); goto fail;
        }
        if (state == START && c == '"') { f.quoted = true; state = QUOTED; }
        else { append(&f, c); state = BARE; }
    }
fail:
    free(f.value); clear_record(row); return -1;
}

static bool send_record(Shell *s, const Record *row, const char *nullvalue)
{
    char buf[65536]; int used = 0;
    for (int i = 0; i < row->count; i++) {
        const Field *f = &row->fields[i];
        if (used + 3 > (int)sizeof(buf)) { if (!io_send(s, buf, used)) return false; used = 0; }
        if (i) buf[used++] = ',';
        if (!f->quoted && !strcmp(f->value, nullvalue)) continue;
        buf[used++] = '"';
        for (size_t j = 0; j < f->len; j++) {
            if (used + 2 > (int)sizeof(buf)) { if (!io_send(s, buf, used)) return false; used = 0; }
            if (f->value[j] == '"') buf[used++] = '"';
            buf[used++] = f->value[j];
        }
        if (used == (int)sizeof(buf)) { if (!io_send(s, buf, used)) return false; used = 0; }
        buf[used++] = '"';
    }
    if (used == (int)sizeof(buf)) { if (!io_send(s, buf, used)) return false; used = 0; }
    buf[used++] = '\n'; return io_send(s, buf, used);
}

static char *cell_values(const char *raw, int columns)
{
    char *sql = duplicate("(VALUES ");
    for (int i = 0; i < columns; i++) {
        char *part = format("%s(%d,r.c%d)", i ? "," : "", i, i);
        sql = cat(sql, part); free(part);
    }
    sql = cat(sql, ") AS v(i,s)");
    char *result = format("%s r CROSS JOIN LATERAL %s", raw, sql);
    free(sql); return result;
}

bool import_delimited(Shell *s, const char *table, const char *path, char delimiter,
                     int header, const char *schema, const char *nullvalue, bool temporary)
{
    static unsigned sequence;
    PGconn *c = s->runtime.conn;
    PGTransactionStatusType state = PQtransactionStatus(c);
    if (state != PQTRANS_IDLE && state != PQTRANS_INTRANS) { report(s, "CSV import requires a non-aborted transaction"); return false; }
    if (!delimiter || delimiter == '"' || delimiter == '\r' || delimiter == '\n') { report(s, "invalid CSV/TSV delimiter"); return false; }
    if (strchr(nullvalue, delimiter) || strpbrk(nullvalue, "\r\n\"")) { report(s, "CSV NULL marker cannot contain a delimiter, quote or newline"); return false; }
    FILE *input = !strcmp(path, "-") || !strcmp(path, "/dev/stdin") ? stdin : fopen(path, "rb");
    if (!input) { report(s, "%s: %s", path, strerror(errno)); return false; }
    char *id = PQescapeIdentifier(c, table, strlen(table));
    char *reg = id ? PQescapeLiteral(c, id, strlen(id)) : NULL;
    char *raw = format("pg_temp._pgvexec_csv_%ld_%u", (long)getpid(), ++sequence);
    char *savepoint = format("pgvexec_csv_%u", sequence);
    char *sql = NULL, *values = NULL;
    char **names = NULL, **types = NULL;
    int columns = 0, flags = -1;
    PGresult *q = NULL;
    Record first = {0}, row = {0};
    Reader reader = {.s = s, .file = input};
    bool begun = false, ok = false, copying = false;
    if (!id || !reg) { report(s, "cannot quote CSV table name"); goto done; }
    flags = fcntl(fileno(input), F_GETFL);
    if (flags < 0 || fcntl(fileno(input), F_SETFL, flags | O_NONBLOCK)) { report(s, "cannot configure CSV input: %s", strerror(errno)); goto done; }
    /* UTF-8 BOM is accepted only at the start of a file/stream. */
    int prefix[3], n = 0;
    while (n < 3) { int ch = next(&reader); if (ch == EOF) break; prefix[n++] = ch; }
    if (!(n == 3 && prefix[0] == 0xef && prefix[1] == 0xbb && prefix[2] == 0xbf))
        while (n) reader.pushed[reader.npushed++] = prefix[--n];
    int got = read_record(&reader, delimiter, &first);
    if (got < 0) goto done;
    columns = first.count;
    sql = state == PQTRANS_IDLE ? duplicate("BEGIN") : format("SAVEPOINT %s", savepoint);
    begun = io_command(s, sql); free(sql); sql = NULL;
    if (!begun) goto done;
    sql = format("SELECT to_regclass(%s) IS NOT NULL", reg);
    q = io_query(s, sql, PGRES_TUPLES_OK); free(sql); sql = NULL;
    if (!q) goto done;
    bool exists = !temporary && !strcmp(PQgetvalue(q, 0, 0), "t");
    PQclear(q); q = NULL;
    if (schema && exists) { report(s, "--schema applies to new tables; existing table types are already explicit"); goto done; }
    if (!columns && !exists && !schema) { report(s, "cannot infer CSV/TSV schema from empty input; specify --schema"); goto done; }
    if (schema) {
        sql = format("CREATE %sTABLE %s (%s)", temporary ? "TEMP " : "", id, schema);
        if (!io_command(s, sql)) goto done;
        free(sql); sql = NULL; exists = true;
    }
    if (exists) {
        sql = format("SELECT attname,format_type(atttypid,atttypmod) FROM pg_attribute WHERE attrelid=%s::regclass AND attnum>0 AND NOT attisdropped AND attgenerated='' AND attidentity<>'a' ORDER BY attnum", reg);
        q = io_query(s, sql, PGRES_TUPLES_OK); free(sql); sql = NULL;
        if (!q) goto done;
        int count = PQntuples(q);
        if (!count || (columns && count != columns)) { report(s, "CSV/TSV has %d fields; target has %d writable columns", columns, count); goto done; }
        columns = count;
        names = allocate((size_t)columns * sizeof(char *)); types = allocate((size_t)columns * sizeof(char *));
        bool matches = first.count > 0;
        for (int i = 0; i < columns; i++) {
            names[i] = duplicate(PQgetvalue(q, i, 0)); types[i] = duplicate(PQgetvalue(q, i, 1));
            if (first.count && strcmp(first.fields[i].value, names[i])) matches = false;
        }
        if (header < 0) header = matches;
        PQclear(q); q = NULL;
    }
    sql = format("CREATE TEMP TABLE %s (row_no bigint GENERATED ALWAYS AS IDENTITY", raw);
    for (int i = 0; i < columns; i++) { char *p = format(",c%d text", i); sql = cat(sql, p); free(p); }
    sql = cat(sql, ")");
    if (!io_command(s, sql)) goto done;
    free(sql); sql = format("COPY %s (", raw);
    for (int i = 0; i < columns; i++) { char *p = format("%sc%d", i ? "," : "", i); sql = cat(sql, p); free(p); }
    sql = cat(sql, ") FROM STDIN WITH (FORMAT csv)");
    q = io_query(s, sql, PGRES_COPY_IN); free(sql); sql = NULL;
    if (!q) goto done;
    PQclear(q); q = NULL; copying = true;
    bool read_ok = !first.count || send_record(s, &first, nullvalue);
    while (read_ok && (got = read_record(&reader, delimiter, &row)) > 0) {
        if (row.count != columns) { report(s, "CSV/TSV record %llu has %d fields; expected %d", reader.record, row.count, columns); read_ok = false; }
        else read_ok = send_record(s, &row, nullvalue);
        clear_record(&row);
    }
    if (got < 0 || reader.failed) read_ok = false;
    if (interrupted) goto done;
    if (PQputCopyEnd(c, read_ok ? NULL : "invalid delimited input") != 1) { report(s, "CSV COPY failed: %s", PQerrorMessage(c)); goto done; }
    copying = false; q = io_finish(s, PGRES_COMMAND_OK);
    if (!q || !read_ok) goto done;
    PQclear(q); q = NULL;
    values = cell_values(raw, columns);
    if (header < 0) {
        sql = format("SELECT coalesce(bool_and(s IS NOT NULL AND s<>'' AND NOT pg_input_is_valid(s,'numeric') AND lower(btrim(s)) NOT IN ('true','false','t','f') AND NOT pg_input_is_valid(s,'date') AND NOT pg_input_is_valid(s,'timestamp')),false) FROM %s WHERE r.row_no=1", values);
        q = io_query(s, sql, PGRES_TUPLES_OK); free(sql); sql = NULL;
        if (!q) goto done;
        header = !strcmp(PQgetvalue(q, 0, 0), "t"); PQclear(q); q = NULL;
    }
    if (!exists) {
        names = allocate((size_t)columns * sizeof(char *)); types = allocate((size_t)columns * sizeof(char *));
        for (int i = 0; i < columns; i++) {
            names[i] = header ? duplicate(first.fields[i].value) : format("column%d", i);
            types[i] = duplicate("text");
            if (!*names[i] || strlen(names[i]) > 63) { report(s, "CSV header names must be nonempty and fit PostgreSQL identifiers; use --schema or --header false"); goto done; }
            for (int j = 0; j < i; j++) if (!strcmp(names[i], names[j])) { report(s, "duplicate CSV header: %s; use --schema", names[i]); goto done; }
        }
        sql = format(
            "WITH cells AS (SELECT v.i,v.s FROM %s WHERE r.row_no>%d), kinds AS (SELECT i,count(s) AS n, "
            "bool_and(pg_input_is_valid(s,'bigint')) AS ints,bool_and(pg_input_is_valid(s,'numeric')) AS nums,"
            "bool_and(pg_input_is_valid(s,'boolean')) AS bools,"
            "bool_and(s ~ '^[0-9]{4}-[0-9]{2}-[0-9]{2}$' AND pg_input_is_valid(s,'date')) AS dates,"
            "bool_and(s ~ '^[0-9]{4}-[0-9]{2}-[0-9]{2}[ T]' AND pg_input_is_valid(s,'timestamptz')) AS stamps,"
            "bool_or(s ~ '(Z|[+-][0-9]{2}(:[0-9]{2})?)$') AS tz,"
            "bool_and(CASE WHEN s IS NULL THEN NULL WHEN pg_input_is_valid(s,'numeric') THEN s::numeric NOT IN ('NaN'::numeric,'Infinity'::numeric,'-Infinity'::numeric) ELSE false END) AS finite,"
            "max(CASE WHEN pg_input_is_valid(s,'numeric') THEN scale(s::numeric) END) AS sc,"
            "max(CASE WHEN pg_input_is_valid(s,'numeric') THEN length(split_part(abs(s::numeric)::text,'.',1)) END) AS digits "
            "FROM cells GROUP BY i) SELECT i,CASE WHEN n=0 THEN 'text' WHEN ints THEN 'bigint' "
            "WHEN nums THEN CASE WHEN finite AND digits+sc<=1000 THEN format('numeric(%%s,%%s)',greatest(1,digits+sc),sc) ELSE 'numeric' END "
            "WHEN bools THEN 'boolean' WHEN dates THEN 'date' WHEN stamps THEN CASE WHEN tz THEN 'timestamptz' ELSE 'timestamp' END ELSE 'text' END FROM kinds ORDER BY i", values, header ? 1 : 0);
        q = io_query(s, sql, PGRES_TUPLES_OK); free(sql); sql = NULL;
        if (!q) goto done;
        for (int i = 0; i < PQntuples(q); i++) {
            int col = atoi(PQgetvalue(q, i, 0));
            free(types[col]); types[col] = duplicate(PQgetvalue(q, i, 1));
        }
        PQclear(q); q = NULL;
        sql = format("CREATE %sTABLE %s (", temporary ? "TEMP " : "", id);
        for (int i = 0; i < columns; i++) {
            char *name = PQescapeIdentifier(c, names[i], strlen(names[i]));
            if (!name) { report(s, "cannot quote CSV header"); goto done; }
            char *part = format("%s%s %s", i ? "," : "", name, types[i]);
            sql = cat(sql, part); free(part); PQfreemem(name);
        }
        sql = cat(sql, ")");
        if (!io_command(s, sql)) goto done;
        free(sql); sql = NULL;
    }
    sql = format("INSERT INTO %s (", id);
    for (int i = 0; i < columns; i++) {
        char *name = PQescapeIdentifier(c, names[i], strlen(names[i]));
        if (!name) { report(s, "cannot quote CSV column"); goto done; }
        if (i) sql = cat(sql, ",");
        sql = cat(sql, name); PQfreemem(name);
    }
    sql = cat(sql, ") SELECT ");
    for (int i = 0; i < columns; i++) { char *p = format("%sr.c%d::%s", i ? "," : "", i, types[i]); sql = cat(sql, p); free(p); }
    char *tail = format(" FROM %s r WHERE row_no>%d ORDER BY row_no", raw, header ? 1 : 0);
    sql = cat(sql, tail); free(tail);
    if (!io_command(s, sql)) goto done;
    free(sql); sql = format("DROP TABLE %s", raw);
    if (!io_command(s, sql)) goto done;
    ok = true;
done:
    PQclear(q); free(sql);
    if (copying && !interrupted) { PQputCopyEnd(c, "CSV import failed"); q = io_finish(s, PGRES_COMMAND_OK); PQclear(q); }
    if (begun && !interrupted) {
        sql = state == PQTRANS_IDLE ? duplicate(ok ? "COMMIT" : "ROLLBACK") : format("%s SAVEPOINT %s", ok ? "RELEASE" : "ROLLBACK TO", savepoint);
        bool ended = io_command(s, sql); free(sql);
        if (!ok && state == PQTRANS_INTRANS) { sql = format("RELEASE SAVEPOINT %s", savepoint); io_command(s, sql); free(sql); }
        ok = ok && ended;
    }
    if (flags >= 0 && fcntl(fileno(input), F_SETFL, flags) < 0) { report(s, "cannot restore CSV input flags"); ok = false; }
    if (input != stdin) fclose(input);
    clear_record(&first); clear_record(&row);
    for (int i = 0; i < columns; i++) { if (names) free(names[i]); if (types) free(types[i]); }
    free(names); free(types); free(values); free(raw); free(savepoint); PQfreemem(id); PQfreemem(reg);
    return ok && !interrupted;
}
