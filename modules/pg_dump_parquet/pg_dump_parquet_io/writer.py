# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Shared Parquet encoding and bounded file/row group buffering."""
import argparse
from hashlib import sha256
from itertools import groupby
import re
from urllib.parse import urlsplit

import pyarrow as pa
from pyarrow import parquet


def size(value):
    match = re.fullmatch(r"([1-9][0-9]*)\s*(?:([kmg])(?:i?b)?|b)?", value, re.I)
    if not match:
        raise argparse.ArgumentTypeError("expected a positive size in bytes, KB, MB or GB")
    return int(match[1]) * 1024 ** " kmg".index((match[2] or " ").lower())


def catalog_options(parser):
    parser.add_argument("--iceberg-catalog", choices=("local", "rest", "lakekeeper"))
    parser.add_argument("--catalog-uri")
    parser.add_argument("--catalog-warehouse")
    parser.add_argument("--catalog-namespace")


def validate_catalog(opts):
    if opts.iceberg_catalog not in (None, "local", "rest", "lakekeeper"):
        raise ValueError("unknown Iceberg catalog type")
    if "" in (opts.catalog_namespace, opts.catalog_warehouse, opts.catalog_uri):
        raise ValueError("catalog parameters cannot be empty")
    if opts.iceberg_catalog in ("rest", "lakekeeper"):
        url = urlsplit(opts.catalog_uri or "")
        if (url.scheme not in ("http", "https") or not url.hostname or url.username is not None
                or url.query or url.fragment):
            raise ValueError("REST catalogs require --catalog-uri with an HTTP(S) base URL without credentials")
    elif opts.catalog_uri or opts.catalog_warehouse or opts.catalog_namespace:
        raise ValueError("catalog parameters require --iceberg-catalog=rest or lakekeeper")


def options(fmt, codec, level, args):
    parser = argparse.ArgumentParser(prog="pg_dump_parquet", add_help=False, allow_abbrev=False)
    parser.add_argument("--progress-json", action="store_true")
    parser.add_argument("--globals", choices=("all", "roles", "tablespaces"))
    parser.add_argument("--large-objects", choices=("table", "archive", "objects", "empty"))
    parser.add_argument("--parquet-codec")
    parser.add_argument("--parquet-row-group-size", type=size)
    parser.add_argument("--parquet-page-size", type=size)
    parser.add_argument("--parquet-dictionary", choices=("on", "off"), default="off")
    parser.add_argument("--parquet-bloom-filter", action="append", default=[])
    parser.add_argument("--target-file-size", type=size)
    if fmt == "iceberg":
        parser.add_argument("--partition-by")
        parser.add_argument("--sort-by")
        parser.add_argument("--iceberg-version", choices=("1", "2"))
        parser.add_argument("--iceberg-branch", default="main")
        parser.add_argument("--iceberg-tag")
        parser.add_argument("--write-mode", choices=("create", "append", "overwrite"), default="create")
        parser.add_argument("--iceberg-property", action="append", default=[])
        catalog_options(parser)

    opts = parser.parse_args(args)
    opts.compression = {"compression": codec}
    if opts.parquet_codec:
        codec, sep, detail = opts.parquet_codec.partition(":")
        opts.compression = {"compression": codec}
        if sep:
            if codec != "brotli" or not detail.isdecimal() or int(detail) > 11:
                parser.error("use snappy without a level or brotli with level 0 through 11")
            opts.compression["compression_level"] = int(detail)
    elif codec == "zstd" or (codec == "gzip" and int(level) > 0):
        opts.compression["compression_level"] = int(level)
    if fmt == "iceberg":
        validate_catalog(opts)
        if not opts.iceberg_branch or opts.iceberg_tag in ("", "main", opts.iceberg_branch):
            parser.error("Iceberg branches and tags require distinct nonempty names")
        opts.properties = {}
        for item in opts.iceberg_property:
            key, sep, value = item.partition("=")
            if not sep or not key.strip() or key == "format-version":
                parser.error("use --iceberg-property=KEY=VALUE and --iceberg-version for format-version")
            opts.properties[key] = value
    return opts


def slices(tables, limit):
    """Number Arrow slices by cumulative size, allowing one oversized row."""
    index = used = 0
    for table in tables:
        if not table.num_rows:
            yield index, table
        if used and table.slice(0, 1).nbytes > limit - used:
            # An indivisible large value can exceed the target by itself.
            index += 1
            used = 0
        while table.num_rows:
            n = max(1, (limit - used) * table.num_rows // max(1, table.nbytes))
            part = table.slice(0, min(n, table.num_rows))
            used += part.nbytes
            table = table.slice(part.num_rows)
            yield index, part
            if used >= limit or table.num_rows:
                index += 1
                used = 0


def file_groups(tables, limit):
    """Stream to the next file without holding a file's worth of rows."""
    if not limit:
        yield tables
        return
    for _, parts in groupby(slices(tables, limit), key=lambda pair: pair[0]):
        yield (part for _, part in parts)


def sized(tables, limit):
    """Collect only where a complete group is needed for encoding or sorting."""
    if not limit:
        yield from tables
        return
    for parts in file_groups(tables, limit):
        yield pa.concat_tables(list(parts))


class DigestWriter:
    """Hash sequential writes as they reach local or remote storage."""
    def __init__(self, stream):
        self.stream = stream
        self.digest = sha256()

    @property
    def closed(self):
        return self.stream.closed

    def tell(self):
        return self.stream.tell()

    def write(self, data):
        self.digest.update(data)
        return self.stream.write(data)


class Writer:
    def __init__(self, schema, opts, ordering=(), *, allow_missing=False):
        self.schema = schema
        self.group_size = opts.parquet_row_group_size
        self.ordering = ordering
        dictionary = opts.parquet_dictionary == "on"
        self.kwargs = dict(opts.compression, use_dictionary=dictionary, write_page_checksum=True)
        if not dictionary:
            # Delta encoding handles serial keys without building large dictionaries.
            self.kwargs["column_encoding"] = {
                f.name: "DELTA_BINARY_PACKED" for f in schema
                if pa.types.is_integer(f.type) or pa.types.is_temporal(f.type)}
        if opts.parquet_page_size:
            self.kwargs["data_page_size"] = opts.parquet_page_size
        if opts.parquet_bloom_filter:
            columns = {c.strip() for names in opts.parquet_bloom_filter for c in names.split(",")}
            unknown = columns.difference(schema.names)
            if unknown and not allow_missing:
                raise ValueError(f"unknown Bloom filter columns: {sorted(unknown)}")
            columns -= unknown
            if any(pa.types.is_boolean(schema.field(c).type) for c in columns):
                raise ValueError("Parquet Bloom filters do not support boolean columns")
            self.kwargs["bloom_filter_options"] = {c: {"ndv": 65536, "fpp": 0.01} for c in columns}
        if ordering:
            self.kwargs["sorting_columns"] = parquet.SortingColumn.from_ordering(
                schema, ordering, null_placement="at_end")

    def write(self, output, tables, footer=None):
        with parquet.ParquetWriter(output, self.schema, **self.kwargs) as writer:
            for group in sized(tables, self.group_size):
                if group.num_rows:
                    writer.write_table(group, row_group_size=group.num_rows)
            if footer:
                writer.add_key_value_metadata(footer())
        return writer.writer.metadata
