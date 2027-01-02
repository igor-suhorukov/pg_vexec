# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Stage Iceberg snapshots over the same streamed Parquet writer as plain files."""
import os
import re
from uuid import uuid4

from pyiceberg.catalog.memory import InMemoryCatalog
from pyiceberg.exceptions import NoSuchTableError
from pyiceberg.io.pyarrow import (
    _determine_partitions, compute_statistics_plan, data_file_statistics_from_parquet_metadata,
    parquet_path_to_id_mapping, pyarrow_to_schema,
)
from pyiceberg.manifest import DataFile, DataFileContent, FileFormat
from pyiceberg.partitioning import PartitionField, PartitionSpec
from pyiceberg.table import StaticTable
from pyiceberg.table.refs import SnapshotRefType
from pyiceberg.table.sorting import NullOrder, SortDirection, SortField, SortOrder, UNSORTED_SORT_ORDER
from pyiceberg.table.update.snapshot import ManageSnapshots
from pyiceberg.transforms import (
    BucketTransform, DayTransform, HourTransform, IdentityTransform,
    MonthTransform, TruncateTransform, YearTransform,
)
from pyiceberg.typedef import Record

from .writer import DigestWriter, Writer, file_groups, sized


def catalog(storage, opts):
    if opts.iceberg_catalog in ("rest", "lakekeeper"):
        from pyiceberg.catalog.rest import RestCatalog
        props = dict(storage.properties, uri=opts.catalog_uri.rstrip("/"))
        if opts.catalog_warehouse:
            props["warehouse"] = opts.catalog_warehouse
        for key in ("token", "credential", "oauth2-server-uri", "scope"):
            value = os.getenv("PG_DUMP_PARQUET_CATALOG_" + key.upper().replace("-", "_"))
            if value:
                props[key] = value
        return RestCatalog("dump", **props)

    local = InMemoryCatalog("dump", warehouse=storage.prefix + storage.root, **storage.properties)
    local.create_namespace("export")
    return local


def partition_spec(schema, expression, allow_missing=False):
    transforms = {"identity": IdentityTransform, "year": YearTransform, "month": MonthTransform,
                  "day": DayTransform, "hour": HourTransform, "bucket": BucketTransform,
                  "truncate": TruncateTransform}
    fields = []
    for item in re.split(r",(?![^()]*\))", expression):
        match = re.fullmatch(r"([a-zA-Z]+)\(\s*(?:([1-9][0-9]*)\s*,\s*)?([^(),]+)\)", item.strip())
        kind, width, name = match.groups() if match else ("identity", None, item)
        kind = kind.lower()
        if kind in ("years", "months", "days", "hours"):
            kind = kind[:-1]
        if kind not in transforms or bool(width) != (kind in ("bucket", "truncate")):
            raise ValueError(f"invalid partition transform: {item}")
        transform = transforms[kind](int(width)) if width else transforms[kind]()
        if allow_missing and name.strip() not in schema.column_names:
            continue
        source = schema.find_field(name.strip())
        if not transform.can_transform(source.field_type):
            raise ValueError(f"cannot partition {source.field_type} by {kind}")
        field_name = source.name if kind == "identity" else f"{source.name}_{kind}"
        if any(f.name == field_name for f in fields):
            raise ValueError(f"duplicate partition field: {field_name}")
        fields.append(PartitionField(source_id=source.field_id, field_id=1000 + len(fields),
                                     name=field_name, transform=transform))
    return PartitionSpec(*fields) if fields else None


def sort_order(schema, expression, allow_missing=False):
    fields = []
    for item in expression.split(","):
        name, direction = re.fullmatch(r"(.*?)(?:\s+(asc|desc))?", item.strip(), re.I).groups()
        if allow_missing and name not in schema.column_names:
            continue
        source = schema.find_field(name)
        fields.append(SortField(source_id=source.field_id, transform=IdentityTransform(),
                                direction=SortDirection((direction or "asc").lower()),
                                null_order=NullOrder.NULLS_LAST))
    return SortOrder(*fields, order_id=1) if fields else None


def files(tables, metadata, ordering, limit):
    """Keep memory bounded even when sorting or partitioning a large table."""
    spec = metadata.spec()
    if spec.is_unpartitioned() and not ordering:
        for group in file_groups(tables, limit):
            yield None, group
        return
    for chunk in sized(tables, limit or 128 * 1024**2):
        if spec.is_unpartitioned():
            yield None, [chunk.sort_by(ordering)]
        else:
            for part in _determine_partitions(spec, metadata.schema(), chunk):
                data = part.arrow_table_partition
                yield part.partition_key, [data.sort_by(ordering) if ordering else data]


def begin(storage, cat, entry, base, schema, allow_missing):
    opts = storage.opts
    spec = partition_spec(schema, opts.partition_by, allow_missing) if opts.partition_by is not None else None
    order = sort_order(schema, opts.sort_by, allow_missing) if opts.sort_by is not None else None
    objects = entry.get("layout") == "table"
    previous = storage.previous_objects if objects else storage.previous.get((entry["schema"], entry["table"]))
    location = None
    if storage.remote:
        identifier = (opts.catalog_namespace or entry["schema"], entry["table"])
        if objects and previous and tuple(previous["identifier"]) != identifier:
            raise ValueError("large object catalog identifier differs from the recovery manifest")
        entry["identifier"] = identifier
    else:
        identifier = ("export", base)
        location = storage.prefix + storage.root + "/" + base

    # A catalog update can have a new manifest path. Reuse the catalog's
    # object table, or create it if this is the first export with objects.
    table = None
    if storage.remote and storage.updating:
        try:
            table = cat.load_table(identifier)
        except NoSuchTableError:
            if not objects or previous:
                raise
    if opts.write_mode == "create" or (objects and not previous and table is None):
        if storage.remote:
            cat.create_namespace_if_not_exists(identifier[:-1])
        return cat.create_table_transaction(
            identifier, schema=schema, location=location, partition_spec=spec or PartitionSpec(),
            sort_order=order or UNSORTED_SORT_ORDER,
            properties={**opts.properties, "format-version": opts.iceberg_version or "2"})

    if storage.remote:
        if previous and str(table.metadata.table_uuid) != previous["uuid"]:
            raise ValueError("catalog table differs from the recovery manifest")
    else:
        table = cat.register_table(identifier, previous["metadata"])
        if table.location() != location:
            raise ValueError("Iceberg table location differs from the dump destination")
    if table.metadata.format_version not in (1, 2):
        raise ValueError("only Iceberg v1 and v2 tables are writable")
    if schema.fields != table.schema().fields:
        raise ValueError(f"incompatible Iceberg schema for {identifier}")
    if (opts.iceberg_version and int(opts.iceberg_version) != table.metadata.format_version
            or spec is not None and spec != table.spec()
            or order is not None and order != table.sort_order()):
        raise ValueError("Iceberg layout or version differs from the existing table")
    tx = table.transaction()
    if opts.properties:
        tx.set_properties(opts.properties)
    return tx


def stage(storage, cat, entry, base, schema, tables):
    opts = storage.opts
    objects = entry.get("layout") == "table"
    allow_missing = objects and bool(storage.plan)
    tx = begin(storage, cat, entry, base, pyarrow_to_schema(schema), allow_missing)
    table = tx._table
    metadata = tx.table_metadata
    branch, tag = opts.iceberg_branch, opts.iceberg_tag
    ref = metadata.refs.get(branch)
    if tag in metadata.refs or ref and ref.snapshot_ref_type != SnapshotRefType.BRANCH:
        raise ValueError("Iceberg tag already exists or branch names a tag")
    if branch not in metadata.refs and metadata.current_snapshot():
        ManageSnapshots(tx).create_branch(metadata.current_snapshot_id, branch).commit()
    # Bootstrap new tables on main, then point a requested branch at that snapshot.
    target = branch if metadata.current_snapshot() else "main"
    previous = tx.table_metadata.snapshot_by_name(target)
    ordering = []
    for field in metadata.sort_order().fields:
        if not isinstance(field.transform, IdentityTransform) or field.null_order != NullOrder.NULLS_LAST:
            raise ValueError("only identity sorting with NULLS LAST is supported")
        ordering.append((metadata.schema().find_field(field.source_id).name,
                         "ascending" if field.direction == SortDirection.ASC else "descending"))
    writer = Writer(schema, opts, ordering, allow_missing=allow_missing)
    stats = compute_statistics_plan(metadata.schema(), metadata.properties)
    mapping = parquet_path_to_id_mapping(metadata.schema())
    locations = table.location_provider()
    snapshots = tx.update_snapshot(branch=target)
    # Large objects form a complete OID map, even when appending ordinary rows.
    overwrite = opts.write_mode == "overwrite" or (objects and previous is not None)
    update = snapshots.overwrite() if overwrite else snapshots.fast_append()
    if overwrite and previous:
        for manifest in previous.manifests(table.io):
            for old in manifest.fetch_manifest_entry(table.io, discard_deleted=True):
                update.delete_data_file(old.data_file)

    first_path = None
    for index, (key, groups) in enumerate(files(tables, metadata, ordering, opts.target_file_size)):
        path = locations.new_data_location(f"{uuid4()}.parquet", partition_key=key)
        output = table.io.new_output(path)
        with output.create() as stream:
            sink = DigestWriter(stream)
            footer = writer.write(sink, groups)
            storage.extras["sha256"][path] = sink.digest.hexdigest()
            length = stream.tell()
        statistics = data_file_statistics_from_parquet_metadata(
            parquet_metadata=footer, stats_columns=stats, parquet_column_mapping=mapping)
        update.append_data_file(DataFile.from_args(
            content=DataFileContent.DATA, file_path=path, file_format=FileFormat.PARQUET,
            partition=key.partition if key else Record(), file_size_in_bytes=length,
            sort_order_id=metadata.default_sort_order_id, spec_id=metadata.default_spec_id,
            equality_ids=None, key_metadata=None, **statistics.to_serialized_dict()))
        first_path = path if index == 0 else None
    update.commit()
    snapshot = tx.table_metadata.snapshot_by_name(target)
    if branch != target:
        ManageSnapshots(tx).create_branch(snapshot.snapshot_id, branch).commit()
    if tag:
        ManageSnapshots(tx).create_tag(snapshot.snapshot_id, tag).commit()
    entry.update(snapshot_id=snapshot.snapshot_id, uuid=str(metadata.table_uuid), branch=branch)
    if first_path and (objects or opts.write_mode != "append"):
        entry["file"] = first_path.removeprefix(storage.prefix + storage.root + "/")
    if opts.write_mode == "append" and previous and not objects:
        entry["rows"] += int(previous.summary["total-records"])
    return tx


def scan_table(storage, entry, opts):
    if opts.iceberg_catalog in ("rest", "lakekeeper"):
        if "identifier" not in entry:
            raise ValueError("catalog recovery requires a REST catalog dump")
        if opts.catalog_namespace and entry["identifier"][0] != opts.catalog_namespace:
            raise ValueError("catalog namespace differs from the recovery manifest")
        if not hasattr(storage, "catalog"):
            storage.catalog = catalog(storage, opts)
        table = storage.catalog.load_table(tuple(entry["identifier"]))
    else:
        table = StaticTable.from_metadata(entry["metadata"], properties=storage.properties)
    if "uuid" in entry and str(table.metadata.table_uuid) != entry["uuid"]:
        raise ValueError("Iceberg table differs from the recovery manifest")
    snapshot = opts.snapshot_id if opts.snapshot_id is not None else entry.get("snapshot_id")
    name = opts.iceberg_branch or opts.iceberg_tag
    if name:
        ref = table.metadata.refs.get(name)
        kind = SnapshotRefType.BRANCH if opts.iceberg_branch else SnapshotRefType.TAG
        if not ref or ref.snapshot_ref_type != kind:
            raise ValueError(f"unknown Iceberg {kind.value}: {name}")
        snapshot = ref.snapshot_id
        if snapshot != entry.get("snapshot_id"):
            entry.pop("rows", None)
            entry.pop("bytes", None)
            selected = table.snapshot_by_id(snapshot)
            if selected and selected.summary and selected.summary.get("total-records") is not None:
                entry["rows"] = int(selected.summary["total-records"])
    if snapshot is not None and not table.snapshot_by_id(snapshot):
        raise ValueError(f"unknown Iceberg snapshot: {snapshot}")
    scan = table.scan(snapshot_id=snapshot)
    if storage.checksums is not None:
        # plan_files() skips zero-row files. Walk the pinned manifests so
        # those files are verified too. Appends can also include older files
        # without a saved digest, which are read by the scan below.
        for manifest in table.snapshot_by_id(snapshot).manifests(table.io):
            for record in manifest.fetch_manifest_entry(table.io, discard_deleted=True):
                path = record.data_file.file_path
                if path in storage.checksums:
                    with table.io.new_input(path).open() as source:
                        storage.check_file(path, source)
    return scan.to_arrow_batch_reader()
