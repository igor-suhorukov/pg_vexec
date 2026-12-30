# SPDX-License-Identifier: Apache-2.0
#
# Parquet files of another writer, pyarrow, for the external_arrow test
# (test/vexec/parquet.sh writes them before it runs): every type such a
# writer gives -- unsigned integers, half floats, large strings, dictionaries,
# every unit of time -- in several row groups, the same rows in three files of
# other codecs and orders of columns, and a nested column no table declares
# as text (an array, the nested test's).
#
#   python make_files.py <directory>
import datetime, decimal, os, sys, uuid
import pyarrow as pa, pyarrow.parquet as pq

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
n = 1000
ids = list(range(n))

def nul(vals, every=7):
    return [None if i % every == 3 else v for i, v in enumerate(vals)]

base = datetime.datetime(2020, 1, 1, 12, 0, 0)
cols = {
    "id": pa.array(ids, pa.int64()),
    "i8": pa.array(nul([i % 100 - 50 for i in ids]), pa.int8()),
    "i16": pa.array(nul([i * 7 - 3000 for i in ids]), pa.int16()),
    "i32": pa.array(nul([i * 1000003 % 2147483647 for i in ids]), pa.int32()),
    "u8": pa.array(nul([i % 256 for i in ids]), pa.uint8()),
    "u16": pa.array(nul([i * 60 % 65536 for i in ids]), pa.uint16()),
    "u32": pa.array(nul([i * 4000000 % 4294967296 for i in ids]), pa.uint32()),
    "u64": pa.array(nul([i * 10 for i in ids]), pa.uint64()),
    "f16": pa.array(nul([float(i) / 4 for i in ids]), pa.float16()) if hasattr(pa, "float16") else None,
    "f32": pa.array(nul([i / 3.0 for i in ids]), pa.float32()),
    "f64": pa.array(nul([i / 7.0 if i != 5 else float("nan") for i in ids]), pa.float64()),
    "b": pa.array(nul([i % 3 == 0 for i in ids]), pa.bool_()),
    "s": pa.array(nul([f"str {i} ü" for i in ids]), pa.string()),
    "ls": pa.array(nul([f"large {i}" for i in ids]), pa.large_string()),
    "bin": pa.array(nul([bytes([i % 256, 0, 255]) for i in ids]), pa.binary()),
    "dict": pa.array(nul([f"cat{i % 5}" for i in ids])).dictionary_encode(),
    "d32": pa.array(nul([datetime.date(2000, 1, 1) + datetime.timedelta(days=i) for i in ids]), pa.date32()),
    "d64": pa.array(nul([datetime.date(1960, 1, 1) + datetime.timedelta(days=i) for i in ids]), pa.date64()),
    "ts_s": pa.array(nul([base + datetime.timedelta(seconds=i) for i in ids]), pa.timestamp("s")),
    "ts_ms": pa.array(nul([base + datetime.timedelta(milliseconds=i * 1001) for i in ids]), pa.timestamp("ms")),
    "ts_us": pa.array(nul([base + datetime.timedelta(microseconds=i * 1000001) for i in ids]), pa.timestamp("us")),
    "ts_ns": pa.array(nul([pa.scalar(base + datetime.timedelta(microseconds=i), pa.timestamp("us")).cast(pa.timestamp("ns")).value + 7 for i in ids]), pa.timestamp("ns")),
    "tz_us": pa.array(nul([base + datetime.timedelta(hours=i) for i in ids]), pa.timestamp("us", tz="UTC")),
    "t32": pa.array(nul([(i * 1000) % 86400000 for i in ids]), pa.time32("ms")),
    "t64": pa.array(nul([(i * 1000000007) % 86400000000000 for i in ids]), pa.time64("ns")),
    "dec9": pa.array(nul([decimal.Decimal(i * 3) / 100 for i in ids]), pa.decimal128(9, 2)),
    "dec18": pa.array(nul([decimal.Decimal(i * 1234567) / 10000 for i in ids]), pa.decimal128(18, 4)),
    "dec38": pa.array(nul([decimal.Decimal(i) * decimal.Decimal("123456789012345678.0123456789") for i in ids]), pa.decimal128(38, 10)),
    "uu": pa.array(nul([uuid.UUID(int=i * 0x10000000000000001).bytes for i in ids]), pa.binary(16)),
    "nul": pa.nulls(n),
}
cols = {k: v for k, v in cols.items() if v is not None}
t = pa.table(cols)
pq.write_table(t, os.path.join(out, "all.parquet"), row_group_size=250, compression="zstd")
# the same rows in three files of a directory, other orders of columns, snappy and none
for k, (lo, hi) in enumerate([(0, 300), (300, 650), (650, 1000)]):
    part = t.slice(lo, hi - lo)
    names = part.column_names[::-1] if k == 1 else part.column_names
    pq.write_table(part.select(names), os.path.join(out, f"part-{k}.parquet"), row_group_size=100,
                   compression=["snappy", "none", "gzip"][k])
# a nested column, which a table declares as an array, never as text (PQ20)
pq.write_table(pa.table({"id": pa.array([1, 2], pa.int64()), "l": pa.array([[1, 2], [3]])}), os.path.join(out, "nested.parquet"))
# the same rows with the offset index and pages of 2 kB, for fetches by TID
# that read a column's page alone (external_arrow)
pq.write_table(t, os.path.join(out, "paged.parquet"), row_group_size=400, compression="snappy",
               write_page_index=True, data_page_size=2048)
# Wide point reads over large, unindexed pages, including dictionary and
# plain byte arrays, fixed-size binary, nullable integers and bitmaps.
wide = range(65536)
fields = {"id": pa.array(wide, pa.int32()),
          "label": pa.array(nul([f"key{i % 13}" for i in wide])),
          "payload": pa.array(nul([f"row {i} é" for i in wide], 11)),
          "fixed": pa.array([i.to_bytes(4, "little") for i in wide], pa.binary(4)),
          "flag": pa.array(nul([i % 2 == 1 for i in wide]))}
fields.update({f"v{k}": pa.array(nul([i * k for i in wide], k + 4), pa.int64())
               for k in range(1, 13)})
pq.write_table(pa.table(fields), os.path.join(out, "wide.parquet"), row_group_size=16384,
               use_dictionary=["label"], write_page_index=False, compression="zstd")
# text for the databases not UTF-8 (the encodings test): empty strings
# among ASCII's, Latin-1's letters and NULLs
texts = ["", "abc", "é", "", "üü x", None, "", "z"] * 125
pq.write_table(pa.table({"id": pa.array(range(len(texts)), pa.int64()), "t": pa.array(texts, pa.string())}),
               os.path.join(out, "texts.parquet"), row_group_size=300)
# pg_vector_executor.md §3.37's PQ9 (the cpu test): text a batch is checked
# whole at once -- a character cut between two values, each alone not UTF-8
# though the two together are; a NUL inside a value -- every other value whole
cut = pa.array([b"ab", b"x\xc3", b"\xbcy", b"z"], pa.binary()).view(pa.string())
pq.write_table(pa.table({"id": pa.array([1, 2, 3, 4], pa.int64()), "t": cut}), os.path.join(out, "cut_utf8.parquet"))
nul_text = pa.array([b"ok", b"a\x00b", b"fine"], pa.binary()).view(pa.string())
pq.write_table(pa.table({"id": pa.array([1, 2, 3], pa.int64()), "t": nul_text}), os.path.join(out, "nul_utf8.parquet"))

# pg_vector_executor.md §3.39's PQ15-PQ18 (the geo test): GeoParquet's
# files of WKB -- GeoParquet 1.x's metadata alone ("V1"), Parquet's GEOMETRY
# with it ("BOTH") or without it, GeoParquet 2.0's, GEOGRAPHY -- their CRSs,
# values PostGIS refuses, and binaries of other types' binary forms
import json, struct

class WKB(pa.ExtensionType):
    """geoarrow.wkb, which Arrow's writer makes Parquet's GEOMETRY or GEOGRAPHY"""
    def __init__(self, meta=b"{}"):
        self._meta = meta
        super().__init__(pa.binary(), "geoarrow.wkb")
    def __arrow_ext_serialize__(self):
        return self._meta
    @classmethod
    def __arrow_ext_deserialize__(cls, storage_type, serialized):
        return WKB(serialized)

def wkb(kind, pts, srid=None, be=False):
    o = ">" if be else "<"
    head = struct.pack(o + "BI", 0 if be else 1, kind | (0x20000000 if srid else 0))
    if srid:
        head += struct.pack(o + "I", srid)
    if kind == 1:
        return head + struct.pack(o + "dd", *pts[0])
    return head + struct.pack(o + "I", len(pts)) + b"".join(struct.pack(o + "dd", x, y) for x, y in pts)

def line(i, x0, y0):
    return wkb(2, [(x0 + i / 100, y0 + i / 100), (x0 + i / 100 + 0.005, y0 + i / 100 + 0.005)])

geo_dir = os.path.join(out, "geo")
os.makedirs(geo_dir, exist_ok=True)
# 100 lines, two row groups far apart: rows 0-49 in [10, 11) x [50, 51), rows 50-99 in [20, 21) x [60, 61); every 10th NULL
lines = [None if i % 10 == 7 else line(i % 50, 10.0 if i < 50 else 20.0, 50.0 if i < 50 else 60.0) for i in range(100)]
geo_ids = pa.array(range(100), pa.int64())
bbox = [10.0, 50.0, 20.0 + 49 / 100 + 0.005, 60.0 + 49 / 100 + 0.005]

def geo_meta(version="1.0.0", **col):
    c = {"encoding": "WKB", "geometry_types": ["LineString"], "bbox": bbox}
    c.update(col)
    return {"version": version, "primary_column": "g", "columns": {"g": c}}

def write_geo(name, values, meta=None, ext=None, row_group_size=50, ids=None):
    g = pa.array(values, pa.binary())
    if ext is not None:
        g = pa.ExtensionArray.from_storage(WKB(ext), g)
    tbl = pa.table({"id": ids if ids is not None else pa.array(range(len(values)), pa.int64()), "g": g})
    # the footer's key "geo" alone, as GeoParquet's writers leave it -- no Arrow schema beside it
    w = pq.ParquetWriter(os.path.join(geo_dir, name), tbl.schema, store_schema=False)
    w.write_table(tbl, row_group_size=row_group_size)
    if meta is not None:
        w.add_key_value_metadata({"geo": json.dumps(meta)})
    w.close()

write_geo("v1.parquet", lines, meta=geo_meta(), ids=geo_ids)
write_geo("both.parquet", lines, meta=geo_meta(), ext=b"{}", ids=geo_ids)
write_geo("v2.parquet", lines, meta=geo_meta("2.0.0"), ext=b"{}", ids=geo_ids)
write_geo("none.parquet", lines, ext=b"{}", ids=geo_ids)
# CRSs: Parquet's logical type's, GeoParquet's PROJJSON and null, spherical edges
write_geo("type_3857.parquet", lines[:3], ext=json.dumps({"crs": "EPSG:3857"}).encode())
write_geo("type_srid.parquet", lines[:3], ext=json.dumps({"crs": "srid:3857"}).encode())
projjson_3857 = {"type": "ProjectedCRS", "name": "WGS 84 / Pseudo-Mercator", "id": {"authority": "EPSG", "code": 3857}}
write_geo("v1_projjson.parquet", lines[:3], meta=geo_meta(crs=projjson_3857))
write_geo("v1_crs_null.parquet", lines[:3], meta=geo_meta(crs=None))
write_geo("v1_spherical.parquet", lines[:3], meta=geo_meta(edges="spherical"))
write_geo("geography.parquet", lines[:3], ext=json.dumps({"edges": "spherical"}).encode())
# values: an empty line, a point, big-endian WKB, EWKB of SRIDs 4326 and 3857 -- and, each in a file of its own,
# what PostGIS's receive function refuses
cases = [line(1, 1.0, 2.0), None, wkb(2, []), wkb(1, [(3.0, 4.0)]), wkb(2, [(5.0, 6.0), (7.0, 8.0)], be=True),
         wkb(2, [(1.0, 1.0), (2.0, 2.0)], srid=4326), wkb(2, [(1.0, 1.0), (2.0, 2.0)], srid=3857)]
write_geo("cases.parquet", cases, meta=geo_meta(geometry_types=["Point", "LineString"], bbox=[1.0, 1.0, 7.0, 8.0]))
write_geo("one_point.parquet", [wkb(2, [(1.0, 1.0)])], meta=geo_meta())
write_geo("ewkb_3857.parquet", [wkb(2, [(1.0, 1.0), (2.0, 2.0)], srid=3857)], meta=geo_meta())
write_geo("truncated.parquet", [line(1, 1.0, 2.0)[:20]], meta=geo_meta())
# Nearby exact hits and a corner candidate inside the expanded box. The
# second group is disjoint and can be skipped after validating the WKB.
distance_points = [(0., 0.), (1., 0.), (1., 1.), None, (20., 20.), (21., 20.), (20., 21.), None]
write_geo("distance.parquet", [None if point is None else wkb(1, [point]) for point in distance_points],
          meta=geo_meta(geometry_types=["Point"], bbox=[0., 0., 21., 21.]), ext=b"{}", row_group_size=4)
# other types' binary forms (COPY BINARY's): a point's two float8s and an int8, big-endian; an int8 of 10 bytes
pq.write_table(pa.table({"id": pa.array([1, 2], pa.int64()),
                         "p": pa.array([struct.pack(">dd", 1.5, -2.25), None], pa.binary()),
                         "n": pa.array([struct.pack(">q", -42), struct.pack(">q", 1 << 40)], pa.binary())}),
               os.path.join(geo_dir, "recv.parquet"))
pq.write_table(pa.table({"n": pa.array([b"0123456789"], pa.binary())}), os.path.join(geo_dir, "recv_long.parquet"))

# pg_vector_executor.md §3.40's PQ19 and PQ20 (the nested test): lists of
# every flat element type, NULL lists and elements, empty ones, a large
# list; maps of strings to strings and of other types, NULL and empty maps,
# NULL values, a key twice; and shapes no column reads -- a list of lists, of
# structs -- in two row groups
nested_dir = os.path.join(out, "nested")
os.makedirs(nested_dir, exist_ok=True)
base_d = datetime.date(2024, 1, 1)
base_t = datetime.datetime(2024, 1, 1, 12, 0, 0)
lists = pa.table({
    "id": pa.array(range(6), pa.int64()),
    "l64": pa.array([[1, 2, 3], None, [], [None, 5], [1 << 40], [7] * 4], pa.list_(pa.int64())),
    "l32": pa.array([[10, 20], [None], None, [], [2147483647], [-1]], pa.list_(pa.int32())),
    "l16": pa.array([[1], [2, 3], [], None, [32767], [-32768]], pa.list_(pa.int16())),
    "l8": pa.array([[78, 87, 82], [87], [], None, [None], [82, 82]], pa.list_(pa.int8())),
    "ls": pa.array([["a", "ü", ""], None, [], [None, "x"], ["long text " * 3], ["outer", "inner"]], pa.list_(pa.string())),
    "lf": pa.array([[1.5, -2.25], [float("nan")], [], None, [float("inf")], [0.0]], pa.list_(pa.float32())),
    "ld": pa.array([[1.0 / 3], None, [], [None], [1e300], [-0.5]], pa.list_(pa.float64())),
    "lb": pa.array([[True, False], [None], [], None, [True], [False]], pa.list_(pa.bool_())),
    "ldate": pa.array([[base_d], [base_d + datetime.timedelta(days=1), None], [], None, [base_d], [base_d]], pa.list_(pa.date32())),
    "lts": pa.array([[base_t], [], None, [base_t + datetime.timedelta(seconds=1)], [base_t], [base_t]], pa.list_(pa.timestamp("us"))),
    "ldec": pa.array([[decimal.Decimal("1.25")], [], None, [decimal.Decimal("-3.50"), None], [decimal.Decimal("0.01")], []], pa.list_(pa.decimal128(9, 2))),
    "lbin": pa.array([[b"\x00\x01"], [b""], None, [], [None], [b"z"]], pa.list_(pa.binary())),
    "large": pa.array([[1, 2], [], None, [3], [4], [5, 6, 7]], pa.large_list(pa.int64())),
})
pq.write_table(lists, os.path.join(nested_dir, "lists.parquet"), row_group_size=3)
maps = pa.table({
    "id": pa.array(range(6), pa.int64()),
    "tags": pa.array([[("highway", "residential"), ("name", "ซอย 5")], None, [], [("building", None)],
                      [("k", "first"), ("k", "second")], [("a", "1"), ("b", "2"), ("c", "3")]],
                     pa.map_(pa.string(), pa.string())),
    "counts": pa.array([[("a", 1), ("b", None)], [], None, [("big", 1 << 50)], [("z", -1)], [("k", 2), ("k", 3)]],
                       pa.map_(pa.string(), pa.int64())),
    "scores": pa.array([[(1, 0.5), (2, float("nan"))], [(3, float("inf"))], None, [], [(4, -1.25)], [(5, 1e-3)]],
                       pa.map_(pa.int64(), pa.float64())),
    "flags": pa.array([[("on", True), ("off", False)], None, [], [("x", None)], [("y", True)], [("z", False)]],
                      pa.map_(pa.string(), pa.bool_())),
    "dates": pa.array([[("d", base_d)], None, [], [("e", None)], [("f", base_d)], [("g", base_d)]],
                      pa.map_(pa.string(), pa.date32())),
})
pq.write_table(maps, os.path.join(nested_dir, "maps.parquet"), row_group_size=3)
pq.write_table(pa.table({
    "id": pa.array([1, 2], pa.int64()),
    "ll": pa.array([[[1], [2, 3]], None], pa.list_(pa.list_(pa.int64()))),
    "lst": pa.array([[{"a": 1}], []], pa.list_(pa.struct([("a", pa.int64())]))),
    "ml": pa.array([[("k", [1, 2])], None], pa.map_(pa.string(), pa.list_(pa.int64()))),
}), os.path.join(nested_dir, "shapes.parquet"))
print("written", t.num_rows, "rows,", t.num_columns, "columns")

# Overlapping min/max in every group, with a key unique to each group.
bloom_keys = [v for group in range(4) for v in [-1000, 1000, group, None] * 128]
bloom_table = pa.table({"i": pa.array(bloom_keys, pa.int32()),
                        "b": pa.array(bloom_keys, pa.int64())})
for name, filters in [("bloom", {"i": {"ndv": 32}, "b": {"ndv": 32}}),
                      ("no_bloom", {})]:
    pq.write_table(bloom_table, os.path.join(out, name + ".parquet"), row_group_size=512,
                   use_dictionary=False, write_statistics=False, bloom_filter_options=filters)

# Different page boundaries in the key and projected payload in a single row group.
rows = range(65536)
indexed = pa.table({
    "k": pa.array([None if i % 4093 == 0 else i - 32768 for i in rows], pa.int32()),
    "k64": pa.array(rows, pa.int64()),
    "payload_id": pa.array([None if i % 3 == 0 else -i for i in rows], pa.int64()),
    "v": pa.array([("payload-%d" % i) * (1 + i % 7) for i in rows]),
})
pq.write_table(indexed, os.path.join(out, "page_bounds.parquet"), row_group_size=len(rows),
               write_page_index=True, use_dictionary=False, data_page_size=2048, write_batch_size=256)

for year, month in [(2025, 12), (2026, 1), (2026, 12)]:
    directory = os.path.join(out, "hive", f"y={year}", f"m={month}")
    os.makedirs(directory, exist_ok=True)
    pq.write_table(pa.table({"k": [month * 100 + i for i in range(8)]}),
                   os.path.join(directory, "data.parquet"))

# One row group; an unknown covering box must still reach PostGIS.
fields = ["xmin", "xmax", "ymin", "ymax"]
points = [wkb(1, [(float(i), 0.)]) for i in range(4096)]
cover = [None if i == 1025 else dict(xmin=float(i), xmax=float(i), ymin=0., ymax=0.)
         for i in range(len(points))]
meta = geo_meta("1.1.0", geometry_types=["Point"], bbox=[0., 0., 4095., 0.],
                covering={"bbox": {f: ["bounds", f] for f in fields}})
covered = pa.table({"id": range(len(points)), "g": points, "bounds": cover})
pq.write_table(covered.replace_schema_metadata({b"geo": json.dumps(meta).encode()}),
               os.path.join(geo_dir, "cover.parquet"), write_page_index=True, data_page_size=1024)

# One text group can span all row groups, with duplicate pairs and
# NULLs on both keys. Add the optional distinct_count to the footer
# only, as the Arrow writer currently omits it. Leave a control copy.
pairs = os.path.join(out, "pairs.parquet")
keys = [None] + [f"g{i:04d}" for i in range(8192)]
labels = keys * 16
values = [None if i % 19 == 0 or labels[i] == "g0000" else
          (i % len(keys) - 4000) * 2**32 + i // len(keys) % (i % len(keys) % 9 + 1)
          for i in range(len(labels))]
pq.write_table(pa.table({"k": labels, "v": values}), pairs, row_group_size=len(keys) * 2)
with open(pairs, "rb") as f:
    data = f.read()
start = len(data) - 8 - struct.unpack("<I", data[-8:-4])[0]
footer = data[start:-8]
# Field 3 (null_count = 2) precedes fields 5 and 6. Insert field 4
# (i64, 8192 in zigzag encoding) and reduce field 5's delta to one.
bounds = b"\x05g8191\x18\x05g0000"
marker = b"\x36\x04\x28" + bounds
assert footer.count(marker) == 8
footer = footer.replace(marker, b"\x36\x04\x16\x80\x80\x01\x18" + bounds)
with open(os.path.join(out, "pairs_stats.parquet"), "wb") as f:
    f.write(data[:start] + footer + struct.pack("<I", len(footer)) + b"PAR1")

# The pinned Arrow writer omits Statistics.nan_count. Add that optional
# compact-Thrift field to selected DOUBLE statistics in this fixture. Each
# leaf has a unique pair of bounds, and we touch only the original footer.
def include_nan_counts(path, counts):
    with open(path, "rb") as f:
        data = f.read()
    footer_size, = struct.unpack("<I", data[-8:-4])
    start = len(data) - 8 - footer_size
    footer = data[start:-8]
    for low, high, count in counts:
        # Fields 5 and 6 (max_value, min_value), both eight-byte binaries.
        bounds = bytes([0x28, 8]) + struct.pack("<d", high) + bytes([0x18, 8]) + struct.pack("<d", low)
        assert footer.count(bounds) == 1
        pos = footer.index(bounds) + len(bounds)
        last = 6
        while footer[pos] & 15 in (1, 2):  # optional exactness flags, fields 7 and 8
            last += footer[pos] >> 4
            pos += 1
        if footer[pos] == 0:
            footer = footer[:pos] + bytes([(9-last) * 16 + 6, 2*count]) + footer[pos:]
        else:
            # A newer writer may already emit the field.
            assert footer[pos:pos+3] == bytes([(9-last) * 16 + 6, 2*count, 0])
    with open(path, "wb") as f:
        f.write(data[:start] + footer + struct.pack("<I", len(footer)) + b"PAR1")


groups_path = os.path.join(geo_dir, "cover_groups.parquet")
group_meta = geo_meta("1.1.0", bbox=[0., -1., 110., 1.],
                      covering={"bbox": {f: ["bounds", f] for f in fields}})
lines, boxes, counts = [], [], []
for group, base in enumerate([10., 50., 60., 70., 80., 90., 100.]):
    records = []
    for row in range(16):
        # Group 5 contains valid separated boxes in a legacy file.
        x = base + (row / 8 if group == 5 else 0)
        y = -0.75 + group / 32
        bounds = dict(xmin=x, xmax=x+1, ymin=y, ymax=y+1)
        if row == 0 and group in (2, 3, 4, 6):
            # A malformed cover must keep this geometry in the exact check.
            if group in (2, 6):
                bounds["xmin"] = float("nan")
            elif group == 3:
                bounds["xmin"] = x+2
            else:
                bounds["ymax"] = None
            x = 50.
        lines.append(wkb(2, [(x, y), (x+1, y+1)]))
        records.append(bounds)
    boxes.extend(records)
    if group in (0, 2, 3):
        for field in fields:
            finite = [r[field] for r in records if r[field] == r[field]]
            counts.append((min(finite), max(finite), len(records) - len(finite)))
group_table = pa.table({"id": range(len(lines)), "g": lines, "bounds": boxes}).replace_schema_metadata(
    {b"geo": json.dumps(group_meta).encode()})
pq.write_table(group_table, groups_path, row_group_size=16)
pq.write_table(group_table, os.path.join(geo_dir, "cover_nostats.parquet"), row_group_size=16,
               write_statistics=False)
include_nan_counts(groups_path, counts)

# A plain Arrow field with different physical dictionary codes in each row group.
# Each row group spans two default decode batches.
rows = range(4 * 32768)
categories = pa.table({"id": rows, "category": [
    None if i % 17 == 0 else "cat" + str((i + i // 4096) % 5) for i in rows],
    "url": ["url/%08d" % i for i in rows]})
pq.write_table(categories, os.path.join(out, "categories.parquet"), row_group_size=32768,
               use_dictionary=["category"], store_schema=False)

# Listing order determines TIDs. Vary both file and row-group lengths.
many = os.path.join(out, "many-footers")
os.makedirs(many, exist_ok=True)
for i in reversed(range(17)):
    values = [100 * i + j for j in range(i + 1)]
    pq.write_table(pa.table({"id": values}), os.path.join(many, f"{i:02}.parquet"),
                   row_group_size=3)

# A sparse nullable dictionary spanning many pages, in different positions.
# Include a short last batch, an all-NULL page and a plain file.
ids = list(range(131101))
measure = pa.array([None if i < 8192 or i % 17 == 0 else (i % 353 - 200) * 0.25
                    for i in ids], pa.float64())
for part, version in enumerate(("1.0", "2.0", "1.0")):
    data = {"id": ids, "measure": measure, "part": [part] * len(ids)}
    if part == 1:
        data = {"measure": measure, "id": ids, "part": data["part"]}
    pq.write_table(pa.table(data), os.path.join(out, f"numbers-{part}.parquet"),
                   use_dictionary=part != 2, data_page_size=2048,
                   data_page_version=version, row_group_size=len(ids))

# A trace-like file with nullable fields and several batches per group.
ntrace = 12345
times = [-(1 << 63), -1001, -1000, -999, -1, 0, 1, 999, 1000, 1001, (1 << 63) - 1]
pq.write_table(pa.table({
    "seq": pa.array(range(ntrace), pa.int32()),
    "span_id": pa.array([i.to_bytes(8, "big") for i in range(ntrace)], pa.binary(8)),
    "parent_span_id": pa.array(nul([i.to_bytes(8, "little") for i in range(ntrace)]), pa.binary(8)),
    "attributes": pa.array([[{"key": "a", "value": i}] for i in range(ntrace)]),
    "tags": pa.array([[str(i)] for i in range(ntrace)]),
    "span_type": pa.array(nul([i % 256 for i in range(ntrace)]), pa.uint8()),
    "code": pa.array(nul([65535 - i for i in range(ntrace)], 5), pa.uint16()),
    "database_oid": pa.array(nul([4294967295 - i for i in range(ntrace)], 13), pa.uint32()),
    "start_time": pa.array(nul([times[i % len(times)] for i in range(ntrace)]), pa.timestamp("ns", tz="UTC")),
    "clock_time": pa.array(nul([i * 1000007 for i in range(ntrace)]), pa.time64("ns")),
    "end_time": pa.array(nul([i * 1000 - 10000007 for i in range(ntrace)], 11), pa.timestamp("ns")),
}), os.path.join(out, "spans.parquet"), row_group_size=5003, compression="zstd", write_page_index=True)

# Only the fixed binary files with known null counts can supply length sums.
# The variable-width file has equally long extrema and a shorter middle value.
for part, (kind, values, stats) in enumerate([
    (pa.binary(8), [b"12345678", None, b"abcdefgh", None], True),
    (pa.binary(8), [None] * 4, True),
    (pa.binary(), [b"12345678", b"abc", b"zzzzzzzz", None], True),
    (pa.binary(16), [b"x" * 16, b"y" * 16, None, None], False),
]):
    pq.write_table(pa.table({"id": pa.array(values, kind)}),
                   os.path.join(out, f"byte-width-{part}.parquet"), write_statistics=stats)

# Alternate constant, varying and nullable groups. One file omits statistics.
for part, values in enumerate([
    [4294967295] * 4103 + [i % 3 for i in range(4103)] +
    [None] + [7] * 4102 + [7] * 4103 + [0] * 37,
    [23] * 2051 + [None] * 17,
]):
    pq.write_table(pa.table({"k": pa.array(values, pa.uint32())}),
                   os.path.join(out, f"constant-key-{part}.parquet"),
                   row_group_size=4103, write_statistics=part == 0)

pq.write_table(pa.table({"s": pa.array([250] * 4103, pa.uint8())}),
               os.path.join(out, "one-value.parquet"))

# Compact late payloads with NULLs and a new code first seen mid-group.
rows = range(3 * 8192 + 65)
pq.write_table(pa.table({
    "id": pa.array(rows, pa.int32()),
    "label": [None if i % 17 == 0 else "late" if i % 8192 == 4501
              else ("red", "blue", "a longer category")[i % 3] for i in rows],
    "val": [None if i % 13 == 0 else (i % 7) * 0.25 for i in rows],
}), os.path.join(out, "late-keys.parquet"), row_group_size=8192,
    use_dictionary=["label", "val"], compression="zstd", store_schema=False)

# Dense batches followed by new keys in and beyond the first batch's range.
rows = range(16511)
pq.write_table(pa.table({
    "i": pa.array(rows, pa.int32()),
    "label": pa.array([None if i == 16379 else "" if i == 12288 else "new" if i == 8191
                       else ("alpha", "bravo")[i % 2] for i in rows]),
    "k": pa.array([None if i == 16381 else 32767 if i == 16382 else -32768 if i == 16383
                   else 0 if i == 8191 else i % 4 * 2 - 3 for i in rows], pa.int16()),
}), os.path.join(out, "key-groups.parquet"), row_group_size=4096, use_dictionary=False)

# Six row groups. Fractional microseconds straddle the epoch and the
# fourth group has a NULL among otherwise qualifying rows.
ns = [(i - 10) * 1000 + 999 for i in range(24)]
pq.write_table(pa.table({
    "seq": pa.array(range(24), pa.int32()),
    "started": pa.array([None if i == 14 else v for i, v in enumerate(ns)], pa.timestamp("ns", tz="UTC")),
    "finished": pa.array([v + 1000 for v in ns], pa.timestamp("ns")),
}), os.path.join(out, "windows.parquet"), row_group_size=4, write_page_index=True)
