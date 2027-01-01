#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
#
# vexec_flight's tests from its clients (pg_vector_executor.md §5, V10, "Done
# when"), run by flight.sh against a server with vexec and vexec_flight
# preloaded, the endpoint on FLIGHT_PORT:
#
#   clients     adbc_driver_flightsql's Arrow types for every type of vexec's
#               semantics corpus, its values against adbc_driver_postgresql's
#               and psql's; pyarrow.flight listing catalogs, schemas and
#               tables; prepared statements with DoPut parameters; a Flight
#               transaction that rolls back; an update answered while its
#               client's stream is open, DDL counting 0 rows
#   ingest     adbc_ingest's modes through CommandStatementIngest, as
#               adbc_driver_postgresql's COPY loads the same table; in a
#               transaction; the access method and storage parameters of the
#               table it makes, from its options, ch_table_engines' tables
#               where it is installed; a client's malformed Arrow, and a client that
#               dies mid-stream, loading nothing; executemany of a prepared
#               INSERT as one INSERT ... SELECT, and a row at a time into a
#               table with a trigger
#   logins      reject and hostssl lines, rolcanlogin, an expired
#               rolvaliduntil, rolconnlimit, with the client's address
#   sessions    pg_stat_activity, pg_stat_ssl; pg_cancel_backend(),
#               pg_terminate_backend() and CancelFlightInfo ending a stream
#   only with   vexec.mode off fails every statement with FAILED_PRECONDITION;
#   the vector  an empty vexec_flight.listen_addresses starts no acceptor, and
#   executor    without vexec the acceptor exits with its WARNING (servers of
#               their own, in scratch directories)
#   cost        a slow client holds its session's memory at about one batch
#   a cluster   on the port's coordinator, the corpus gathered from every
#               segment
#
# Each test prints "ok" or "FAILED" with its reason; the exit status is 1 when
# one failed.  Tests named on the command line run alone.

import base64
import decimal
import os
import subprocess
import sys
import threading
import time
import traceback

import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.flight as fl
import adbc_driver_flightsql.dbapi as fsql
import adbc_driver_postgresql.dbapi as pgdb

PORT = int(os.environ['FLIGHT_PORT'])
CA = open(os.environ['FLIGHT_CA'], 'rb').read()
PLAIN = 'grpc://127.0.0.1:%d' % PORT
TLS = 'grpc+tls://127.0.0.1:%d' % PORT
DB = 'flight'
SEGMENTS = int(os.environ.get('FLIGHT_SEGMENTS', '0'))
PG_URI = 'postgresql:///%s?host=%s&port=%s&user=postgres' % (DB, os.environ['PGHOST'], os.environ['PGPORT'])

PASSWORD = 'flight-pass-0123456789'


# ---------------------------------------------------------------------------
# psql, and the roles
# ---------------------------------------------------------------------------

def psql(sql, db=DB, check=True):
    r = subprocess.run(['psql', '-X', '-q', '-At', '-v', 'ON_ERROR_STOP=1', '-d', db, '-c', sql],
                       capture_output=True, text=True)
    if check and r.returncode != 0:
        raise RuntimeError('psql: %s: %s' % (sql, r.stderr.strip()))
    return r.stdout.strip()


def setup_roles():
    stmts = [
        "CREATE ROLE flight LOGIN PASSWORD '%s'" % PASSWORD,
        "GRANT ALL ON DATABASE flight TO flight",
        "CREATE ROLE reject_user LOGIN PASSWORD 'reject-pass'",
        "CREATE ROLE ssl_user LOGIN PASSWORD 'ssl-pass'",
        "CREATE ROLE nologin_user NOLOGIN PASSWORD 'nologin-pass'",
        "CREATE ROLE expired_user LOGIN PASSWORD 'expired-pass' VALID UNTIL '2000-01-01'",
        "CREATE ROLE limited_user LOGIN PASSWORD 'limited-pass' CONNECTION LIMIT 1",
        "SET password_encryption = 'md5'; CREATE ROLE md5_user LOGIN PASSWORD 'md5-pass'",
        "CREATE ROLE pw_user LOGIN PASSWORD 'pw-pass'",
        "CREATE ROLE trust_user LOGIN",
        "CREATE ROLE cert_user LOGIN PASSWORD 'cert-pass'",
        "CREATE ROLE off_user LOGIN PASSWORD 'off-pass'",
        "ALTER ROLE off_user SET vexec.mode = off",
    ]
    if psql("SELECT 1 FROM pg_roles WHERE rolname = 'flight'", db='postgres') == '1':
        return      # a server kept running (run.sh serve) has them already
    for s in stmts:
        psql(s, db='postgres')
    psql("GRANT SELECT ON corpus TO PUBLIC; GRANT ALL ON SCHEMA public TO flight")


# ---------------------------------------------------------------------------
# Flight SQL's commands by hand, for pyarrow.flight
# ---------------------------------------------------------------------------

def varint(n):
    out = bytearray()
    while n >= 0x80:
        out.append((n & 0x7f) | 0x80)
        n >>= 7
    out.append(n)
    return bytes(out)


def fbytes(num, b):
    return varint(num << 3 | 2) + varint(len(b)) + b


def fstr(num, s):
    return fbytes(num, s.encode())


def fbool(num, v):
    return varint(num << 3) + varint(1 if v else 0)


def any_cmd(name, body=b''):
    return fstr(1, 'type.googleapis.com/arrow.flight.protocol.sql.' + name) + fbytes(2, body)


def flight_client(user='flight', password=PASSWORD, tls=False, database=DB, appname=None, timeout=None):
    client = fl.FlightClient(TLS if tls else PLAIN, tls_root_certs=CA if tls else None)
    headers = [(b'database', database.encode())]
    if appname:
        headers.append((b'application_name', appname.encode()))
    token = client.authenticate_basic_token(user, password, fl.FlightCallOptions(headers=headers))
    return client, fl.FlightCallOptions(headers=[token], timeout=timeout)


def raw_command(client, opts, cmd):
    info = client.get_flight_info(fl.FlightDescriptor.for_command(cmd), opts)
    return info, client.do_get(info.endpoints[0].ticket, opts).read_all()


def adbc(user='flight', password=PASSWORD, tls=False, autocommit=True, database=DB, session=None):
    kw = {'username': user, 'password': password,
          'adbc.flight.sql.rpc.call_header.database': database}
    if tls:
        kw['adbc.flight.sql.client_option.tls_root_certs'] = CA.decode()
    conn_kw = {}
    for k, v in (session or {}).items():
        conn_kw['adbc.flight.sql.session.option.' + k] = v
    return fsql.connect(TLS if tls else PLAIN, db_kwargs=kw, conn_kwargs=conn_kw, autocommit=autocommit)


def fetch(conn, sql, params=None):
    with conn.cursor() as cur:
        cur.execute(sql, params) if params is not None else cur.execute(sql)
        return cur.fetch_arrow_table()


def pg_fetch(sql, settings=()):
    with pgdb.connect(PG_URI, autocommit=True) as conn:
        with conn.cursor() as cur:
            for s in settings:
                cur.execute(s)
            cur.execute(sql)
            return cur.fetch_arrow_table()


def expect_error(f, *fragments):
    try:
        f()
    except Exception as e:      # the clients raise their own types
        text = str(e)
        for frag in fragments:
            if frag not in text:
                raise AssertionError('error without %r: %s' % (frag, text))
        return text
    raise AssertionError('no error, expected one with %r' % (fragments,))


# ---------------------------------------------------------------------------
# The tests
# ---------------------------------------------------------------------------

TESTS = []


def test(f):
    TESTS.append(f)
    return f


# rows of the corpus whose values Arrow's types hold (vexec_egress.h): not
# the infinities, 24:00:00, timestamps and intervals past int64, NaN in a
# bounded numeric
REPRESENTABLE = 'id % 50 NOT IN (15, 16, 19, 20, 21, 23, 24, 26, 27, 28, 36)'

EXPECTED_TYPES = {
    'id': pa.int32(), 'b': pa.bool_(), 'i2': pa.int16(), 'i4': pa.int32(), 'i8': pa.int64(),
    'f4': pa.float32(), 'f8': pa.float64(), 'o': pa.uint32(), 'm': pa.string(), 'ch': pa.int8(),
    'd': pa.date32(), 't': pa.time64('us'), 'ts': pa.timestamp('us'),
    'tstz': pa.timestamp('us', tz='UTC'), 'iv': pa.month_day_nano_interval(), 'tz': pa.string(),
    'n': pa.string(), 'n10_2': pa.decimal128(10, 2), 'n18_0': pa.decimal128(18, 0),
    'n38_5': pa.decimal128(38, 5), 'n5_m2': pa.decimal128(7, 0), 'n3_10': pa.decimal128(10, 10),
    'n40_2': pa.string(), 'tx': pa.string(), 'vc': pa.string(), 'bp': pa.string(),
    'bt': pa.binary(), 'js': pa.string(), 'jb': pa.string(), 'u': pa.binary(16),
    'nm': pa.string(), 'mac': pa.string(), 'mac8': pa.string(), 'ip': pa.string(),
    'pt': pa.string(), 'a4': pa.string(), 'at': pa.string(), 'k': pa.int32(), 'big': pa.string(),
}

# the columns whose text the egress takes from the type's output function, as psql shows it
TEXT_COLUMNS = ('m', 'tz', 'n', 'n40_2', 'mac', 'mac8', 'ip', 'pt', 'a4', 'at')


def storage(t):
    # pa.BaseExtensionType: pyarrow's canonical extensions (arrow.json,
    # arrow.uuid) are not Python-defined pa.ExtensionType subclasses
    return t.storage_type if isinstance(t, pa.BaseExtensionType) else t


@test
def corpus_types():
    """every column of the corpus, by adbc_driver_flightsql, in its Arrow type"""
    with adbc() as conn:
        t = fetch(conn, 'SELECT * FROM corpus WHERE %s ORDER BY id' % REPRESENTABLE)
    want = int(psql('SELECT count(*) FROM corpus WHERE %s' % REPRESENTABLE))
    assert t.num_rows == want, 'rows: %d, want %d' % (t.num_rows, want)
    for f in t.schema:
        exp = EXPECTED_TYPES[f.name]
        if storage(f.type) != exp:
            raise AssertionError('%s: %s, want %s' % (f.name, f.type, exp))
        md = f.metadata or {}
        assert b'pg_type' in md, '%s has no pg_type metadata' % f.name
        assert b'ARROW:FLIGHT:SQL:TYPE_NAME' in md, '%s has no Flight SQL type name' % f.name
    for name, ext in (('js', b'arrow.json'), ('jb', b'arrow.json'), ('u', b'arrow.uuid')):
        f = t.schema.field(name)
        got = f.type.extension_name.encode() if isinstance(f.type, pa.BaseExtensionType) else \
            (f.metadata or {}).get(b'ARROW:extension:name')
        assert got == ext, '%s: extension %r, want %r' % (name, got, ext)


@test
def corpus_values_against_postgresql_driver():
    """the values equal adbc_driver_postgresql's, column by column"""
    native = [c for c in EXPECTED_TYPES if c not in TEXT_COLUMNS and c not in ('js', 'jb', 'u', 'ch', 'o')]
    with adbc() as conn:
        ours = fetch(conn, 'SELECT %s FROM corpus WHERE %s ORDER BY id' % (', '.join(native), REPRESENTABLE))
    theirs = pg_fetch('SELECT %s FROM corpus WHERE %s ORDER BY id' % (', '.join(native), REPRESENTABLE))
    for name in native:
        a = ours.column(name).combine_chunks()
        b = theirs.column(name).combine_chunks()
        a_t = storage(a.type)
        if a_t != b.type:
            # adbc_driver_postgresql reads numeric as text; compare as text
            if pa.types.is_decimal(a_t):
                a = pa.array([None if v is None else format(v, 'f') for v in a.to_pylist()], pa.string())
                b = b.cast(pa.string())
            else:
                b = b.cast(a_t)
        if not a.equals(b):
            for i, (x, y) in enumerate(zip(a.to_pylist(), b.to_pylist())):
                if x != y and not (x != x and y != y):      # NaN
                    raise AssertionError('%s row %d: %r, adbc_driver_postgresql %r' % (name, i, x, y))


@test
def corpus_text_columns_against_psql():
    """the columns sent as text are psql's text, and "char", oid, json, jsonb and uuid as psql shows them"""
    cols = list(TEXT_COLUMNS) + ['js', 'jb', 'u', 'ch', 'o']
    with adbc() as conn:
        ours = fetch(conn, 'SELECT %s FROM corpus WHERE %s ORDER BY id' % (', '.join(cols), REPRESENTABLE))
    for name in cols:
        want = psql("SELECT coalesce(%s::text, '<NULL>') FROM corpus WHERE %s ORDER BY id"
                    % (name, REPRESENTABLE)).split('\n')
        got = []
        for v in ours.column(name).to_pylist():
            if v is None:
                got.append('<NULL>')
            elif name == 'u':
                h = v.hex() if isinstance(v, bytes) else v.bytes.hex()
                got.append('%s-%s-%s-%s-%s' % (h[:8], h[8:12], h[12:16], h[16:20], h[20:]))
            elif name == 'ch':
                got.append(chr(v & 0xff))
            else:
                got.append(str(v))
        if name == 'ch':
            # psql prints a "char" outside ASCII as an octal escape: compare the printable ones
            pairs = [(g, w) for g, w in zip(got, want) if not w.startswith('\\')]
            got, want = [g for g, _ in pairs], [w for _, w in pairs]
        if got != want:
            for i, (g, w) in enumerate(zip(got, want)):
                if g != w:
                    raise AssertionError('%s row %d: %r, psql %r' % (name, i, g, w))
            raise AssertionError('%s: %d rows, psql %d' % (name, len(got), len(want)))


@test
def values_arrow_cannot_hold_fail_closed():
    """a value its column's Arrow type cannot hold fails the statement, naming the column"""
    cases = [('d', 15, 'infinite date'), ('t', 19, '24:00:00'), ('ts', 20, 'infinite timestamp'),
             ('ts', 24, "past Arrow's last microsecond"), ('iv', 26, 'infinite interval'),
             ('iv', 28, 'nanoseconds'), ('n38_5', 36, 'NaN')]
    with adbc() as conn:
        for col, rem, frag in cases:
            sql = 'SELECT %s FROM corpus WHERE id %% 50 = %d AND id > 2000 AND %s IS NOT NULL' % (col, rem, col)
            expect_error(lambda: fetch(conn, sql), 'column "%s"' % col, frag)
    # 294247-01-10 04:00:54.775807 shifts to int64's last microsecond: Arrow holds it
    with adbc() as conn:
        t = fetch(conn, "SELECT ts FROM corpus WHERE id % 50 = 25")
    assert t.num_rows > 0


def postgres_exchange(client, opts, query):
    return exchange_frames(client, opts, b'Q' + query.encode())


def exchange_frames(client, opts, request):
    writer, reader = client.do_exchange(fl.FlightDescriptor.for_command(b'vexec.postgresql.v1'), opts)
    try:
        writer.write_metadata(request)
        writer.done_writing()
        return [chunk.app_metadata.to_pybytes() for chunk in reader]
    finally:
        writer.close()


@test
def postgres_query_diagnostics():
    """Only PostgreSQL client fields are exposed. Transactions survive across calls."""
    client, opts = flight_client()
    try:
        def run(sql):
            return b''.join(m[1:] for m in postgres_exchange(client, opts, sql) if m[:1] == b'P')

        assert b'NOTICE\x00' in run('DROP TABLE IF EXISTS no_such_table')
        assert run('BEGIN').endswith(b'Z\x00\x00\x00\x05T')
        error = run('SELECT missing_column')
        assert b'C42703\x00' in error and b'P8\x00' in error and error.endswith(b'E')
        assert b'C25P02\x00' in run('SELECT 1')
        assert run('ROLLBACK').endswith(b'Z\x00\x00\x00\x05I')
        assert b'C22012\x00' in run('SELECT 1 / 0')
        assert b'WPL/pgSQL' in run("DO $$BEGIN RAISE EXCEPTION 'failure'; END$$")
        _, table = raw_command(client, opts, any_cmd('CommandStatementQuery', fstr(1, 'SELECT 1')))
        assert table.schema.types == [pa.int32()]
    finally:
        client.close()


@test
def postgres_batches_and_copy():
    """Server parsing, implicit rollback, native COPY and error recovery."""
    client, opts = flight_client()
    try:
        def run(sql, *input_frames):
            writer, reader = client.do_exchange(fl.FlightDescriptor.for_command(b'vexec.postgresql.v1'), opts)
            try:
                writer.write_metadata(b'Q' + sql.encode())
                output = []
                for chunk in reader:
                    item = chunk.app_metadata.to_pybytes()
                    if item[:1] == b'P':
                        output.append(item[1:])
                        if item[1:2] == b'G':
                            for data in input_frames:
                                writer.write_metadata(b'd' + data)
                            writer.write_metadata(b'c')
                return b''.join(output)
            finally:
                writer.close()

        sql = "CREATE TEMP TABLE cp(i int, t text); INSERT INTO cp VALUES (1, $$;$$); SELECT * FROM cp"
        out = run(sql)
        assert b'CREATE TABLE\0' in out and b'INSERT 0 1\0' in out and b'SELECT 1\0' in out
        assert b'C22012\0' in run("INSERT INTO cp VALUES (2); SELECT 1/0; DELETE FROM cp")
        assert b'COPY 1\0' in run("COPY cp TO STDOUT")
        assert b'COPY 2\0' in run("COPY cp FROM STDIN", b'2\ta\n3\t', b'\\N\n')
        assert b'C22P02\0' in run("COPY cp FROM STDIN", b'x\tbad\n', b'7\tb\n' * 5000)
        assert b'COPY 1\0' in run("COPY cp FROM STDIN", b'4\tok\n')
        out = run("COPY cp TO STDOUT")
        assert b'1\t;\n' in out and b'3\t\\N\n' in out and b'COPY 4\0' in out
        assert b'COPY 4\0' in run("COPY cp TO STDOUT (FORMAT binary)")
    finally:
        client.close()


@test
def postgres_extended_pipeline():
    """Bind values using cached types, roll back a pipeline and recover at Sync."""
    client, opts = flight_client()
    try:
        def send(request):
            return b''.join(m[1:] for m in exchange_frames(client, opts, request))

        assert b'CREATE TABLE\0' in send(b'QCREATE TEMP TABLE ext(i int primary key)')
        assert b'1\0\0\0\4' in send(b'Padd\0INSERT INTO ext VALUES($1)\0\0\0')
        bind = b'B\0add\0\0\1\0\1\0\1\0\0\0\4\0\0\0\7\0\0'
        execute = b'E\0\0\0\0\0'
        assert b'2\0\0\0\4' in send(bind)
        assert b'INSERT 0 1\0' in send(execute)
        send(bind)
        assert b'C23505\0' in send(execute)
        assert b'2\0\0\0\4' not in send(bind)
        assert send(b'S').endswith(b'I')
        send(bind)
        assert b'INSERT 0 1\0' in send(execute)
        assert send(b'S').endswith(b'I')
        assert b'C42601\0' in send(b'P\0SELECT 1; SELECT 2\0\0\0')
        send(b'S')
        assert b'3\0\0\0\4' in send(b'CSadd\0')
        send(b'S')
    finally:
        client.close()


@test
def postgres_session_notifications():
    """Receive committed notifications from a different Flight session."""
    listener, opts = flight_client()
    try:
        postgres_exchange(listener, opts, 'LISTEN flight_test_notify')
        with adbc() as sender, sender.cursor() as cur:
            cur.execute("NOTIFY flight_test_notify, 'hello'")
        frames = postgres_exchange(listener, opts, 'SELECT 1')
        assert any(b'flight_test_notify\0hello\0' in m for m in frames if m[:1] == b'P')
        postgres_exchange(listener, opts, 'UNLISTEN *')
    finally:
        listener.close()


@test
def postgres_typed_exchange():
    """DoExchange defaults to typed columns and sends a new schema for each result."""
    client, opts = flight_client()
    try:
        items = postgres_exchange(client, opts, """
            SELECT 42 AS n, NULL::bigint AS missing, true AS b, 'abc'::bytea AS bytes,
                   1.23::numeric(8,2) AS amount, DATE '2000-01-01' AS day;
            SELECT 1::smallint WHERE false;
            SET vexec_flight.result_format = postgres_text;
            SELECT 42 AS n, 'infinity'::date AS day;
            BEGIN; DECLARE c BINARY CURSOR FOR SELECT 42 AS n; FETCH ALL FROM c; COMMIT
        """)
        messages = [pa.ipc.read_message(m[1:]) for m in items if m[:1] == b'A']
        schemas = []
        batches = []
        for message in messages:
            if message.type == 'schema':
                schemas.append(pa.ipc.read_schema(message))
            else:
                batches.append(pa.ipc.read_record_batch(message, schemas[-1]))
        assert schemas[0].types == [pa.int32(), pa.int64(), pa.bool_(), pa.binary(),
                                    pa.decimal128(8, 2), pa.date32()]
        assert schemas[0].field('bytes').metadata.get(b'pg_format') is None
        assert schemas[1].types == [pa.int16()]
        assert schemas[2].types == [pa.string(), pa.string()]
        assert schemas[3].types == [pa.binary()]
        assert schemas[3].field(0).metadata[b'pg_format'] == b'binary'
        assert [c[0].as_py() for c in batches[0].columns[:5]] == [
            42, None, True, b'abc', decimal.Decimal('1.23')]
        assert batches[1].to_pydict() == {'n': ['42'], 'day': ['infinity']}
        assert batches[2][0][0].as_py() == b'\x00\x00\x00*'
    finally:
        client.close()


@test
def postgres_mixed_exchange_formats():
    """Extended Execute without Describe keeps native bytes and binary Bind distinct."""
    client, opts = flight_client()
    try:
        exchange_frames(client, opts, b'P\0SELECT 5 AS i, 6 AS bin, \'abc\'::bytea AS bytes\0\0\0')
        exchange_frames(client, opts, b'B\0\0\0\0\0\0\0\3\0\0\0\1\0\0')
        frames = exchange_frames(client, opts, b'E\0\0\0\0\0')
        exchange_frames(client, opts, b'S')
        parts = [pa.ipc.read_message(x[1:]) for x in frames if x[:1] == b'A']
        schema = pa.ipc.read_schema(parts[0])
        assert schema.types == [pa.int32(), pa.binary(), pa.binary()]
        assert schema.field(1).metadata[b'pg_format'] == b'binary'
        assert b'pg_format' not in schema.field(2).metadata
        assert pa.ipc.read_record_batch(parts[1], schema).to_pydict() == {
            'i': [5], 'bin': [b'\x00\x00\x00\x06'], 'bytes': [b'abc']}
    finally:
        client.close()


@test
def postgres_binary_cursor():
    """A binary cursor's type send function supplies the actual Arrow bytes."""
    client, opts = flight_client()
    try:
        items = postgres_exchange(client, opts, "BEGIN; DECLARE c BINARY CURSOR FOR "
                                  "SELECT 42 AS n, NULL::text AS t; FETCH ALL FROM c; COMMIT")
        data = [pa.ipc.read_message(m[1:]) for m in items if m[:1] == b'A']
        schema = pa.ipc.read_schema(data[0])
        assert schema.types == [pa.binary(), pa.binary()]
        assert pa.ipc.read_record_batch(data[1], schema).to_pydict() == {'n': [b'\0\0\0*'], 't': [None]}
    finally:
        client.close()


@test
def postgres_text_results():
    """The explicit result mode applies only to SQL results, including empty ones."""
    with adbc(session={'vexec_flight.result_format': 'postgres_text'}) as conn:
        sql = """SELECT 'infinity'::date AS d, '-infinity'::timestamp AS ts,
                        '24:00'::time AS t, 'infinity'::interval AS iv,
                        'NaN'::numeric(5,2) AS n, NULL::int AS i, true AS b"""
        t = fetch(conn, sql)
        assert t.schema.types == [pa.string()] * 7
        assert t.schema.field(0).metadata[b'pg_type'] == b'pg_catalog.date'
        assert [c[0].as_py() for c in t.columns] == [
            'infinity', '-infinity', '24:00:00', 'infinity', 'NaN', None, 't']
        assert fetch(conn, sql + ' WHERE false').schema == t.schema
    with adbc() as conn:
        assert fetch(conn, 'SELECT 1').schema.types == [pa.int32()]


@test
def batches_and_rows_alike():
    """a vector node's batches and a row node's rows give the same stream"""
    q = 'SELECT id, i4, i8, f8, d, ts, tstz, n10_2, n38_5, tx, bt FROM corpus WHERE %s AND i4 > 0' % REPRESENTABLE
    with adbc(session={'vexec.mode': 'force'}) as conn:
        a = fetch(conn, q)      # a Vec Seq Scan at the top: its batches go out
        # a CTE Scan at the top, a row node: its rows go out (vexec's
        # vexec_egress test counts both paths' batches)
        b = fetch(conn, 'WITH c AS MATERIALIZED (%s) SELECT * FROM c' % q)
    assert a.num_rows == b.num_rows > 0
    assert a.schema.equals(b.schema, check_metadata=True), 'the two schemas differ'
    a, b = a.sort_by('id'), b.sort_by('id')
    for name in a.column_names:
        x, y = a.column(name).combine_chunks(), b.column(name).combine_chunks()
        if pa.types.is_floating(x.type):
            # NaN is not equal to itself: the bits, then
            bits = pa.int64() if x.type.bit_width == 64 else pa.int32()
            x, y = x.view(bits), y.view(bits)
        assert x.equals(y), 'the two paths differ in %s' % name


@test
def embedding_batches():
    """pgvector tensors and variable-length lists through Flight SQL and ADBC"""
    import numpy as np

    psql("DROP TABLE IF EXISTS flight_embeddings; "
         "CREATE TABLE flight_embeddings (id int, v vector(3), h halfvec(3), u vector, uh halfvec); "
         "INSERT INTO flight_embeddings SELECT i, "
         "CASE WHEN i % 1024 <> 0 THEN ARRAY[i, -2, 3]::vector END, "
         "ARRAY[1.5, -2, 0.25]::halfvec, "
         "CASE WHEN i % 2 = 0 THEN '[1]'::vector ELSE '[2,3]'::vector END, "
         "CASE WHEN i % 2 = 0 THEN '[1]'::halfvec ELSE '[2,3]'::halfvec END "
         "FROM generate_series(0, 2100) i; GRANT SELECT ON flight_embeddings TO flight")
    query = 'SELECT id, v, h FROM flight_embeddings WHERE id >= 0'
    with adbc(session={'vexec.mode': 'force', 'vexec.batch_rows': '1024'}) as conn:
        for sql in (query, 'WITH r AS MATERIALIZED (' + query + ') SELECT * FROM r'):
            with conn.cursor() as cur:
                cur.execute(sql)
                rows = 0
                batches = 0
                for batch in cur.fetch_record_batch():
                    batch.validate(full=True)
                    ids, v, h = batch.columns
                    assert v.type == pa.fixed_shape_tensor(pa.float32(), [3])
                    assert h.type == pa.fixed_shape_tensor(pa.float16(), [3])
                    for key, item in zip(ids.to_pylist(), v.storage.to_pylist()):
                        assert item == (None if key % 1024 == 0 else [key, -2, 3])
                    matrix = h.to_numpy_ndarray()
                    assert matrix.dtype == np.float16 and matrix.shape == (len(h), 3)
                    assert matrix.ctypes.data == h.storage.values.buffers()[1].address
                    assert (matrix == [1.5, -2, 0.25]).all()
                    rows += len(batch)
                    batches += 1
                assert rows == 2101 and batches >= 3
        t = fetch(conn, 'SELECT u, uh FROM flight_embeddings WHERE id < 2 ORDER BY id')
        for a, dtype in zip(t.columns, (pa.float32(), pa.float16())):
            assert pa.types.is_list(a.type) and a.type.value_type == dtype
            assert a.to_pylist() == [[1], [2, 3]]
        bound = fetch(conn, 'SELECT $1::vector(3)', ('[1,2,3]',))
        assert bound.column(0).chunk(0).storage.to_pylist() == [[1, 2, 3]]

    client, opts = flight_client()
    try:
        descriptor = fl.FlightDescriptor.for_command(any_cmd(
            'CommandStatementQuery', fstr(1, query + ' AND false')))
        schema = client.get_schema(descriptor, opts).schema
        info = client.get_flight_info(descriptor, opts)
        # Changing the default after GetFlightInfo must preserve the ticket's schema.
        entry = fstr(1, 'vexec.arrow_embeddings') + fbytes(2, fstr(1, 'off'))
        list(client.do_action(fl.Action('SetSessionOptions', fbytes(1, entry)), opts))
        assert client.get_schema(descriptor, opts).schema.field('v').type == pa.string()
        result = client.do_get(info.endpoints[0].ticket, opts).read_all()
        assert schema.equals(info.schema, check_metadata=True)
        assert schema.equals(result.schema, check_metadata=True) and result.num_rows == 0
        assert schema.field('v').type == pa.fixed_shape_tensor(pa.float32(), [3])
    finally:
        client.close()
    with adbc(session={'vexec.arrow_embeddings': 'off'}) as conn:
        t = fetch(conn, 'SELECT v, h, u, uh FROM flight_embeddings WHERE id = 1')
        assert all(f.type == pa.string() for f in t.schema)
        assert t.column('h').to_pylist() == ['[1.5,-2,0.25]']


@test
def embedding_type_identity_and_toast():
    """a domain preserves the dimension; an unrelated type of the same name stays text"""
    with adbc() as conn, conn.cursor() as cur:
        cur.execute("CREATE DOMAIN pg_temp.fixed_embedding AS vector(1536)")
        cur.execute("CREATE TYPE pg_temp.vector AS ENUM ('other')")
        cur.execute("CREATE TEMP TABLE toasted_embedding (v pg_temp.fixed_embedding)")
        cur.execute("ALTER TABLE toasted_embedding ALTER COLUMN v SET STORAGE EXTERNAL")
        cur.execute("INSERT INTO toasted_embedding "
                    "SELECT ARRAY(SELECT g::real FROM generate_series(1,1536) g)::public.vector(1536)")
        cur.execute("SELECT v, 'other'::pg_temp.vector AS other FROM toasted_embedding")
        result = cur.fetch_arrow_table()
        col = result.column('v').chunk(0)
        assert col.type == pa.fixed_shape_tensor(pa.float32(), [1536])
        assert col.to_numpy_ndarray()[0].tolist() == list(range(1, 1537))
        assert result.column('other').type == pa.string()


@test
def real_array_batches():
    """real[] keeps its dimensions, lower bounds, empty arrays and element NULLs"""
    sql = """SELECT a FROM (VALUES
        (0, NULL::real[]), (1, '{}'::real[]), (2, ARRAY[0,1,2,3,4,5,6,7,8]::real[]),
        (3, '[0:1][-2:-1]={{1,NULL},{-3,4}}'::real[]),
        (4, ARRAY[NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL]::real[]),
        (5, ARRAY[5]::real[])) AS r(i,a) ORDER BY i"""
    with adbc() as conn:
        a = fetch(conn, sql).column(0)
        a.validate(full=True)
        assert a.type.field('values').type.value_type == pa.float32()
        assert a.type.field('dimensions').type.value_type == pa.int32()
        assert a.to_pylist() == [
            None, {'values': [], 'dimensions': [], 'lower_bounds': []},
            {'values': list(range(9)), 'dimensions': [9], 'lower_bounds': [1]},
            {'values': [1, None, -3, 4], 'dimensions': [2, 2], 'lower_bounds': [0, -2]},
            {'values': [None] * 9, 'dimensions': [9], 'lower_bounds': [1]},
            {'values': [5], 'dimensions': [1], 'lower_bounds': [1]}]
    with adbc(session={'vexec.arrow_embeddings': 'off'}) as conn:
        a = fetch(conn, sql).column(0)
        assert a.type == pa.string() and a[3].as_py() == '[0:1][-2:-1]={{1,NULL},{-3,4}}'


@test
def cluster_rows_come_from_the_segments():
    """on the port's coordinator: the corpus lies on every segment, and a Flight query gathers it"""
    if SEGMENTS == 0:
        return
    assert psql('SELECT count(DISTINCT gp_segment_id) FROM corpus') == str(SEGMENTS)
    plan = psql('SET vexec.mode = force; EXPLAIN (COSTS OFF) SELECT id, i4, tx FROM corpus WHERE i4 > 0')
    assert 'Gather Motion' in plan and 'Vec' in plan, plan
    with adbc(session={'vexec.mode': 'force'}) as conn:
        t = fetch(conn, 'SELECT gp_segment_id AS seg, count(*) AS n FROM corpus GROUP BY 1 ORDER BY 1')
        assert t.num_rows == SEGMENTS, t
        assert sum(t.column('n').to_pylist()) == int(psql('SELECT count(*) FROM corpus'))
        t = fetch(conn, 'SELECT id, i4, tx FROM corpus WHERE i4 > 0')
    assert t.num_rows == int(psql('SELECT count(*) FROM corpus WHERE i4 > 0'))


@test
def pyarrow_flight_lists_catalogs_schemas_tables():
    """pyarrow.flight lists catalogs, schemas and tables, and a table's schema"""
    client, opts = flight_client()
    _, t = raw_command(client, opts, any_cmd('CommandGetCatalogs'))
    assert t.column('catalog_name').to_pylist() == [DB], t
    _, t = raw_command(client, opts, any_cmd('CommandGetDbSchemas', fstr(2, 'pub%')))
    assert t.column('db_schema_name').to_pylist() == ['public'], t
    assert not t.schema.field('db_schema_name').nullable
    _, t = raw_command(client, opts, any_cmd('CommandGetTables', fstr(3, 'corpus') + fbool(5, True)))
    assert t.column('table_name').to_pylist() == ['corpus'], t
    assert t.column('table_type').to_pylist() == ['TABLE'], t
    schema = pa.ipc.read_schema(pa.py_buffer(t.column('table_schema')[0].as_py()))
    assert schema.names == list(EXPECTED_TYPES.keys()), schema.names
    assert schema.field('i4').metadata[b'ARROW:FLIGHT:SQL:TABLE_NAME'] == b'corpus'
    _, t = raw_command(client, opts, any_cmd('CommandGetTableTypes'))
    assert 'TABLE' in t.column('table_type').to_pylist()
    # a query by pyarrow.flight: GetFlightInfo's schema, DoGet's batches
    info, t = raw_command(client, opts, any_cmd('CommandStatementQuery', fstr(1, 'SELECT i4, tx FROM corpus WHERE id <= 10 ORDER BY id')))
    assert info.schema.names == ['i4', 'tx'] and t.num_rows == 10
    # GetSchema, and the methods' list
    s = client.get_schema(fl.FlightDescriptor.for_command(any_cmd('CommandStatementQuery', fstr(1, 'SELECT d FROM corpus'))), opts)
    assert s.schema.field('d').type == pa.date32()
    actions = [a.type for a in client.list_actions(opts)]
    assert 'CancelFlightInfo' in actions and 'CreatePreparedStatement' in actions, actions
    client.close()


@test
def adbc_metadata():
    """adbc_driver_flightsql's catalog calls: objects, a table's schema, server information"""
    with adbc() as conn:
        objs = conn.adbc_get_objects(depth='tables', table_name_filter='corpus').read_all().to_pylist()
        names = [t['table_name'] for c in objs for s in (c['catalog_db_schemas'] or [])
                 for t in (s['db_schema_tables'] or [])]
        assert names == ['corpus'], names
        schema = conn.adbc_get_table_schema('corpus', db_schema_filter='public')
        assert storage(schema.field('n10_2').type) == pa.decimal128(10, 2)
        info = conn.adbc_get_info()
        assert info.get('vendor_name') == 'PostgreSQL', info
        assert 'TABLE' in conn.adbc_get_table_types()


@test
def prepared_statements_with_doput_parameters():
    """prepared statements whose parameters come by DoPut: a query, and updates a set a row"""
    psql('DROP TABLE IF EXISTS params; CREATE TABLE params (i int4, s text, f float8, d date, b bytea, ts timestamptz)'
         '; GRANT ALL ON params TO flight')
    with adbc() as conn:
        t = fetch(conn, 'SELECT i4, tx FROM corpus WHERE id = $1', (42,))
        assert t.num_rows == 1 and t.column('i4')[0].as_py() == int(psql('SELECT i4 FROM corpus WHERE id = 42'))
        import datetime
        rows = [(1, 'one', 1.5, datetime.date(2026, 10, 6), b'\x00\x01', datetime.datetime(2026, 1, 2, 3, 4, 5, tzinfo=datetime.timezone.utc)),
                (2, None, None, None, None, None),
                (3, 'three', -0.25, datetime.date(1900, 1, 1), b'', datetime.datetime(1970, 1, 1, tzinfo=datetime.timezone.utc))]
        with conn.cursor() as cur:
            cur.executemany('INSERT INTO params VALUES ($1, $2, $3, $4, $5, $6)', rows)
        t = fetch(conn, 'SELECT * FROM params ORDER BY i')
    assert t.num_rows == 3, t
    assert t.column('s').to_pylist() == ['one', None, 'three']
    assert t.column('d').to_pylist() == [datetime.date(2026, 10, 6), None, datetime.date(1900, 1, 1)]
    assert psql("SELECT string_agg(i || ':' || coalesce(encode(b, 'hex'), '-'), ',' ORDER BY i) FROM params") == '1:0001,2:-,3:'
    # a string read by the parameter type's input function, as text-format parameters are
    with adbc() as conn:
        t = fetch(conn, 'SELECT $1::date + 1 AS d', ('2026-10-06',))
    assert str(t.column('d')[0].as_py()) == '2026-10-07'


@test
def ingest_into_tables():
    """adbc_ingest's modes through CommandStatementIngest: a table created,
    appended to, replaced, refused; its rows the client's, as
    adbc_driver_postgresql's COPY loads them"""
    import datetime
    n = 3000
    data = pa.table({
        'i8': pa.array(range(n), pa.int64()),
        'i4': pa.array([None if i % 7 == 0 else i for i in range(n)], pa.int32()),
        'tx': pa.array([None if i % 11 == 0 else 'row %d é' % i for i in range(n)], pa.string()),
        'd': pa.array([datetime.date(2020, 1, 1) + datetime.timedelta(days=i % 900) for i in range(n)],
                      pa.date32()),
        'n': pa.array([decimal.Decimal(i) / 100 for i in range(n)], pa.decimal128(15, 2)),
        'f': pa.array([i / 3 for i in range(n)], pa.float64()),
        'b': pa.array([i % 2 == 0 for i in range(n)], pa.bool_()),
        'ts': pa.array([datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc) +
                        datetime.timedelta(seconds=i) for i in range(n)], pa.timestamp('us', tz='UTC')),
        'bin': pa.array([bytes([i % 256]) * (i % 5) for i in range(n)], pa.binary()),
    })
    psql('DROP TABLE IF EXISTS ing_flight, ing_pg')
    with adbc() as conn, conn.cursor() as cur:
        got = cur.adbc_ingest('ing_flight', data, mode='create')
    assert got in (n, -1), got
    with pgdb.connect(PG_URI, autocommit=True) as conn, conn.cursor() as cur:
        cur.adbc_ingest('ing_pg', data, mode='create')
    assert psql('SELECT count(*) FROM ing_flight') == str(n)
    diff = psql('SELECT count(*) FROM ((SELECT * FROM ing_flight EXCEPT ALL SELECT * FROM ing_pg) '
                'UNION ALL (SELECT * FROM ing_pg EXCEPT ALL SELECT * FROM ing_flight)) x')
    assert diff == '0', diff
    with adbc() as conn, conn.cursor() as cur:
        cur.adbc_ingest('ing_flight', data, mode='append')
    assert psql('SELECT count(*) FROM ing_flight') == str(2 * n)
    with adbc() as conn, conn.cursor() as cur:
        cur.adbc_ingest('ing_flight', data.slice(0, 10), mode='replace')
    assert psql('SELECT count(*) FROM ing_flight') == '10'
    with adbc() as conn, conn.cursor() as cur:
        expect_error(lambda: cur.adbc_ingest('ing_flight', data, mode='create'), 'already exists')
    with adbc() as conn, conn.cursor() as cur:
        expect_error(lambda: cur.adbc_ingest('ing_missing', data, mode='append'), 'does not exist')


def pb_fields(b):
    """a protobuf message's length-delimited fields as bytes, and its varints
    as ints, {number: value}"""
    def rd(i):
        n = shift = 0
        while True:
            c = b[i]
            i += 1
            n |= (c & 0x7f) << shift
            shift += 7
            if not c & 0x80:
                return n, i
    out, i = {}, 0
    while i < len(b):
        key, i = rd(i)
        if key & 7 == 2:
            n, i = rd(i)
            out[key >> 3] = b[i:i + n]
            i += n
        elif key & 7 == 0:
            out[key >> 3], i = rd(i)
        else:
            raise ValueError('wire type %d' % (key & 7))
    return out


@test
def ingest_in_a_transaction():
    """an ingest in a Flight transaction, by its transaction_id: gone with
    its rollback, kept with its commit; without the id while one is open,
    refused as any statement is -- as adbc_driver_flightsql sends it"""
    psql('DROP TABLE IF EXISTS ing_tx; CREATE TABLE ing_tx (a int8); GRANT ALL ON ing_tx TO flight')
    table = pa.table({'a': pa.array(range(100), pa.int64())})
    client, opts = flight_client()
    for end, want in ((2, '0'), (1, '100')):       # END_TRANSACTION_ROLLBACK, _COMMIT
        res = list(client.do_action(fl.Action('BeginTransaction', any_cmd('ActionBeginTransactionRequest')),
                                    opts))
        txn = pb_fields(pb_fields(res[0].body.to_pybytes())[2])[1]
        options = varint(1 << 3) + varint(2) + varint(2 << 3) + varint(2)
        cmd = any_cmd('CommandStatementIngest', fbytes(1, options) + fstr(2, 'ing_tx') + fbytes(6, txn))
        writer, reader = client.do_put(fl.FlightDescriptor.for_command(cmd), table.schema, opts)
        writer.write_table(table)
        writer.done_writing()
        reader.read()
        writer.close()
        assert psql('SELECT count(*) FROM ing_tx') == '0'     # not before the transaction ends
        list(client.do_action(fl.Action('EndTransaction', any_cmd(
            'ActionEndTransactionRequest', fbytes(1, txn) + varint(2 << 3) + varint(end))), opts))
        assert psql('SELECT count(*) FROM ing_tx') == want
    client.close()
    with adbc(autocommit=False) as conn:
        with conn.cursor() as cur:
            expect_error(lambda: cur.adbc_ingest('ing_tx', table, mode='append'), 'must name it')
        conn.rollback()


@test
def ingest_with_table_options():
    """a table an ingest makes gets the access method and the storage
    parameters its options name (VF1); a table appended to keeps its own;
    another option, or a WITH list that is not one, refused"""
    table = pa.table({'a': pa.array(range(500), pa.int64()), 's': pa.array(['v%d' % i for i in range(500)])})
    psql('DROP TABLE IF EXISTS ing_opts')
    client, opts = flight_client()

    def ingest(name, options, if_exists=1):      # TABLE_NOT_EXIST_OPTION_CREATE, TABLE_EXISTS_OPTION_FAIL
        tdo = varint(1 << 3) + varint(1) + varint(2 << 3) + varint(if_exists)
        body = fbytes(1, tdo) + fstr(2, name)
        for k, v in options:
            body += fbytes(1000, fstr(1, k) + fstr(2, v))
        writer, reader = client.do_put(fl.FlightDescriptor.for_command(any_cmd('CommandStatementIngest', body)),
                                       table.schema, opts)
        writer.write_table(table)
        writer.done_writing()
        reader.read()
        writer.close()
    ingest('ing_opts', [('access_method', 'heap'), ('with', "fillfactor = 70, toast.autovacuum_enabled = false")])
    assert psql("SELECT amname || ' ' || array_to_string(c.reloptions, ',') FROM pg_class c JOIN pg_am a ON a.oid = c.relam "
                "WHERE relname = 'ing_opts'") == 'heap fillfactor=70', \
        psql("SELECT c.reloptions FROM pg_class c WHERE relname = 'ing_opts'")
    assert psql("SELECT array_to_string(t.reloptions, ',') FROM pg_class c JOIN pg_class t ON t.oid = c.reltoastrelid "
                "WHERE c.relname = 'ing_opts'") == 'autovacuum_enabled=false'
    assert psql('SELECT count(*), sum(a) FROM ing_opts') == '500|124750'
    # appended to: the table's own, whatever the options say
    ingest('ing_opts', [('with', 'fillfactor = 90')], if_exists=2)
    assert psql("SELECT array_to_string(reloptions, ',') FROM pg_class WHERE relname = 'ing_opts'") == 'fillfactor=70'
    assert psql('SELECT count(*) FROM ing_opts') == '1000'
    expect_error(lambda: ingest('ing_opts2', [('nosuch', 'x')]), 'is not one of this server')
    expect_error(lambda: ingest('ing_opts2', [('with', "fillfactor = 70) TABLESPACE pg_default --")]),
                 'not a list of storage parameters')
    expect_error(lambda: ingest('ing_opts2', [('with', "fillfactor = 70); DROP TABLE ing_opts; --")]),
                 'not a list of storage parameters')
    expect_error(lambda: ingest('ing_opts2', [('access_method', 'nosuch')]), 'does not exist')
    client.close()
    assert psql("SELECT count(*) FROM pg_class WHERE relname IN ('ing_opts', 'ing_opts2')") == '1'


@test
def ingest_into_mergetree():
    """where ch_table_engines is preloaded (flight.sh): an ingest makes a
    mergetree table of each store from its options (VF1), and loads the
    rows adbc_driver_postgresql's COPY loads into another, row for row"""
    if os.environ.get('FLIGHT_CHTE') != '1':
        print('    skipped: ch_table_engines is not installed')
        return
    import datetime
    n = 5000
    data = pa.table({
        'i8': pa.array(range(n), pa.int64()),
        'i4': pa.array([None if i % 7 == 0 else i for i in range(n)], pa.int32()),
        'tx': pa.array([None if i % 11 == 0 else 'row %d é' % i for i in range(n)], pa.string()),
        'd': pa.array([datetime.date(2020, 1, 1) + datetime.timedelta(days=i % 900) for i in range(n)],
                      pa.date32()),
        'n': pa.array([decimal.Decimal(i) / 100 for i in range(n)], pa.decimal128(15, 2)),
        'f': pa.array([i / 3 for i in range(n)], pa.float64()),
        'b': pa.array([i % 2 == 0 for i in range(n)], pa.bool_()),
        'ts': pa.array([datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc) +
                        datetime.timedelta(seconds=i) for i in range(n)], pa.timestamp('us', tz='UTC')),
        'bin': pa.array([bytes([i % 256]) * (i % 5) for i in range(n)], pa.binary()),
    })
    client, opts = flight_client()
    for store in ('pages', 'files'):
        name = 'ing_mt_' + store
        psql('DROP TABLE IF EXISTS %s, %s_copy' % (name, name))
        tdo = varint(1 << 3) + varint(1) + varint(2 << 3) + varint(1)     # create; fail if it exists
        body = fbytes(1, tdo) + fstr(2, name)
        for k, v in (('access_method', 'mergetree'), ('with', "order_by = 'i8', storage = '%s'" % store)):
            body += fbytes(1000, fstr(1, k) + fstr(2, v))
        writer, reader = client.do_put(fl.FlightDescriptor.for_command(any_cmd('CommandStatementIngest', body)),
                                       data.schema, opts)
        writer.write_table(data)
        writer.done_writing()
        reader.read()
        writer.close()
        got = psql("SELECT a.amname || ' ' || (c.reloptions @> ARRAY['order_by=i8', 'storage=%s']) FROM pg_class c "
                   "JOIN pg_am a ON a.oid = c.relam WHERE c.relname = '%s'" % (store, name))
        assert got == 'mergetree true', got
        psql("CREATE TABLE %s_copy (LIKE %s) USING mergetree WITH (order_by = 'i8', storage = '%s')"
             % (name, name, store))
        with pgdb.connect(PG_URI, autocommit=True) as conn, conn.cursor() as cur:
            cur.adbc_ingest(name + '_copy', data, mode='append')
        assert psql('SELECT count(*) FROM %s' % name) == str(n)
        diff = psql('SELECT count(*) FROM ((SELECT * FROM %s EXCEPT ALL SELECT * FROM %s_copy) '
                    'UNION ALL (SELECT * FROM %s_copy EXCEPT ALL SELECT * FROM %s)) x' % (name, name, name, name))
        assert diff == '0', diff
        assert int(psql("SELECT count(*) FROM ch.parts('%s')" % name)) > 0
    client.close()


def ingest_descriptor(table):
    """CommandStatementIngest of a table that must exist, appended to"""
    options = varint(1 << 3) + varint(2) + varint(2 << 3) + varint(2)
    return fl.FlightDescriptor.for_command(
        any_cmd('CommandStatementIngest', fbytes(1, options) + fstr(2, table)))


@test
def ingest_refuses_malformed_arrow():
    """a client's invalid UTF-8 fails the ingest, which loads nothing"""
    import struct
    psql('DROP TABLE IF EXISTS ing_bad; CREATE TABLE ing_bad (s text); GRANT ALL ON ing_bad TO flight')
    good = pa.array(['fine'] * 2000, pa.string())
    bad = pa.Array.from_buffers(pa.string(), 2, [None, pa.py_buffer(struct.pack('<3i', 0, 2, 4)),
                                                pa.py_buffer(b'ok\xff\xfe')])
    client, opts = flight_client()
    writer, reader = client.do_put(ingest_descriptor('ing_bad'), pa.schema([('s', pa.string())]), opts)

    def run():
        writer.write_table(pa.Table.from_arrays([good], names=['s']))
        writer.write_table(pa.Table.from_arrays([bad], names=['s']))
        writer.done_writing()
        reader.read()
        writer.close()
    expect_error(run, 'UTF-8')
    client.close()
    assert psql('SELECT count(*) FROM ing_bad') == '0'


@test
def ingest_from_a_client_that_dies():
    """a client killed in the middle of its stream loads nothing"""
    psql('DROP TABLE IF EXISTS ing_die; CREATE TABLE ing_die (a int8); GRANT ALL ON ing_die TO flight')
    code = r"""
import os, sys, pyarrow as pa, pyarrow.flight as fl
client = fl.FlightClient('grpc://127.0.0.1:%s' % os.environ['FLIGHT_PORT'])
token = client.authenticate_basic_token('flight', sys.argv[1],
                                        fl.FlightCallOptions(headers=[(b'database', b'flight')]))
opts = fl.FlightCallOptions(headers=[token])
cmd = bytes.fromhex(sys.argv[2])
writer, reader = client.do_put(fl.FlightDescriptor.for_command(cmd), pa.schema([('a', pa.int64())]), opts)
for i in range(20):
    writer.write_table(pa.table({'a': pa.array(range(1000), pa.int64())}))
os._exit(0)
"""
    cmd = ingest_descriptor('ing_die').command
    subprocess.run([sys.executable, '-c', code, PASSWORD, cmd.hex()], check=True, timeout=60)
    time.sleep(2)
    assert psql('SELECT count(*) FROM ing_die') == '0'


@test
def prepared_insert_batches():
    """executemany of a prepared INSERT of parameters: its batches as one
    INSERT ... SELECT, and into a table with a trigger a row at a time; the
    same rows, the columns not given their defaults, either way"""
    import datetime
    psql('DROP TABLE IF EXISTS pins, pins_trig; DROP FUNCTION IF EXISTS pins_noop(); '
         'CREATE TABLE pins (id int8, s varchar(20), d date, n numeric(10,2), k int DEFAULT 7); '
         'CREATE TABLE pins_trig (LIKE pins INCLUDING DEFAULTS); '
         'CREATE FUNCTION pins_noop() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RETURN NEW; END$$; '
         'CREATE TRIGGER t BEFORE INSERT ON pins_trig FOR EACH ROW EXECUTE FUNCTION pins_noop(); '
         'GRANT ALL ON pins, pins_trig TO flight')
    n = 2500
    data = pa.table({
        'id': pa.array(range(n), pa.int64()),
        's': pa.array([None if i % 13 == 0 else 's%d' % i for i in range(n)], pa.string()),
        'd': pa.array([datetime.date(2001, 2, 3) + datetime.timedelta(days=i) for i in range(n)], pa.date32()),
        'n': pa.array([decimal.Decimal(i) / 4 for i in range(n)], pa.decimal128(10, 2)),
    })
    with adbc() as conn, conn.cursor() as cur:
        cur.executemany('INSERT INTO pins (id, s, d, n) VALUES ($1, $2, $3, $4)', data)
        cur.executemany('INSERT INTO pins_trig (id, s, d, n) VALUES ($1, $2, $3, $4)', data)
    assert psql('SELECT count(*), sum(k) FROM pins') == '%d|%d' % (n, 7 * n)
    diff = psql('SELECT count(*) FROM ((TABLE pins EXCEPT ALL TABLE pins_trig) '
                'UNION ALL (TABLE pins_trig EXCEPT ALL TABLE pins)) x')
    assert diff == '0', diff
    # a value too long for its column fails the whole statement, as it would a row at a time
    with adbc() as conn, conn.cursor() as cur:
        expect_error(lambda: cur.executemany('INSERT INTO pins (id, s) VALUES ($1, $2)',
                                             pa.table({'id': pa.array([1, 2], pa.int64()),
                                                       's': pa.array(['ok', 'x' * 30])})),
                     'value too long')
    assert psql('SELECT count(*) FROM pins') == str(n)


@test
def flight_transaction_rolls_back():
    """a Flight transaction: what it inserted is gone after its rollback, and kept after a commit"""
    psql('DROP TABLE IF EXISTS tx; CREATE TABLE tx (i int4); GRANT ALL ON tx TO flight')
    conn = adbc(autocommit=False)
    with conn.cursor() as cur:
        # sent as a query, run at its FlightInfo, its row count as total_records
        cur.execute('INSERT INTO tx VALUES (1), (2)')
        assert cur.rowcount == 2, cur.rowcount
    assert psql('SELECT count(*) FROM tx') == '0', 'the transaction\'s rows, seen outside it'
    conn.rollback()
    with conn.cursor() as cur:
        cur.execute('INSERT INTO tx VALUES (3)')
    conn.commit()
    conn.close()
    assert psql('SELECT string_agg(i::text, \',\') FROM tx') == '3'


@test
def updates_answered_on_their_descriptor():
    """a CommandStatementUpdate answered while the client's stream is open, as
    Arrow Java's FlightSqlClient.executeUpdate() reads its PutResult before it
    ends its DoPut; DDL and SET counting 0 rows, which the Flight SQL JDBC
    driver needs, where -1 reads as a query's"""
    psql('DROP TABLE IF EXISTS upd; CREATE TABLE upd (i int4); GRANT ALL ON upd TO flight')
    client, opts = flight_client(timeout=30)

    def update(sql):
        desc = fl.FlightDescriptor.for_command(any_cmd('CommandStatementUpdate', fstr(1, sql)))
        writer, reader = client.do_put(desc, pa.schema([]), opts)
        # a batch of nothing: the descriptor goes out, and the stream stays open
        writer.write_batch(pa.RecordBatch.from_arrays([], schema=pa.schema([])))
        meta = reader.read()
        assert meta is not None, 'no PutResult for %s before the client ended its stream' % sql
        writer.close()
        n = pb_fields(meta.to_pybytes()).get(1, 0)      # DoPutUpdateResult's record_count
        return n - (1 << 64) if n >= 1 << 63 else n
    got = update('INSERT INTO upd VALUES (1), (2), (3)')
    assert got == 3, got
    got = update('CREATE TEMP TABLE upd_temp (i int4)')
    assert got == 0, got
    got = update("SET work_mem = '8MB'")
    assert got == 0, got
    # the session goes on: its temporary table, and its setting
    _, t = raw_command(client, opts, any_cmd('CommandStatementQuery', fstr(
        1, "SELECT count(*) AS n, current_setting('work_mem') AS w FROM upd_temp")))
    assert t.to_pylist() == [{'n': 0, 'w': '8MB'}], t.to_pylist()
    client.close()
    assert psql('SELECT count(*) FROM upd') == '3'


def login(user, password, tls=False, database=DB):
    client, opts = flight_client(user, password, tls=tls, database=database)
    _, t = raw_command(client, opts, any_cmd('CommandStatementQuery', fstr(1, 'SELECT current_user::text AS u')))
    client.close()
    return t.column('u')[0].as_py()


@test
def logins_follow_pg_hba_and_roles():
    """pg_hba.conf's reject and hostssl lines, rolcanlogin, rolvaliduntil, rolconnlimit"""
    assert login('flight', PASSWORD) == 'flight'
    expect_error(lambda: login('flight', 'wrong'), 'password authentication failed')
    expect_error(lambda: login('reject_user', 'reject-pass'), 'rejects connection', '127.0.0.1')
    expect_error(lambda: login('ssl_user', 'ssl-pass'), 'rejects connection', 'no encryption')
    assert login('ssl_user', 'ssl-pass', tls=True) == 'ssl_user'
    expect_error(lambda: login('nologin_user', 'nologin-pass'), 'not permitted to log in')
    expect_error(lambda: login('expired_user', 'expired-pass'), 'password authentication failed')
    assert login('md5_user', 'md5-pass') == 'md5_user'
    assert login('pw_user', 'pw-pass') == 'pw_user'
    assert login('trust_user', 'anything') == 'trust_user'
    expect_error(lambda: login('cert_user', 'cert-pass', tls=True), 'client certificate')
    expect_error(lambda: login('flight', PASSWORD, database='nosuchdb'), 'does not exist')
    # rolconnlimit counts Flight sessions
    first, opts = flight_client('limited_user', 'limited-pass')
    try:
        expect_error(lambda: flight_client('limited_user', 'limited-pass'), 'too many connections for role')
    finally:
        first.close()
    time.sleep(0.5)
    assert login('limited_user', 'limited-pass') == 'limited_user'


@test
def session_in_pg_stat_activity():
    """a session is in pg_stat_activity, with the client's address; its TLS in pg_stat_ssl"""
    client, opts = flight_client(tls=True, appname='flight-activity-test')
    try:
        raw_command(client, opts, any_cmd('CommandStatementQuery', fstr(1, 'SELECT 1 AS one')))
        row = psql("SELECT backend_type, usename, datname, host(client_addr), s.ssl "
                   "FROM pg_stat_activity a JOIN pg_stat_ssl s USING (pid) "
                   "WHERE application_name = 'flight-activity-test'")
        assert row == 'vexec_flight session|flight|flight|127.0.0.1|t', row
    finally:
        client.close()


def session_pid(appname, timeout=10):
    deadline = time.time() + timeout
    while time.time() < deadline:
        pid = psql("SELECT pid FROM pg_stat_activity WHERE application_name = '%s' AND state = 'active'" % appname)
        if pid:
            return int(pid.split('\n')[0])
        time.sleep(0.05)
    raise AssertionError('no active session %s' % appname)


BIG = "SELECT g, repeat('x', 1000) AS pad FROM generate_series(1, 20000000) g"


def stream_slowly(client, opts, info, result, pause=0.05):
    n = 0
    try:
        reader = client.do_get(info.endpoints[0].ticket, opts)
        while True:
            chunk = reader.read_chunk()
            n += chunk.data.num_rows
            time.sleep(pause)
    except StopIteration:
        result['error'] = None
    except Exception as e:
        result['error'] = str(e)
    result['rows'] = n


def check_stream_ended(how, appname, end):
    client, opts = flight_client(appname=appname)
    info = client.get_flight_info(fl.FlightDescriptor.for_command(any_cmd('CommandStatementQuery', fstr(1, BIG))), opts)
    result = {}
    th = threading.Thread(target=stream_slowly, args=(client, opts, info, result))
    th.start()
    pid = session_pid(appname)
    time.sleep(0.3)
    end(pid, info)
    th.join(60)
    assert not th.is_alive(), '%s: the stream did not end' % how
    assert result.get('error'), '%s: the stream ended without an error' % how
    client.close()
    return result['error']


@test
def cancels_end_the_stream():
    """pg_cancel_backend(), CancelFlightInfo and pg_terminate_backend() end a stream with an error"""
    err = check_stream_ended('pg_cancel_backend', 'flight-cancel',
                             lambda pid, info: psql('SELECT pg_cancel_backend(%d)' % pid))
    assert 'canceling statement' in err, err

    def cancel_flight_info(pid, info):
        other, opts = flight_client()
        body = fbytes(1, info.serialize())     # CancelFlightInfoRequest{info}
        res = list(other.do_action(fl.Action('CancelFlightInfo', body), opts))
        other.close()
        assert res and res[0].body.to_pybytes() in (b'\x08\x02', b'\x08\x01'), res
    err = check_stream_ended('CancelFlightInfo', 'flight-cfi', cancel_flight_info)
    assert 'cancel' in err.lower(), err

    err = check_stream_ended('pg_terminate_backend', 'flight-terminate',
                             lambda pid, info: psql('SELECT pg_terminate_backend(%d)' % pid))
    assert err, err


@test
def cancel_on_the_same_connection():
    """CancelFlightInfo on the connection that streams: served between two messages"""
    client, opts = flight_client(appname='flight-cfi-same')
    info = client.get_flight_info(fl.FlightDescriptor.for_command(any_cmd('CommandStatementQuery', fstr(1, BIG))), opts)
    result = {}
    th = threading.Thread(target=stream_slowly, args=(client, opts, info, result))
    th.start()
    session_pid('flight-cfi-same')
    time.sleep(0.3)
    res = list(client.do_action(fl.Action('CancelFlightInfo', fbytes(1, info.serialize())), opts))
    th.join(60)
    assert not th.is_alive() and result.get('error'), result
    assert res and res[0].body.to_pybytes() == b'\x08\x01', res     # CANCEL_STATUS_CANCELLED
    client.close()


@test
def only_with_the_vector_executor():
    """with vexec.mode off every statement fails with FAILED_PRECONDITION, naming vexec.mode"""
    with adbc('off_user', 'off-pass') as conn:
        expect_error(lambda: fetch(conn, 'SELECT 1'), 'vexec.mode')
    client, opts = flight_client()
    q = any_cmd('CommandStatementQuery', fstr(1, 'SELECT 1 AS one'))
    raw_command(client, opts, q)
    # SetSessionOptions {"vexec.mode": "off"}: a map entry, its value a string
    entry = fstr(1, 'vexec.mode') + fbytes(2, fstr(1, 'off'))
    list(client.do_action(fl.Action('SetSessionOptions', fbytes(1, entry)), opts))
    err = expect_error(lambda: raw_command(client, opts, q), 'vexec.mode')
    entry = fstr(1, 'vexec.mode') + fbytes(2, fstr(1, 'force'))
    list(client.do_action(fl.Action('SetSessionOptions', fbytes(1, entry)), opts))
    _, t = raw_command(client, opts, q)
    assert t.column('one').to_pylist() == [1]
    client.close()


def scratch_server(name, conf):
    """a server of its own, in a scratch directory, started: its directory"""
    d = os.path.join(os.environ.get('TMPDIR', '/tmp'), 'flight-%s' % name)
    subprocess.run(['rm', '-rf', d], check=True)
    os.makedirs(d)
    r = subprocess.run(['initdb', '-D', d + '/data', '-N', '-U', 'postgres', '--locale=C', '-E', 'UTF8'],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    with open(d + '/data/postgresql.auto.conf', 'a') as f:
        f.write("listen_addresses = ''\nunix_socket_directories = '%s'\nport = %d\n%s\n"
                % (d, int(os.environ['FLIGHT_NODEPORT0']) + 100, conf))
    r = subprocess.run(['pg_ctl', '-D', d + '/data', '-l', d + '/log', '-w', 'start'], capture_output=True, text=True)
    assert r.returncode == 0, open(d + '/log').read()
    return d


def scratch_stop(d):
    subprocess.run(['pg_ctl', '-D', d + '/data', '-m', 'immediate', 'stop'], capture_output=True)
    subprocess.run(['rm', '-rf', d])


def scratch_psql(d, sql):
    r = subprocess.run(['psql', '-X', '-At', '-h', d, '-p', str(int(os.environ['FLIGHT_NODEPORT0']) + 100),
                        '-d', 'postgres', '-c', sql], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return r.stdout.strip()


def refused(port):
    import socket
    try:
        socket.create_connection(('127.0.0.1', port), timeout=2).close()
        return False
    except OSError:
        return True


@test
def no_endpoint_without_address_or_vexec():
    """an empty vexec_flight.listen_addresses starts no acceptor; without vexec the acceptor exits with a WARNING, once"""
    base = os.environ.get('FLIGHT_PRELOAD_BASE', '')
    port = PORT + 1
    acceptors = "SELECT count(*) FROM pg_stat_activity WHERE backend_type = 'vexec_flight acceptor'"
    assert psql(acceptors, db='postgres') == '1', 'the suite\'s server has no acceptor'
    # no address: vexec and vexec_flight loaded, and no acceptor
    d = scratch_server('noaddress', "shared_preload_libraries = '%svexec,vexec_flight'\nvexec_flight.port = %d"
                       % (base + ',' if base else '', port))
    try:
        time.sleep(2)
        assert scratch_psql(d, acceptors) == '0', 'an acceptor without an address'
        assert scratch_psql(d, "SHOW vexec_flight.listen_addresses") == ''
        assert refused(port), 'something listens on the Flight port'
    finally:
        scratch_stop(d)
    # an address, and no vexec: the acceptor's WARNING, and no restart
    d = scratch_server('novexec', "shared_preload_libraries = '%svexec_flight'\n"
                       "vexec_flight.listen_addresses = '127.0.0.1'\nvexec_flight.port = %d"
                       % (base + ',' if base else '', port))
    try:
        want = 'WARNING:  vexec_flight serves Flight only with vexec, which is not loaded'
        deadline = time.time() + 10
        while want not in open(d + '/log').read() and time.time() < deadline:
            time.sleep(0.2)
        time.sleep(6)       # the acceptor's restart time is 5 s: it is not started again
        log = open(d + '/log').read()
        assert log.count(want) == 1, log
        assert scratch_psql(d, acceptors) == '0'
        assert refused(port), 'something listens on the Flight port'
    finally:
        scratch_stop(d)


def rss_kb(pid):
    with open('/proc/%d/status' % pid) as f:
        for line in f:
            if line.startswith('VmRSS:'):
                return int(line.split()[1])
    return 0


@test
def slow_client_holds_one_batch():
    """a slow client: the session waits, its memory near one batch, on a result of 20 GB"""
    client, opts = flight_client(appname='flight-slow')
    info = client.get_flight_info(fl.FlightDescriptor.for_command(any_cmd('CommandStatementQuery', fstr(1, BIG))), opts)
    result = {}
    th = threading.Thread(target=stream_slowly, args=(client, opts, info, result, 0.02))
    th.start()
    pid = session_pid('flight-slow')
    samples = []
    for _ in range(40):
        samples.append(rss_kb(pid))
        time.sleep(0.1)
    psql('SELECT pg_cancel_backend(%d)' % pid)
    th.join(60)
    client.close()
    growth = max(samples) - min(samples)
    print('    the session\'s resident memory: %d to %d kB over %d samples in %.0f s, while the client read %d rows'
          % (min(samples), max(samples), len(samples), len(samples) * 0.1, result.get('rows', 0)))
    assert growth < 64 * 1024, 'the session grew by %d kB while the client read slowly' % growth


def main():
    setup_roles()
    failed = 0
    tests = [t for t in TESTS if not sys.argv[1:] or t.__name__ in sys.argv[1:]]
    for t in tests:
        start = time.time()
        try:
            t()
            print('  ok %s (%.1f s): %s' % (t.__name__, time.time() - start, t.__doc__))
        except Exception as e:
            failed += 1
            print('  FAILED %s: %s' % (t.__name__, t.__doc__))
            traceback.print_exc()
            sys.stdout.flush()
    print('%d of %d tests passed' % (len(tests) - failed, len(tests)))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
