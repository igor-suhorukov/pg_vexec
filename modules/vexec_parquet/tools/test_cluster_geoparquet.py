# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
import json
from pathlib import Path
import tempfile
import unittest

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import shapely

from cluster_geoparquet import choose, cluster, spatial_key


class ClusterTest(unittest.TestCase):
    def test_grid(self):
        y, x = np.indices((16, 16), dtype=np.uint64).reshape(2, -1)
        for order in ("z", "hilbert"):
            keys = spatial_key(x, y, order, bits=4)
            self.assertEqual(sorted(keys), list(range(256)))
            if order == "hilbert":
                path = np.stack([x, y], axis=1)[keys.argsort()].astype(int)
                self.assertTrue((abs(np.diff(path, axis=0)).sum(axis=1) == 1).all())

    def test_layout_choice(self):
        boxes = np.array([[0, 0, 0, 0], [1, 1, 1, 1]] * 4, dtype=float)
        indices, report = choose(boxes, 4, "auto", [[0, 0, 0, 0]])
        self.assertEqual(report["scores"], {"input": 2, "z": 1, "hilbert": 1})
        self.assertEqual(indices.tolist(), [0, 2, 4, 6, 1, 3, 5, 7])
        self.assertIsNone(choose(boxes[indices], 4, "auto", None)[0])

    def test_file(self):
        shapes = [shapely.Point(1, 1), None, shapely.Point(), shapely.Point(0, 0)]
        meta = {"version": "1.1.0", "primary_column": "g", "columns": {
            "g": {"encoding": "WKB", "geometry_types": ["Point"]}}}
        table = pa.table({"id": [1, 2, 3, 4], "g": shapely.to_wkb(shapes),
                          "bounds": [{"xmin": x} for x in [1, None, None, 0]]})
        table = table.replace_schema_metadata({b"geo": json.dumps(meta).encode(), b"user": b"abc"})
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "source", Path(tmp) / "target"
            pq.write_table(table, src)
            with self.assertRaises(FileExistsError):
                cluster(src, src, 2)
            with self.assertRaises(ValueError):
                cluster(src, dst, 2, windows=[[1, 0, -1, 2]])
            cluster(src, dst, 2, "hilbert")
            out = pq.ParquetFile(dst)
            self.assertEqual(out.schema_arrow.metadata, table.schema.metadata)
            self.assertEqual(out.read()["id"].to_pylist(), [4, 1, 2, 3])
            self.assertEqual(out.read().sort_by("id").to_pylist(), table.to_pylist())
            self.assertIsNotNone(out.metadata.row_group(0).column(1).geo_statistics)

    def test_unsupported_crs(self):
        meta = {"version": "1.1.0", "primary_column": "g", "columns": {
            "g": {"encoding": "WKB", "geometry_types": [], "crs": None}}}
        with tempfile.TemporaryDirectory() as tmp:
            source, dest = Path(tmp) / "src", Path(tmp) / "out"
            table = pa.table({"g": pa.array([], type=pa.binary())})
            pq.write_table(table.replace_schema_metadata({b"geo": json.dumps(meta).encode()}), source)
            with self.assertRaises(ValueError):
                cluster(source, dest)
            self.assertFalse(dest.exists())


if __name__ == "__main__":
    unittest.main()
