# SPDX-License-Identifier: Apache-2.0
"""Verify COPY output independently of the module's own reader."""
import io
import boto3
import pyarrow.parquet as pq

s3 = boto3.client("s3", endpoint_url="http://127.0.0.1:9000", region_name="us-east-1")
for prefix, codec, count, dictionary in [
    ("copy/data.parquet", "BROTLI", 1, False),
    ("copy/parts/", "ZSTD", 2, True),
    ("copy/table/data/", "GZIP", 1, False),
]:
    objects = s3.list_objects_v2(Bucket="vpq-test", Prefix=prefix)["Contents"]
    assert len(objects) == count, objects
    rows = []
    for obj in objects:
        body = s3.get_object(Bucket="vpq-test", Key=obj["Key"])["Body"].read()
        file = pq.ParquetFile(io.BytesIO(body))
        column = file.metadata.row_group(0).column(0)
        assert column.compression == codec and column.has_dictionary_page == dictionary, column
        rows.extend(file.read().column("id").to_pylist())
    assert sorted(rows) == [1, 2], rows
