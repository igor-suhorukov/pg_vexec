# SPDX-License-Identifier: Apache-2.0
"""Build local snapshots using the Spark fixture's actual Avro schemas."""
import gzip
import json
from pathlib import Path
import struct
import sys
import zlib

import pyarrow as pa
import pyarrow.parquet as pq

spark = Path(__file__).parent / "pg_lake/test_types/metadata"
root = Path(sys.argv[1]).resolve() / "iceberg"
meta = root / "metadata"
meta.mkdir(parents=True, exist_ok=True)
(root / "data").mkdir(exist_ok=True)


def integer(value):
    n = (value << 1) ^ (value >> 63)
    out = bytearray()
    while n >= 128:
        out.append(128 | (n & 127))
        n >>= 7
    out.append(n)
    return bytes(out)


def blob(data):
    if isinstance(data, str):
        data = data.encode()
    return integer(len(data)) + data


def container(schema_file, rows, codec="null", partition=False):
    # The first JSON object after avro.schema is Spark's writer schema.
    raw = schema_file.read_bytes().split(b"avro.schema", 1)[1]
    schema, _ = json.JSONDecoder().raw_decode(raw[raw.index(b"{"):].decode(errors="replace"))
    if partition:
        data = next(f["type"] for f in schema["fields"] if f["field-id"] == 2)
        parts = next(f["type"] for f in data["fields"] if f["field-id"] == 102)
        parts["fields"].append({"name": "part_day", "field-id": 1000, "type": ["null", "int"]})
    sync = b"iceberg-test-ocf"
    header = (b"Obj\x01" + integer(2) + blob("avro.schema") + blob(json.dumps(schema))
              + blob("avro.codec") + blob(codec) + integer(0) + sync)
    data = b"".join(rows)
    if codec == "deflate":
        data = zlib.compress(data)[2:-4]
    elif codec == "zstandard":
        data = pa.compress(data, codec="zstd").to_pybytes()
    elif codec == "snappy":
        data = pa.compress(data, codec="snappy").to_pybytes() + struct.pack(">I", zlib.crc32(data))
    return header + integer(len(rows)) + blob(data) + sync


def field(name, typ, field_id):
    return pa.field(name, typ, metadata={"PARQUET:field_id": str(field_id)})


def entry(index, status=1, path=None, content=0, fmt="PARQUET", metrics=True, sequence=None, partition=False):
    low = (index - 1) * rows
    high = low + rows - 1
    day = 19000 + index
    prefix = "byday" if partition else "part"
    local = root / "data" / f"{prefix}-{index}.parquet"
    if not local.exists():
        # Reuse the logical name for a different ID, and add a nullable column.
        schema = [field("k", pa.int32(), 1), field("old_key", pa.int64(), 9),
                  field("d", pa.date32(), 6)]
        arrays = [[-1000000] * rows, range(low, high + 1), [day] * rows]
        if index:
            schema.append(field("label", pa.string(), 2))
            arrays.append([f"row-{index}"] * rows)
        pq.write_table(pa.Table.from_arrays(arrays, schema=pa.schema(schema)), local,
                       row_group_size=1024, compression="zstd")

    def bounds(value):
        if not metrics:
            return integer(0)
        return (integer(1) + integer(2) + integer(9) + blob(struct.pack("<q", value))
                + integer(6) + blob(struct.pack("<i", day)) + integer(0))

    # Spark manifest_entry, with an empty partition and optional metrics.
    return (integer(status) + integer(1) + integer(100)
            + (integer(0) if sequence is None else integer(1) + integer(sequence))
            + integer(0) + integer(content)
            + blob(path or local.as_uri()) + blob(fmt)
            + (integer(1) + integer(day) if partition else b"") + integer(rows)
            + integer(local.stat().st_size) + b"\x00" * 4 + bounds(low) + bounds(high)
            + b"\x00" * 4)


def snapshot(name, entries, snapshot_id=200, codec="null", deletes=False, corrupt=False, delete_entries=None, partition=False):
    listing = meta / f"snap-{name}.avro"
    records = []
    for i in range(0, len(entries), 4):
        part = entries[i:i + 4]
        manifest = meta / (f"{name}.avro" if not i else f"{name}-{i}.avro")
        data = container(next(spark.glob("*-m0.avro")), part, codec, partition)
        if corrupt:
            # pg_lake_iceberg/tests/pytests/test_avro_block_header.py
            data += integer(1) + integer(-53)
        manifest.write_bytes(data)
        records.append(blob(manifest.as_uri()) + integer(len(data)) + integer(0) + integer(int(deletes))
                       + integer(2) + integer(1) + integer(snapshot_id)
                       + integer(len(part)) + integer(0) * 5 + integer(0))
    if partition:
        # A deleted-only manifest with a valid descriptor. No live files
        # depend on the (deliberately unavailable) manifest body.
        records.append(blob((meta / "retired.avro").as_uri()) + integer(100) + integer(0) * 2
                       + integer(2) + integer(1) + integer(snapshot_id)
                       + integer(0) * 2 + integer(1) + integer(0) * 4)
    if delete_entries:
        path = meta / f"{name}-deletes.avro"
        data = container(next(spark.glob("*-m0.avro")), delete_entries, "snappy")
        path.write_bytes(data)
        records.append(blob(path.as_uri()) + integer(len(data)) + integer(0) + integer(1)
                       + integer(3) + integer(2) + integer(snapshot_id)
                       + integer(len(delete_entries)) + integer(0) * 6)
    listing.write_bytes(container(next(spark.glob("snap-*.avro")), records, "deflate"))
    return {"snapshot-id": snapshot_id, "schema-id": 0, "manifest-list": listing.as_uri()}


def write(name, snapshots, version=2):
    table = json.loads(next(spark.glob("00001*.json")).read_text())
    if name == "byday":
        table["last-partition-id"] = 1000
        table["partition-specs"] = [{"spec-id": 0, "fields": [
            {"field-id": 1000, "source-id": 6, "name": "part_day", "transform": "day"}]}]
    table["location"] = root.as_uri()
    table["format-version"] = version
    table["current-snapshot-id"] = snapshots[-1]["snapshot-id"] if snapshots else -1
    table["snapshots"] = snapshots
    table["schemas"][0]["fields"] = [
        {"id": fid, "name": name, "type": typ, "required": False}
        for fid, name, typ in [(9, "k", "long"), (2, "label", "string"), (6, "d", "date")]
    ]
    for key in ("snapshot-log", "metadata-log", "refs"):
        table.pop(key)
    (meta / f"{name}.metadata.json").write_text(json.dumps(table))


rows = 4096
count = int(sys.argv[2]) if len(sys.argv) > 2 else 8
old = snapshot("old", [entry(0)], 100, "snappy")
current = snapshot("current", [entry(0, 0)] + [entry(i) for i in range(1, count)]
                   + [entry(count, 2)], codec="zstandard")
write("table", [old, current])
refs = json.loads((meta / "table.metadata.json").read_text())
refs["refs"] = {"release": {"type": "tag", "snapshot-id": 100},
                "review": {"type": "branch", "snapshot-id": 100}}
refs["current-schema-id"] = 1
schema = json.loads(json.dumps(refs["schemas"][0]))
schema["schema-id"] = 1
schema["fields"][0]["name"] = "new_key"
refs["schemas"].append(schema)
(meta / "refs.metadata.json").write_text(json.dumps(refs))
write("byday", [snapshot("byday", [entry(i, metrics=False, partition=True) for i in range(count)],
                         partition=True)])
write("empty", [])
write("legacy", [{"snapshot-id": 100, "manifests": [(meta / "old.avro").as_uri()]}], 1)
write("unknown", [snapshot("unknown", [entry(0, metrics=False)])])
write("deletes", [snapshot("deletes", [entry(0, content=2)], deletes=True)])
write("equality", [snapshot("equality", [entry(0, content=2)])])
write("outside", [snapshot("outside", [entry(0, path=(root.parent / "outside.parquet").as_uri())])])
write("corrupt", [snapshot("corrupt", [entry(0)], corrupt=True)])
write("orc", [snapshot("orc", [entry(0, fmt="ORC")])])
write("future", [current], 3)
# A stale Hadoop hint must advance to v2 without considering UUID-named
# metadata or the unrelated files under data/.
write("v1", [old])
write("latest", [old, current])
# Both Hadoop naming conventions, plus a damaged stream and an unnamed gzip.
(meta / "v2.gz.metadata.json").write_bytes(gzip.compress((meta / "v1.metadata.json").read_bytes()))
(meta / "v3.metadata.json.gz").write_bytes(gzip.compress((meta / "latest.metadata.json").read_bytes()))
gz = gzip.compress((meta / "empty.metadata.json").read_bytes())
(meta / "compressed.metadata.json").write_bytes(gz)
(meta / "truncated.metadata.json").write_bytes(gz[:-1])
(meta / "trailing.metadata.json").write_bytes(gz + b"junk")
(meta / "version-hint.text").write_text("1\n")


# Adapted from pg_lake's test_iceberg_equality_delete.py. The physical
# order and names of the keys are independent of the manifest's ID order.
def delete_file(name, content, arrays, fields, ids=(), sequence=3):
    path = root / "data" / f"{name}.parquet"
    pq.write_table(pa.Table.from_arrays(arrays, schema=pa.schema(fields)), path)
    keys = (integer(1) + integer(len(ids)) + b"".join(map(integer, ids))
            + integer(0)) if ids else integer(0)
    return (integer(1) + integer(1) + integer(200) + integer(1) + integer(sequence)
            + integer(0) + integer(content) + blob(path.as_uri()) + blob("PARQUET")
            + integer(len(arrays[0])) + integer(path.stat().st_size)
            + integer(0) * 8 + keys + integer(0))


uri = (root / "data/part-1.parquet").as_uri()
positions = delete_file("positions", 1, [[uri] * 3, [7, 7, 1030]],
                        [field("file_path", pa.string(), 2147483546),
                         field("pos", pa.int64(), 2147483545)], sequence=2)
equality = delete_file("keys", 2,
                       [[7, 42, 4096, -4096, 8], ["row-1", "row-1", "row-2", None, "other"]],
                       [field("x", pa.int64(), 9), field("y", pa.string(), 2)], (2, 9))
write("mixed", [snapshot("mixed", [entry(0), entry(1), entry(2, sequence=3)],
                         delete_entries=[positions, equality])])

# Compound partition spec with nonsequential source IDs and optional fields.
partitioned = json.loads((meta / "empty.metadata.json").read_text())
partitioned["partition-specs"] = [{"spec-id": 1, "fields": [
    {"name": "d_month", "transform": "month", "field-id": 1000, "source-id": 6},
    {"name": "k_bucket", "transform": "bucket[4]", "field-id": 1001, "source-id": 9},
    {"name": "label_prefix", "transform": "truncate[2]", "field-id": 1002, "source-id": 2}
]}]
partitioned["last-partition-id"] = 1002
partitioned["default-spec-id"] = 1
(meta / "partitioned.metadata.json").write_text(json.dumps(partitioned))
