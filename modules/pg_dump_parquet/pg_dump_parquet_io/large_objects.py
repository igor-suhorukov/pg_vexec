# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Large objects as a binary table or individual files with a Parquet index."""
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from io import BytesIO
from itertools import chain
import re
from uuid import uuid4

import pyarrow as pa
from pyarrow import parquet

from .writer import DigestWriter


CHUNK = 1024 * 1024
INDEX = "metadata/index.parquet"
TABLE = "large_objects"
NAMESPACE = "pg_dump_parquet"
SCHEMA = pa.schema([
    pa.field("oid", pa.uint32(), nullable=False),
    pa.field("path", pa.string(), nullable=False),
    pa.field("size", pa.int64(), nullable=False),
    pa.field("sha256", pa.string(), nullable=False),
    pa.field("owner", pa.string()),
    pa.field("acl", pa.string()),
    pa.field("acl_sql", pa.string()),
    pa.field("comment", pa.string()),
    pa.field("security_labels", pa.list_(pa.struct([("provider", pa.string()), ("label", pa.string())]))),
])


def table_schema(large=False):
    # Iceberg has no unsigned integer type. As with ordinary oid columns, a
    # signed long covers the full range. Iceberg scans use 64-bit offsets.
    string = pa.large_string() if large else pa.string()
    binary = pa.large_binary() if large else pa.binary()
    list_type = pa.large_list if large else pa.list_

    def field(number, name, kind, nullable=True):
        return pa.field(name, kind, nullable=nullable, metadata={"PARQUET:field_id": str(number)})

    labels = pa.struct([field(11, "provider", string), field(12, "label", string)])
    return pa.schema([
        field(1, "oid", pa.int64(), False),
        field(2, "size", pa.int64(), False),
        field(3, "sha256", string, False),
        field(4, "owner", string),
        field(5, "acl", string),
        field(6, "acl_sql", string),
        field(7, "comment", string),
        field(8, "security_labels", list_type(field(10, "element", labels))),
        field(9, "payload", binary, False),
    ])


def metadata(header):
    number, owner, acl, commands, comment, *labels = header.decode().split("\0")
    oid = int(number)
    if not 0 < oid <= 0xffffffff or len(labels) % 2:
        raise ValueError("invalid large object metadata")
    return dict(oid=oid, owner=owner or None, acl=acl or None,
                acl_sql=commands or None, comment=comment or None,
                security_labels=[dict(provider=p, label=v) for p, v in zip(labels[::2], labels[1::2])])


def table_batches(stream, block, schema, entry):
    """Build the Arrow binary buffer directly, keeping each OID in one row."""
    fields = schema.remove(schema.get_field_index("payload"))

    def batch():
        values = pa.Array.from_buffers(pa.binary(), len(rows), [
            None, pa.array(offsets, pa.int32()).buffers()[1], pa.py_buffer(data)])
        return pa.Table.from_pylist(rows, schema=fields).append_column(schema.field("payload"), values)

    rows, offsets, data = [], [0], bytearray()
    while stream and (header := block(stream)):
        row = metadata(header)
        digest = sha256()
        while part := block(stream):
            if rows and len(data) + len(part) > 8 * CHUNK:
                # Keep a single big value in its own 32-bit offset buffer.
                yield batch()
                data = data[offsets[-1]:]
                rows, offsets = [], [0]
            digest.update(part)
            data.extend(part)
        size = len(data) - offsets[-1]
        row.update(size=size, sha256=digest.hexdigest())
        rows.append(row)
        offsets.append(len(data))
        entry["rows"] += 1
        entry["bytes"] += size
        if len(rows) >= 1024 or len(data) >= 8 * CHUNK:
            yield batch()
            rows, offsets, data = [], [0], bytearray()
    if rows:
        yield batch()
    elif not entry["rows"]:
        yield schema.empty_table()


def chunks(stream, block):
    """Coalesce pg_dump's small lo_read blocks without buffering a whole object."""
    data = bytearray()
    while part := block(stream):
        data.extend(part)
        if len(data) >= CHUNK:
            yield data
            data = bytearray()
    if data:
        yield data


def write_payload(storage, entry, data):
    digest = sha256()
    with storage.open_sidecar(entry["path"]) as out:
        for chunk in data:
            out.write(chunk)
            digest.update(chunk)
        entry.update(size=out.tell(), sha256=digest.hexdigest())
    return entry


def uploads(output, stream, block, prefix):
    # Overlap small S3 PUTs. Only the main thread ever reads the shared pipe.
    # Larger objects go directly to the filesystem's streaming upload.
    pending = deque()
    with ThreadPoolExecutor(max_workers=4) as pool:
        while header := block(stream):
            entry = metadata(header)
            entry["path"] = f"{prefix}{entry['oid']}.bin"
            data = chunks(stream, block)
            first = next(data, b"")
            if output.s3 and len(first) < CHUNK:
                pending.append(pool.submit(write_payload, output, entry, [first]))
                if len(pending) >= 8:
                    yield pending.popleft().result()
            else:
                yield write_payload(output, entry, chain([first], data))
        for task in pending:
            yield task.result()


def save_objects(output, stream, block):
    # A failed Iceberg update must never overwrite the published export.
    prefix = "large_objects/" + (uuid4().hex + "/" if output.updating else "")
    count = total = 0
    rows = []
    with output.open_sidecar(prefix + INDEX) as target:
        sink = DigestWriter(target)
        with parquet.ParquetWriter(sink, SCHEMA, write_page_checksum=True, use_dictionary=["owner", "acl"],
                                   **output.opts.compression) as index:
            for entry in uploads(output, stream, block, prefix):
                count += 1
                total += entry["size"]
                rows.append(entry)
                if len(rows) == 1024:
                    index.write_table(pa.Table.from_pylist(rows, schema=SCHEMA))
                    rows.clear()
            if rows:
                index.write_table(pa.Table.from_pylist(rows, schema=SCHEMA))
    output.extras["sha256"][prefix + INDEX] = sink.digest.hexdigest()
    output.extras["large_objects"] = dict(layout="objects", index=prefix + INDEX, count=count, bytes=total)


def downloads(storage, prefix, entries):
    """Prefetch small S3 payloads with bounded memory. Keep libpq on the caller thread."""
    def fetch(path):
        with storage.fs.open_input_stream(path) as source:
            # Bound the read even if a damaged object is larger than advertised.
            return source.read(CHUNK)

    pending = deque()
    with ThreadPoolExecutor(max_workers=4) as pool:
        for entry in entries:
            oid = entry["oid"]
            if not oid or entry["path"] != f"{prefix}{oid}.bin":
                raise ValueError("unexpected large object path or OID in index")
            path = storage.root + "/" + entry["path"]
            if storage.s3 and entry["size"] < CHUNK:
                pending.append((entry, pool.submit(fetch, path)))
                if len(pending) >= 8:
                    row, task = pending.popleft()
                    yield row, BytesIO(task.result())
            else:
                yield entry, storage.fs.open_input_stream(path)
        for row, task in pending:
            yield row, BytesIO(task.result())


def load_payload(cur, entry, source):
    oid = entry["oid"]
    digest = sha256()
    size = 0
    with source:
        # lo_from_bytea creates the requested OID, including for an empty file.
        # PostgreSQL rejects an OID collision instead of modifying a live object.
        data = source.read(CHUNK)
        if cur is not None:
            cur.execute("SELECT pg_catalog.lo_from_bytea(%s::oid, %s)", (oid, data))
        while data:
            size += len(data)
            digest.update(data)
            data = source.read(CHUNK)
            if data and cur is not None:
                cur.execute("SELECT pg_catalog.lo_put(%s::oid, %s, %s)", (oid, size, data))
    if size != entry["size"] or digest.hexdigest() != entry["sha256"]:
        raise ValueError(f"large object {oid} failed size or SHA-256 verification")
    if cur is None:
        return size

    from psycopg import sql
    # This is a validated PostgreSQL OID. Other values use the
    # driver's identifier and literal quoting. pg_dump supplies ACL commands.
    number = sql.SQL(str(oid))
    if entry["owner"] is not None:
        cur.execute(sql.SQL("ALTER LARGE OBJECT {} OWNER TO {}").format(number, sql.Identifier(entry["owner"])))
    if entry["comment"] is not None:
        cur.execute(sql.SQL("COMMENT ON LARGE OBJECT {} IS {}").format(number, sql.Literal(entry["comment"])))
    for label in entry["security_labels"]:
        cur.execute(sql.SQL("SECURITY LABEL FOR {} ON LARGE OBJECT {} IS {}").format(
            sql.Identifier(label["provider"]), number, sql.Literal(label["label"])))
    if entry["acl_sql"]:
        cur.execute(entry["acl_sql"], prepare=False)
    return size


def restore_table(cur, item, schema, reader):
    if (schema.names != item.get("columns", schema.names)
            or not schema.equals(table_schema()) and not schema.equals(table_schema(large=True))):
        raise ValueError("unexpected large object table schema")
    count = total = 0
    for batch in reader:
        # Avoid converting a whole batch of binary payloads to Python bytes.
        payloads = batch.column("payload")
        rows = batch.drop_columns(["payload"]).to_pylist()
        for entry, payload in zip(rows, payloads):
            if not 0 < entry["oid"] <= 0xffffffff or not payload.is_valid:
                raise ValueError("invalid large object OID or payload")
            total += load_payload(cur, entry, pa.BufferReader(payload.as_buffer()))
            count += 1
    if count != item.get("rows", count) or total != item.get("bytes", total):
        raise ValueError("large object totals do not match the manifest")
    return {"layout": "table", "count": count, "bytes": total}


def restore_objects(cur, storage, item):
    prefix = item["index"].removesuffix(INDEX)
    if not re.fullmatch(r"large_objects/(?:[0-9a-f]{32}/)?", prefix) or item["index"] != prefix + INDEX:
        raise ValueError("unexpected large object index path")
    path = storage.root + "/" + item["index"]
    count = total = 0
    with storage.fs.open_input_file(path) as file, parquet.ParquetFile(file, page_checksum_verification=True) as index:
        storage.check_file(item["index"], file)
        if not index.schema_arrow.equals(SCHEMA) or index.metadata.num_rows != item["count"]:
            raise ValueError("large object index does not match the manifest")
        entries = (row for batch in index.iter_batches(batch_size=1024) for row in batch.to_pylist())
        for entry, source in downloads(storage, prefix, entries):
            total += load_payload(cur, entry, source)
            count += 1
    if count != item["count"] or total != item["bytes"]:
        raise ValueError("large object totals do not match the manifest")
    return {"layout": "objects", "count": count, "bytes": total}
