#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
"""Write one local GeoParquet file with spatially clustered row groups."""

import argparse
import json
import os
from pathlib import Path
import tempfile

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import shapely


class WKB(pa.ExtensionType):
    """Ask Arrow to write Parquet GEOMETRY and row group GeoStatistics."""

    def __init__(self):
        super().__init__(pa.binary(), "geoarrow.wkb")

    def __arrow_ext_serialize__(self):
        return b"{}"

    @classmethod
    def __arrow_ext_deserialize__(cls, storage_type, serialized):
        return cls()


def spatial_key(x, y, order, bits=16):
    """Map a square integer grid to Morton or Hilbert order."""
    key = np.zeros(len(x), np.uint64)
    for shift in reversed(range(bits)):
        a, b = (x >> shift) & 1, (y >> shift) & 1
        if order == "hilbert":
            key = (key << 2) | ((3 * a) ^ b)
            # Rotate the remaining low bits in the first and last quadrants.
            swap = (x ^ y) * (1 - b)
            invert = (a & (1 - b)) * ((1 << shift) - 1)
            x, y = x ^ swap ^ invert, y ^ swap ^ invert
        else:
            key = (key << 2) | a | (b << 1)
    return key


def score(boxes, windows, size):
    """Count group-window intersections including boundary contacts."""
    if not len(boxes):
        return 0
    starts = np.arange(0, len(boxes), size)
    left, bottom = np.fmin.reduceat(boxes[:, :2], starts, axis=0).T
    right, top = np.fmax.reduceat(boxes[:, 2:], starts, axis=0).T
    return sum(int(np.count_nonzero((left <= xmax) & (right >= xmin) &
                                    (bottom <= ymax) & (top >= ymin)))
               for xmin, ymin, xmax, ymax in windows)


def choose(boxes, size, order, windows):
    valid = np.isfinite(boxes).all(axis=1)
    if not valid.any() or len(boxes) <= size or order == "input":
        return None, {"order": "input", "scores": {}}
    centers = boxes[valid, :2] / 2 + boxes[valid, 2:] / 2
    low = centers.min(axis=0)
    span = centers.max(axis=0) - low
    if not np.isfinite(span).all():
        raise ValueError("coordinate range is too large")
    if windows is None:
        rng = np.random.default_rng(0)
        sample = centers[rng.choice(len(centers), min(128, len(centers)), replace=False)]
        windows = np.column_stack((sample - span / 200, sample + span / 200))
    grid = ((centers - low) / np.where(span == 0, 1, span) * 65535).astype(np.uint64)
    scores = {"input": score(boxes, windows, size)}
    best, indices = "input", None
    for name in (("z", "hilbert") if order == "auto" else (order,)):
        # NULL and empty geometries follow nonempty rows, in original order.
        keys = np.full(len(boxes), 1 << 32, dtype=np.uint64)
        keys[valid] = spatial_key(*grid.T, name)
        perm = np.argsort(keys, kind="stable")
        scores[name] = score(boxes[perm], windows, size)
        if order != "auto" or scores[name] < scores[best]:
            best, indices = name, perm
    return indices, {"order": best, "scores": scores, "windows": len(windows)}


def cluster(source, target, size=65536, order="auto", windows=None):
    if not 1 <= size <= 64 * 1024**2 or order not in ("input", "z", "hilbert", "auto"):
        raise ValueError("invalid row group size or order")
    if windows is not None:
        windows = np.asarray(windows, dtype=float)
        if (windows.ndim != 2 or windows.shape[1] != 4 or not len(windows)
                or not np.isfinite(windows).all() or (windows[:, :2] > windows[:, 2:]).any()):
            raise ValueError("expected finite [xmin, ymin, xmax, ymax] windows")
    target = Path(target)
    if target.exists():
        raise FileExistsError(target)
    file = pq.ParquetFile(source)
    metadata = file.schema_arrow.metadata or {}
    if b"geo" not in metadata:
        raise ValueError("expected GeoParquet metadata")
    geo = json.loads(metadata[b"geo"])
    primary = geo["primary_column"]
    if not geo["version"].startswith("1.") or primary not in geo["columns"]:
        raise ValueError("expected a GeoParquet 1.x primary column")
    for name, column in geo["columns"].items():
        if (column["encoding"] != "WKB" or column.get("edges", "planar") != "planar"
                or "crs" in column or not pa.types.is_binary(file.schema_arrow.field(name).type)):
            raise ValueError("requires planar WKB with GeoParquet's default CRS")
    table = file.read()
    pieces = []
    for chunk in table[primary].chunks:
        values = shapely.from_wkb(chunk.to_numpy(zero_copy_only=False))
        bounds = shapely.bounds(values)
        present = ~(shapely.is_missing(values) | shapely.is_empty(values))
        if not np.isfinite(bounds[present]).all():
            raise ValueError("nonfinite geometry bounds")
        pieces.append(bounds)
    boxes = np.vstack(pieces) if pieces else np.empty((0, 4))
    indices, report = choose(boxes, size, order, windows)
    if indices is not None:
        table = table.take(indices)
    for name in geo["columns"]:
        i = table.schema.get_field_index(name)
        dtype = WKB()
        column = pa.chunked_array([pa.ExtensionArray.from_storage(dtype, a)
                                   for a in table[i].chunks], type=dtype)
        table = table.set_column(i, table.field(i).with_type(dtype), column)
    # Publish a complete file only. link() also refuses a concurrent overwrite.
    with tempfile.TemporaryDirectory(dir=target.parent) as directory:
        tmp = Path(directory) / "output.parquet"
        pq.write_table(table, tmp, row_group_size=size, compression="zstd", write_page_index=True)
        output = pq.ParquetFile(tmp)
        if (output.metadata.num_rows != len(boxes) or
                output.schema_arrow.metadata[b"geo"] != metadata[b"geo"]):
            raise ValueError("GeoParquet metadata or row count changed")
        for name in geo["columns"]:
            if output.schema.column(output.schema.names.index(name)).logical_type.type != "GEOMETRY":
                raise ValueError("PyArrow did not write Parquet GEOMETRY")
        os.link(tmp, target)
    return dict(report, rows=len(boxes), groups=output.num_row_groups)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("target", type=Path)
    parser.add_argument("--row-group-size", type=int, default=65536)
    parser.add_argument("--order", choices=("auto", "input", "z", "hilbert"), default="auto")
    parser.add_argument("--windows", type=Path, help="JSON array of [xmin, ymin, xmax, ymax]")
    args = parser.parse_args()
    windows = json.loads(args.windows.read_text()) if args.windows else None
    print(json.dumps(cluster(args.source, args.target, args.row_group_size, args.order, windows)))


if __name__ == "__main__":
    main()
