# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Stream COPY batches between PostgreSQL and local or S3 table files."""
import argparse
from codecs import BOM_UTF8
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import fcntl
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
from tempfile import NamedTemporaryFile
from threading import Lock
from urllib.parse import urlsplit
from uuid import uuid4

import pyarrow as pa
from pyarrow import csv, fs, parquet

from . import large_objects
from .cluster_objects import restore_globals, restore_options, save_globals
from .writer import DigestWriter, Writer, catalog_options, file_groups, options, validate_catalog


_progress_lock = Lock()


def print_event(event):
    # Export workers can finish simultaneously. Keep each JSON line intact.
    with _progress_lock:
        print(json.dumps(event), flush=True)


def progress_option(parser):
    parser.add_argument("--progress-json", action="store_true",
                        help="write JSON progress events to standard output")


def block(stream):
    """An empty block ends a table or worker. Unexpected EOF is a failed dump."""
    header = stream.read(4)
    if len(header) != 4:
        raise EOFError("incomplete COPY stream")
    size, = struct.unpack("!I", header)
    data = stream.read(size)
    if len(data) != size:
        raise EOFError("incomplete COPY batch")
    return data


def arrow_type(pg_type, iceberg):
    # pg_dump obtains these names with pg_catalog.format_type and a secure
    # search_path. Preserve unbounded numeric and extension types as text.
    types = {
        "boolean": pa.bool_(), "smallint": pa.int32() if iceberg else pa.int16(),
        "integer": pa.int32(), "bigint": pa.int64(), "oid": pa.int64(),
        "real": pa.float32(), "double precision": pa.float64(),
        "bytea": pa.binary(), "date": pa.date32(),
        "time without time zone": pa.time64("us"),
        "timestamp without time zone": pa.timestamp("us"),
        "timestamp with time zone": pa.timestamp("us", tz="UTC"),
    }
    decimal = re.fullmatch(r"numeric\((\d+),(\d+)\)", pg_type)
    if decimal:
        precision, scale = map(int, decimal.groups())
        if scale <= precision <= 38:
            return pa.decimal128(precision, scale)
    return types.get(re.sub(r"\(\d+\)", "", pg_type), pa.string())


def batches(stream, schema):
    # Use the native Arrow parser. PostgreSQL quotes a literal \N and leaves
    # the NULL marker unquoted. Quoted newlines never cross a block boundary.
    binary = [i for i, f in enumerate(schema) if pa.types.is_binary(f.type)]
    convert = csv.ConvertOptions(
        column_types=schema, strings_can_be_null=True, quoted_strings_can_be_null=False,
        null_values=[r"\N"], true_values=["t"], false_values=["f"])
    parse = csv.ParseOptions(newlines_in_values=True, ignore_empty_lines=False)
    while data := block(stream):
        # Arrow strips one leading BOM as a file signature. Here it is data.
        if data.startswith(BOM_UTF8):
            data = BOM_UTF8 + data
        read = csv.ReadOptions(column_names=schema.names, block_size=len(data) + 1,
                               use_threads=False)
        table = csv.read_csv(pa.py_buffer(data), read_options=read,
                             parse_options=parse, convert_options=convert)
        for i in binary:
            # SET bytea_output = hex is applied on every database connection.
            values = (None if v is None else bytes.fromhex(v[2:].decode("ascii"))
                      for v in table.column(i).to_pylist())
            table = table.set_column(i, schema.field(i), pa.array(values, pa.binary()))
        yield table


def component(identifier):
    """One reversible safe component, including for '..', slashes and quotes."""
    if re.fullmatch(r"[A-Za-z0-9_-]+", identifier):
        return identifier
    return "~" + identifier.encode("utf-8").hex()


class Storage:
    def __init__(self, path):
        path = os.fspath(path)
        self.s3 = path.startswith("s3://")
        self.properties = {}
        if self.s3:
            uri = urlsplit(path)
            key = uri.path.strip("/")
            if (not re.fullmatch(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]", uri.netloc)
                    or uri.query or uri.fragment or not key
                    or any(p in ("", ".", "..") for p in key.split("/"))):
                raise ValueError("expected s3://BUCKET/PREFIX without credentials or query parameters")
            self.root = uri.netloc + "/" + key
            endpoint = os.getenv("AWS_ENDPOINT_URL_S3") or os.getenv("AWS_ENDPOINT_URL")
            region = os.getenv("AWS_REGION") or os.getenv("AWS_DEFAULT_REGION")
            if endpoint:
                self.properties["s3.endpoint"] = endpoint
                region = region or "us-east-1"
            self.fs = fs.S3FileSystem(region=region, endpoint_override=endpoint)
            self.properties["s3.region"] = self.fs.region
        else:
            if "://" in path:
                raise ValueError("use a filesystem path or an s3:// URI")
            self.root = os.path.abspath(path)
            self.fs = fs.LocalFileSystem()
        self.prefix = "s3://" if self.s3 else "file://"
        self.checksums = None

    def check_file(self, name, source):
        """Only verify paths resolved by the reader, never open paths from the digest map."""
        if self.checksums is None:
            return
        source.seek(0)
        digest = sha256()
        while chunk := source.read(1024**2):
            digest.update(chunk)
        if digest.hexdigest() != self.checksums.pop(name, None):
            raise ValueError(f"SHA-256 mismatch for {name}")
        source.seek(0)

    @contextmanager
    def sidecar(self, item, name):
        if not re.fullmatch(r"(?:[0-9a-f]{32}-)?" + re.escape(name), item["file"]):
            raise ValueError(f"unexpected {name} path in manifest")
        with self.fs.open_input_file(self.root + "/" + item["file"]) as source:
            if source.size() != item["size"]:
                raise ValueError(f"incorrect size for {name}")
            self.check_file(item["file"], source)
            yield source

    def script_path(self, relative):
        # A standalone file and its SQL companions can be moved together.
        return self.root + ("." if self.root.lower().endswith(".parquet") else "/") + relative

    def read_script(self, relative, name):
        if not re.fullmatch(r"(?:[0-9a-f]{32}-)?" + re.escape(name), relative):
            raise ValueError(f"unexpected {name} path in manifest")
        with self.fs.open_input_file(self.script_path(relative)) as source:
            self.check_file(relative, source)
            return source.read().decode("utf-8")


class Destination(Storage):
    def __init__(self, path, fmt, tables, sync, opts):
        super().__init__(path)
        self.iceberg = fmt == "iceberg"
        self.opts = opts
        self.remote = self.iceberg and opts.iceberg_catalog in ("rest", "lakekeeper")
        self.updating = self.iceberg and opts.write_mode != "create"
        self.previous = {}
        self.previous_objects = None
        self.extras = {"sha256": {}}
        self.scripts = {}
        self.plan = {}
        self.single = not self.iceberg and path.lower().endswith(".parquet")
        if self.single and tables != 1:
            raise ValueError("a .parquet file requires exactly one selected table")
        if self.single and opts.globals:
            raise ValueError("cluster objects require a directory or S3 prefix")
        if self.single and opts.large_objects:
            raise ValueError("large objects require a directory or --no-large-objects")
        if self.single and opts.target_file_size:
            raise ValueError("--target-file-size requires a directory")
        self.sync = sync and not self.s3
        if self.iceberg and any(c in self.root for c in "#?;"):
            raise ValueError("Iceberg destination contains a URI delimiter")
        if not self.single and self.root.lower().endswith((".parquet", ".metadata.json")):
            raise ValueError("use a directory name without a data file suffix")

    def restore_plan(self, data, count):
        parts = data.decode("utf-8").split("\0")
        if len(parts) != 5 * count + 2:
            raise ValueError("invalid restore plan")
        # New filenames keep the old manifest usable throughout an update.
        prefix = f"{uuid4().hex}-" if self.updating else ""
        for key, name, script in [("pre_data", "pre-data.sql", parts[0]),
                                  ("post_data", "post-data.sql", parts[-1])]:
            self.extras[key] = prefix + name
            self.scripts[prefix + name] = script
        for i in range(count):
            start = 1 + 5 * i
            before, schema, name, target_schema, target_name = parts[start:start + 5]
            mapping = {}
            if (target_schema, target_name) != (schema, name):
                mapping["target"] = [target_schema, target_name]
            # Ordinarily the archiver emits only a TABLE DATA heading here.
            # Preserve actual commands such as trigger and owner switches at
            # the exact COPY boundary, without parsing or splitting SQL.
            if any(line.strip() and not line.lstrip().startswith("--") for line in before.splitlines()):
                relative = prefix + f"before-{i:05d}.sql"
                mapping["before"] = relative
                self.scripts[relative] = before
            self.plan[schema, name] = mapping

    @contextmanager
    def prepare(self):
        if self.remote:
            names = {(self.opts.catalog_namespace or schema, name) for schema, name in self.plan}
            if len(names) != len(self.plan):
                raise ValueError("catalog namespace would map multiple source tables to one identifier")
            identifier = (self.opts.catalog_namespace or large_objects.NAMESPACE, large_objects.TABLE)
            if self.opts.large_objects == "table" and identifier in names:
                raise ValueError("large object table conflicts with a selected catalog table")
        if self.fs.get_file_info(self.root).type != fs.FileType.NotFound:
            if not self.updating:
                raise FileExistsError(f"destination already exists: {self.root}")
            # Lock before reading the current metadata pointer. On S3 use a
            # dedicated prefix with one writer per recovery manifest.
            lock = None
            try:
                if not self.s3:
                    lock = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                old = restore_source(self, None)
                self.previous = {(e["schema"], e["table"]): e for e in old["tables"]}
                if old.get("large_objects", {}).get("layout") == "table":
                    self.previous_objects = old["large_objects"]
                if (old["format"] != "iceberg" or self.plan.keys() != self.previous.keys()
                        or any(("identifier" in e) != self.remote for e in old["tables"])
                        or (self.previous_objects and ("identifier" in self.previous_objects) != self.remote)):
                    raise ValueError("expected the same Iceberg tables and catalog as the previous export")
                yield self.root
            finally:
                if lock is not None:
                    os.close(lock)
            return
        if self.updating and not self.remote:
            raise ValueError("append and overwrite require an existing Iceberg export")
        if self.single:
            for name in self.scripts:
                path = self.script_path(name)
                if self.fs.get_file_info(path).type != fs.FileType.NotFound:
                    raise FileExistsError(f"destination already exists: {path}")
        if self.s3:
            yield self.root
            return

        parent = Path(self.root).parent
        parent.mkdir(parents=True, exist_ok=True)
        if self.single:
            with NamedTemporaryFile(dir=parent) as temp:
                self.created_scripts = []
                try:
                    yield temp.name
                    if self.sync:
                        os.fsync(temp.fileno())
                    os.link(temp.name, self.root)
                except BaseException:
                    for path in self.created_scripts:
                        os.unlink(path)
                    raise
        else:
            os.mkdir(self.root, mode=0o700)
            try:
                yield self.root
            except BaseException:
                shutil.rmtree(self.root)
                raise
        if self.sync:
            sync_path(parent)

    def open_sidecar(self, relative):
        path = self.script_path(relative) if self.single else self.root + "/" + relative
        if self.s3:
            return self.fs.open_output_stream(path)
        Path(path).parent.mkdir(parents=True, exist_ok=True)
        stream = os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb")
        if self.single:
            self.created_scripts.append(path)
        return stream

    def save_scripts(self):
        for name, script in self.scripts.items():
            with self.open_sidecar(name) as out:
                data = script.encode("utf-8")
                self.extras["sha256"][name] = sha256(data).hexdigest()
                out.write(data)
                if self.single and self.sync:
                    out.flush()
                    os.fsync(out.fileno())
        self.scripts.clear()

    def save_sidecar(self, name, source):
        # Updates must leave every file of the previous manifest intact.
        relative = f"{uuid4().hex}-{name}" if self.updating else name
        with self.open_sidecar(relative) as out:
            sink = DigestWriter(out)
            shutil.copyfileobj(source, sink, length=1024**2)
            self.extras["sha256"][relative] = sink.digest.hexdigest()
            size = out.tell()
        return {"file": relative, "size": size}

    def parquet(self, root, entry, base, schema, tables):
        writer = Writer(schema, self.opts, allow_missing=entry.get("layout") == "table" and bool(self.plan))
        if self.single:
            with self.fs.open_output_stream(root) as stream:
                writer.write(stream, tables, lambda: {"pg_dump": self.manifest([entry])})
            return
        limit = self.opts.target_file_size
        if limit:
            entry["files"] = []
        for i, groups in enumerate(file_groups(tables, limit)):
            relative = f"{base}/part-{i:05d}.parquet" if limit else base + ".parquet"
            path = root + "/" + relative
            if not self.s3:
                Path(path).parent.mkdir(parents=True, exist_ok=True)
            with self.fs.open_output_stream(path) as stream:
                sink = DigestWriter(stream)
                writer.write(sink, groups)
                self.extras["sha256"][relative] = sink.digest.hexdigest()
            if limit:
                entry["files"].append(relative)
            else:
                entry["file"] = relative

    def write_table(self, root, entry, base, schema, tables, cat, pending):
        if self.iceberg:
            from . import iceberg
            tx = iceberg.stage(self, cat, entry, base, schema, tables)
            if self.remote:
                pending.append((entry, tx))
            else:
                entry["metadata"] = tx.commit_transaction().metadata_location
        else:
            self.parquet(root, entry, base, schema, tables)

    def object_table(self, root, stream, pending):
        schema = large_objects.table_schema()
        entry = dict(layout="table", schema=large_objects.NAMESPACE, table=large_objects.TABLE,
                     rows=0, bytes=0, columns=schema.names)
        tables = large_objects.table_batches(stream, block, schema, entry)
        cat = None
        if self.iceberg:
            from . import iceberg
            cat = iceberg.catalog(self, self.opts)
        self.write_table(root, entry, large_objects.TABLE, schema, tables, cat, pending)
        self.extras["large_objects"] = entry

    def consume(self, stream, root):
        entries = []
        pending = []
        with stream:
            cat = None
            while header := block(stream):
                namespace, name, *columns = header.decode("utf-8").split("\0")
                if not columns:
                    raise ValueError(f"{namespace}.{name} has no exportable columns")
                fields = []
                for i, (column, pg_type) in enumerate(zip(columns[::2], columns[1::2]), 1):
                    metadata = {"postgresql.type": pg_type, "PARQUET:field_id": str(i)}
                    fields.append(pa.field(column, arrow_type(pg_type, self.iceberg), metadata=metadata))
                schema = pa.schema(fields)
                base = component(namespace) + "/" + component(name)
                entry = {"schema": namespace, "table": name, "rows": 0, "columns": schema.names}
                tables = counted_batches(stream, schema, entry)
                if self.iceberg and cat is None:
                    from . import iceberg
                    cat = iceberg.catalog(self, self.opts)
                self.write_table(root, entry, base, schema, tables, cat, pending)
                if self.opts.progress_json:
                    print_event({"event": "table", "relation": [namespace, name], "rows": entry["rows"]})
                entries.append(entry)
        return entries, pending

    def manifest(self, entries):
        lookup = {(e["schema"], e["table"]): e for e in entries}
        ordered = []
        for key, mapping in self.plan.items():
            ordered.append(dict(lookup.pop(key), **mapping))
        if lookup:
            raise ValueError("unexpected table in export")
        return json.dumps({"version": 5, **self.extras,
                           "format": "iceberg" if self.iceberg else "parquet",
                           "tables": ordered}, ensure_ascii=False) + "\n"

    def publish(self, entries):
        if self.single:
            return
        if self.sync:
            for folder, _, files in os.walk(self.root, topdown=False):
                for name in files:
                    sync_path(os.path.join(folder, name))
                sync_path(folder)
        manifest = self.manifest(entries)
        path = self.root + "/_pg_dump.json"
        if self.s3:
            with self.fs.open_output_stream(path) as out:
                out.write(manifest.encode("utf-8"))
        else:
            with NamedTemporaryFile(dir=self.root, mode="w", encoding="utf-8", delete=False) as out:
                out.write(manifest)
                if self.sync:
                    out.flush()
                    os.fsync(out.fileno())
            os.replace(out.name, path)
            if self.sync:
                sync_path(self.root)


def sync_path(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def counted_batches(stream, schema, entry):
    for batch in batches(stream, schema):
        entry["rows"] += batch.num_rows
        yield batch
    if not entry["rows"]:
        yield schema.empty_table()


def object_totals(item):
    if item is None:
        return None
    if "layout" not in item:
        return {"layout": "archive", "bytes": item["size"]}
    return {"layout": item["layout"], "count": item.get("count", item.get("rows")), "bytes": item["bytes"]}


def export(fmt, path, codec, level, count, sync, *args):
    split = next((i for i, arg in enumerate(args) if arg.startswith("--")), len(args))
    opts = options(fmt, codec, level, args[split:])
    streams = [os.fdopen(int(fd), "rb") for fd in args[:split]]
    output = Destination(path, fmt, int(count), sync == "sync", opts)
    output.restore_plan(block(streams[0]), int(count))
    with output.prepare() as root:
        output.save_scripts()
        pending = []
        if opts.globals:
            save_globals(output, streams[0], block)
        if opts.large_objects == "empty":
            if output.previous_objects:
                output.object_table(root, None, pending)
        elif opts.large_objects:
            with streams.pop() as archive:
                if opts.large_objects == "table":
                    output.object_table(root, archive, pending)
                elif opts.large_objects == "objects":
                    large_objects.save_objects(output, archive, block)
                else:
                    output.extras["large_objects"] = output.save_sidecar("large_objects.dump", archive)
        if not output.plan and "large_objects" not in output.extras and not opts.globals:
            # Distinguish intentional SQL-only backups from a lost table list.
            output.extras["schema_only"] = True
        if opts.progress_json:
            objects = object_totals(output.extras.get("large_objects"))
            if objects:
                print_event({"event": "large_objects", **objects})
        with ThreadPoolExecutor(max_workers=len(streams)) as pool:
            tasks = [pool.submit(output.consume, stream, root) for stream in streams]
            results = [task.result() for task in tasks]
        entries = [entry for group, _ in results for entry in group]
        if len(entries) != int(count):
            raise ValueError("incomplete set of exported tables")
        # Defer visible REST commits until every COPY worker has succeeded.
        for _, transactions in results:
            pending.extend(transactions)
        for entry, tx in pending:
            entry["metadata"] = tx.commit_transaction().metadata_location
        output.publish(entries)
    if opts.progress_json:
        print_event({"event": "complete", "format": fmt, "tables": len(entries),
                     "rows": sum(e["rows"] for e in entries), "large_objects": objects})


def restore_source(storage, target):
    """Load only the restore plan here. The data files are opened on demand."""
    path = storage.root
    if path.lower().endswith(".parquet"):
        if target:
            return {"format": "parquet", "tables": [{}]}
        footer = parquet.read_metadata(path, filesystem=storage.fs)
        encoded = (footer.metadata or {}).get(b"pg_dump")
        if not encoded:
            raise ValueError("standalone Parquet requires -t with an existing target table")
        manifest = json.loads(encoded)
    elif path.endswith(".metadata.json"):
        if not target:
            raise ValueError("standalone Iceberg metadata requires -t with an existing target table")
        return {"format": "iceberg", "tables": [{"metadata": storage.prefix + path}]}
    else:
        with storage.fs.open_input_file(path + "/_pg_dump.json") as f:
            manifest = json.load(f)
    if manifest["version"] not in (1, 2, 3, 4, 5) or manifest["format"] not in ("parquet", "iceberg"):
        raise ValueError("unsupported dump manifest")
    if manifest.get("schema_only") is True:
        if manifest["version"] != 5 or manifest["tables"] or "large_objects" in manifest:
            raise ValueError("invalid schema-only dump manifest")
    elif not manifest["tables"] and "large_objects" not in manifest and "globals" not in manifest:
        raise ValueError("empty dump manifest")
    if target and len(manifest["tables"]) != 1:
        raise ValueError("expected one table for -t")
    return manifest


def restore_scripts(storage, manifest, opts):
    """Resolve the SQL before changing any cluster or database objects."""
    if opts.table or opts.data_only:
        return None, {}, None
    if manifest["version"] < 5:
        # Older manifests included a SQL fragment and COPY for every table.
        loads = {i: (entry["sql"], entry["copy"]) for i, entry in enumerate(manifest["tables"])}
        return None, loads, manifest["post_sql"]

    pre = storage.read_script(manifest["pre_data"], "pre-data.sql")
    post = storage.read_script(manifest["post_data"], "post-data.sql")
    loads = {i: (storage.read_script(entry["before"], f"before-{i:05d}.sql"), None)
             for i, entry in enumerate(manifest["tables"]) if "before" in entry}
    return pre, loads, post


@contextmanager
def input_batches(storage, fmt, entry, opts, *, objects=False):
    if fmt == "iceberg":
        from .iceberg import scan_table
        with scan_table(storage, entry, opts) as reader:
            yield reader.schema, reader
        return

    if storage.root.lower().endswith(".parquet"):
        paths = [None]
    else:
        base = large_objects.TABLE if objects else component(entry["schema"]) + "/" + component(entry["table"])
        if "files" in entry:
            expected = [f"{base}/part-{i:05d}.parquet" for i in range(len(entry["files"]))]
            if not expected or entry["files"] != expected:
                raise ValueError("unexpected Parquet paths in manifest")
        else:
            expected = [base + ".parquet"]
            if entry["file"] != expected[0]:
                raise ValueError("unexpected Parquet path in manifest")
        paths = expected

    @contextmanager
    def open_part(relative):
        path = storage.root if relative is None else storage.root + "/" + relative
        with storage.fs.open_input_file(path) as source:
            if relative is not None:
                storage.check_file(relative, source)
            with parquet.ParquetFile(source, page_checksum_verification=True) as part:
                yield part

    def read_part(part):
        if not objects:
            yield from part.iter_batches(batch_size=65536)
            return
        # Read small objects together without coalescing large binary values
        # across row groups into a potentially multi-gigabyte batch.
        for i in range(part.num_row_groups):
            rows = 1024 if part.metadata.row_group(i).total_byte_size <= 8 * large_objects.CHUNK else 1
            yield from part.iter_batches(batch_size=rows, row_groups=[i])

    def read_files(first):
        yield from read_part(first)
        for path in paths[1:]:
            with open_part(path) as part:
                if not part.schema_arrow.equals(first.schema_arrow):
                    raise ValueError("Parquet file schemas differ")
                yield from read_part(part)

    with open_part(paths[0]) as first:
        yield first.schema_arrow, read_files(first)


def copy_batches(reader, schema):
    """Encode an Arrow batch at a time, preserving nulls and empty strings."""
    binary = [i for i, f in enumerate(schema)
              if pa.types.is_binary(f.type) or pa.types.is_large_binary(f.type)
              or pa.types.is_fixed_size_binary(f.type)]
    options = csv.WriteOptions(include_header=False)
    for batch in reader:
        for i in binary:
            values = [None if v is None else "\\x" + v.hex() for v in batch.column(i).to_pylist()]
            batch = batch.set_column(i, schema.names[i], pa.array(values, pa.string()))
        out = pa.BufferOutputStream()
        csv.write_csv(batch, out, write_options=options)
        yield batch.num_rows, memoryview(out.getvalue())


def load_table(cur, storage, fmt, entry, target, opts, encoder, command=None):
    with input_batches(storage, fmt, entry, opts) as (schema, reader):
        if "columns" in entry and schema.names != entry["columns"]:
            raise ValueError("data file columns differ from the dump manifest")
        if cur is None:
            rows = sum(batch.num_rows for batch in reader)
            if rows != entry["rows"]:
                raise ValueError(f"row count mismatch verifying {entry['table']}")
            return rows
        from psycopg import sql
        if command is None:
            destination = target or entry.get("target") or [entry["schema"], entry["table"]]
            relation = sql.Identifier(*destination)
            columns = sql.SQL(", ").join(map(sql.Identifier, schema.names))
            command = sql.SQL("COPY {} ({}) FROM STDIN WITH (FORMAT csv)").format(relation, columns)

        # Overlap reading and encoding the next batch with writing this one.
        # Only the calling thread touches the PostgreSQL transaction.
        batches = copy_batches(reader, schema)
        rows = 0
        with cur.copy(command) as copy:
            pending = encoder.submit(next, batches, None)
            while (pair := pending.result()) is not None:
                pending = encoder.submit(next, batches, None)
                try:
                    copy.write(pair[1])
                except BaseException:
                    # Finish reading before closing the underlying Arrow file.
                    pending.exception()
                    raise
                rows += pair[0]
        if rows != entry.get("rows", rows) or cur.rowcount != rows:
            raise ValueError(f"row count mismatch loading {entry.get('table', target)}")
        return rows


def restore_object_archive(cur, storage, item, executable):
    """Decode the native archive in a subprocess, executing batches on our connection."""
    def feed(source, pipe):
        with pipe:
            shutil.copyfileobj(source, pipe, length=1024**2)

    with storage.sidecar(item, "large_objects.dump") as source, subprocess.Popen(
            [executable, "--decode-large-objects"], stdin=subprocess.PIPE,
            stdout=subprocess.PIPE) as decoder, ThreadPoolExecutor(max_workers=1) as pool:
        pending = pool.submit(feed, source, decoder.stdin)
        try:
            while commands := block(decoder.stdout):
                sql = commands.decode("utf-8")
                if cur is not None:
                    cur.execute(sql, prepare=False)
            pending.result()
            if decoder.wait():
                raise ValueError("large object decoder failed")
        except BaseException:
            decoder.kill()
            raise


def restore(executable, args):
    parser = argparse.ArgumentParser(prog="pg_dump_parquet --restore", add_help=False,
                                     description="Restore a trusted export in one PostgreSQL transaction.")
    parser.add_argument("--help", "-?", action="help")
    parser.add_argument("-f", "--file", required=True, help="local path or s3://BUCKET/PREFIX")
    parser.add_argument("-d", "--dbname", required=True, help="target database or connection string")
    parser.add_argument("-h", "--host")
    parser.add_argument("-p", "--port")
    parser.add_argument("-U", "--username")
    parser.add_argument("-F", "--format", choices=["parquet", "iceberg"], help="verify input format")
    parser.add_argument("-a", "--data-only", action="store_true", help="skip saved SQL and append to existing tables")
    parser.add_argument("-t", "--table", help="load one file into an existing [schema.]table, ignoring saved SQL")
    objects = parser.add_mutually_exclusive_group()
    objects.add_argument("-b", "--large-objects", action="store_true", help="include large objects with -t")
    objects.add_argument("-B", "--no-large-objects", action="store_true", help="skip large objects")
    parser.add_argument("--globals-only", action="store_true", help="apply only saved roles and tablespaces")
    parser.add_argument("--prepare-transaction", metavar="GID", help="leave the database transaction prepared")
    parser.add_argument("--after-load-sql", metavar="PATH", help="execute a trusted SQL file before commit or prepare")
    restore_options(parser)
    progress_option(parser)
    catalog_options(parser)
    refs = parser.add_mutually_exclusive_group()
    refs.add_argument("--iceberg-branch", help="restore the named branch")
    refs.add_argument("--iceberg-tag", help="restore the named tag")
    refs.add_argument("--snapshot-id", type=int, help="snapshot for a standalone Iceberg metadata file")
    opts = parser.parse_args(args)
    import psycopg

    globals_requested = opts.include_globals or opts.include_roles or opts.include_tablespaces
    if opts.globals_only and (not globals_requested or opts.table or opts.after_load_sql):
        parser.error("--globals-only requires a globals selection and excludes table loads and hooks")
    if opts.prepare_transaction is not None:
        if globals_requested:
            parser.error("provision globals separately before preparing a restore")
        if not opts.prepare_transaction or len(opts.prepare_transaction.encode()) >= 200:
            parser.error("expected a transaction ID of 1 to 199 bytes")
    after = Path(opts.after_load_sql).read_text(encoding="utf-8") if opts.after_load_sql else None
    storage = Storage(opts.file)
    manifest = restore_source(storage, opts.table)
    validate_catalog(opts)
    if opts.iceberg_branch == "" or opts.iceberg_tag == "":
        parser.error("Iceberg reference names cannot be empty")
    if manifest["format"] != "iceberg" and (opts.iceberg_tag or opts.iceberg_branch or opts.iceberg_catalog):
        parser.error("Iceberg options require an Iceberg dump")
    if opts.format and opts.format != manifest["format"]:
        parser.error("input format does not match -F")
    if opts.snapshot_id is not None and not opts.file.endswith(".metadata.json"):
        parser.error("--snapshot-id requires a standalone Iceberg metadata file")
    scripts = restore_scripts(storage, manifest, opts)
    params = {"host": opts.host, "port": opts.port, "user": opts.username}
    if "=" in opts.dbname or opts.dbname.startswith(("postgres://", "postgresql://")):
        params["conninfo"] = opts.dbname
    else:
        params["dbname"] = opts.dbname
    with psycopg.connect(**params, client_encoding="UTF8") as conn:
        restore_globals(conn, storage, manifest, opts)
        if opts.globals_only:
            result = {"globals": True}
        else:
            if opts.prepare_transaction:
                conn.autocommit = True
                conn.execute("BEGIN")
            result = load_database(conn, storage, manifest, scripts, opts, executable,
                                   print_event if opts.progress_json else None)
            if after:
                conn.execute(after, prepare=False)
            if opts.prepare_transaction:
                from psycopg import sql
                conn.execute(sql.SQL("PREPARE TRANSACTION {}").format(sql.Literal(opts.prepare_transaction)))
                result["prepared"] = opts.prepare_transaction
    if opts.progress_json:
        print_event({"event": "complete", **result})


def open_backup(path, iceberg_catalog, catalog_uri, catalog_warehouse, catalog_namespace,
                *, data_only=False, table=None, large_objects=None):
    opts = argparse.Namespace(data_only=data_only, table=table, large_objects=large_objects,
                              no_large_objects=large_objects is False, iceberg_catalog=iceberg_catalog,
                              catalog_uri=catalog_uri, catalog_warehouse=catalog_warehouse,
                              catalog_namespace=catalog_namespace, iceberg_branch=None,
                              iceberg_tag=None, snapshot_id=None)
    validate_catalog(opts)
    storage = Storage(path)
    manifest = restore_source(storage, table)
    if iceberg_catalog and manifest["format"] != "iceberg":
        raise ValueError("Iceberg options require an Iceberg dump")
    return storage, manifest, opts


def restore_into(conn, path, *, data_only=False, table=None, large_objects=None, progress=None,
                 iceberg_catalog=None, catalog_uri=None, catalog_warehouse=None, catalog_namespace=None):
    """Load a trusted backup on a caller-owned Psycopg 3 connection.

    The caller owns transaction completion, including rollback on any exception.
    Globals are never applied. Use a dedicated UTF-8 session for the saved SQL.
    The optional progress callback receives one dictionary per completed step.
    """
    from psycopg.pq import TransactionStatus

    status = conn.info.transaction_status
    if status != TransactionStatus.INTRANS and not (status == TransactionStatus.IDLE and not conn.autocommit):
        raise ValueError("restore requires an active transaction or an idle non-autocommit connection")
    if conn.info.encoding != "utf-8":
        raise ValueError("restore requires UTF8 client encoding")
    if large_objects is not None and not isinstance(large_objects, bool):
        raise ValueError("large_objects must be True, False or None")
    if table is not None and (not isinstance(table, str) or not table.strip()):
        raise ValueError("expected a nonempty target table name")
    storage, manifest, opts = open_backup(path, iceberg_catalog, catalog_uri, catalog_warehouse,
                                          catalog_namespace, data_only=data_only, table=table,
                                          large_objects=large_objects)
    scripts = restore_scripts(storage, manifest, opts)
    executable = Path(__file__).resolve().parents[1] / "pg_dump_parquet"
    return load_database(conn, storage, manifest, scripts, opts, executable, progress)


def load_database(conn, storage, manifest, scripts, opts, executable, progress):
    from psycopg.rows import tuple_row

    with conn.cursor(row_factory=tuple_row) as cur:
        cur.execute("SET LOCAL TIME ZONE 'UTC'; SET LOCAL DateStyle = ISO")
        target = None
        if opts.table:
            cur.execute("SELECT pg_catalog.parse_ident(%s)", [opts.table])
            target, = cur.fetchone()
        return process_database(cur, storage, manifest, scripts, opts, executable, progress, target)


def process_database(cur, storage, manifest, scripts, opts, executable, progress, target=None):
    """Share file readers, row checks and reporting. A missing cursor means verification only."""
    pre, loads, post = scripts
    fmt = manifest["format"]
    result = {"format": fmt, "tables": 0, "rows": 0, "large_objects": None}
    if "large_objects" in manifest and not opts.no_large_objects and (not target or opts.large_objects):
        item = manifest["large_objects"]
        layout = item.get("layout", "archive")
        if layout == "archive":
            restore_object_archive(cur, storage, item, executable)
            objects = {"layout": layout, "bytes": item["size"]}
        elif layout == "objects":
            objects = large_objects.restore_objects(cur, storage, item)
        elif layout == "table":
            with input_batches(storage, fmt, item, opts, objects=True) as (schema, reader):
                objects = large_objects.restore_table(cur, item, schema, reader)
        else:
            raise ValueError("unsupported large object layout")
        result["large_objects"] = objects
        if progress:
            progress({"event": "large_objects", **objects})
    if cur is not None and pre:
        cur.execute(pre, prepare=False)
    with ThreadPoolExecutor(max_workers=1) as encoder:
        for i, entry in enumerate(manifest["tables"]):
            before, command = loads.get(i, (None, None))
            if cur is not None and before:
                cur.execute(before, prepare=False)
            rows = load_table(cur, storage, fmt, entry, target, opts, encoder, command)
            result["tables"] += 1
            result["rows"] += rows
            if progress:
                relation = target or entry.get("target") or [entry["schema"], entry["table"]]
                progress({"event": "table", "relation": relation, "rows": rows})
    if cur is not None and post:
        cur.execute(post, prepare=False)
    return result
