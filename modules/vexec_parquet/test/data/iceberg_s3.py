# SPDX-License-Identifier: Apache-2.0
"""Optional round trip from PyIceberg through PostgreSQL and back on S3."""
import os
import re
import subprocess
import uuid

import boto3
import pyarrow.parquet as pq
from pyiceberg.expressions import EqualTo
from pyiceberg.partitioning import PartitionField, PartitionSpec
from pyiceberg.schema import Schema
from pyiceberg.table import StaticTable
from pyiceberg.table.metadata import new_table_metadata
from pyiceberg.table.sorting import SortOrder
from pyiceberg.transforms import BucketTransform
from pyiceberg.types import LongType, NestedField, StringType

bucket = os.environ["VPQ_ICEBERG_TEST_BUCKET"]
if not re.fullmatch(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]", bucket):
    raise ValueError("expected a scratch bucket name")
endpoint = os.getenv("AWS_ENDPOINT_URL_S3") or os.getenv("AWS_ENDPOINT_URL")
region = os.getenv("AWS_REGION") or os.getenv("AWS_DEFAULT_REGION", "us-east-1")
s3 = boto3.client("s3", endpoint_url=endpoint, region_name=region)
prefix = f"vexec-iceberg-test/{uuid.uuid4()}/"
location = f"s3://{bucket}/{prefix[:-1]}"
initial = prefix + "metadata/v1.metadata.json"
schema = Schema(NestedField(1, "k", LongType(), required=True),
                NestedField(2, "name", StringType(), required=False))
spec = PartitionSpec(PartitionField(1, 1000, BucketTransform(8), "k_bucket"))
metadata = new_table_metadata(schema, spec, SortOrder(), location, {"format-version": "2"})
properties = {"s3.region": region}
if endpoint:
    properties["s3.endpoint"] = endpoint


def sql(query):
    return subprocess.check_output(["psql", "-XAtq", "-v", "ON_ERROR_STOP=1",
                                    "-U", "postgres", "-d", "postgres"],
                                   input=query, text=True).splitlines()


def objects(include_markers=False):
    for page in s3.get_paginator("list_objects_v2").paginate(Bucket=bucket, Prefix=prefix):
        for entry in page.get("Contents", []):
            if include_markers or entry["Size"] or not entry["Key"].endswith("/"):
                yield entry["Key"]


try:
    s3.put_object(Bucket=bucket, Key=initial, Body=metadata.model_dump_json(by_alias=True, exclude_none=True))
    results = sql(f"""
        CREATE EXTENSION vexec_parquet;
        SET vexec.mode = force;
        CREATE TABLE ice_s3 (name text, k bigint) USING vexec_parquet
          WITH (iceberg_metadata='s3://{bucket}/{initial}', iceberg_writable=true);
        INSERT INTO ice_s3 SELECT 'value-' || i, i FROM generate_series(1, 4096) AS i;
        UPDATE ice_s3 SET name = 'changed' WHERE k IN (7, 1025);
        DELETE FROM ice_s3 WHERE k = 4096;
        SELECT count(*), sum(k) FROM ice_s3;
        SELECT option_value FROM pg_options_to_table(
            (SELECT reloptions FROM pg_class WHERE oid = 'ice_s3'::regclass))
        WHERE option_name = 'iceberg_metadata';
    """)
    assert results[0] == "4095|8386560", results
    latest = results[1]
    before = set(objects())
    sql("BEGIN; DELETE FROM ice_s3; ROLLBACK;")
    after = set(objects())
    assert before == after, ("rollback changed files", before ^ after)
    assert sql("SET vexec.mode = off; SELECT count(*), sum(k) FROM ice_s3;") == results[:1]

    table = StaticTable.from_metadata(latest, properties=properties)
    snapshots = table.snapshots()
    assert len(snapshots) == 3
    # A wrong partition tuple can pass a full scan and still lose filtered rows.
    bucket_of = BucketTransform(8).transform(LongType())
    for task in table.scan().plan_files():
        keys = table.io.new_input(task.file.file_path)
        with keys.open() as stream:
            values = pq.read_table(stream, columns=["k"])["k"].to_pylist()
        assert all(bucket_of(k) == task.file.partition[0] for k in values)
    assert table.scan(row_filter=EqualTo("k", 1025)).to_arrow().to_pylist() == [{"k": 1025, "name": "changed"}]
    for i, snapshot in enumerate(snapshots):
        data = table.scan(snapshot_id=snapshot.snapshot_id).to_arrow()
        expected = [(k, "changed" if i and k in (7, 1025) else f"value-{k}")
                    for k in range(1, 4097 if i < 2 else 4096)]
        assert sorted(zip(data["k"].to_pylist(), data["name"].to_pylist())) == expected
        rows = sql(f"""
            SET vexec.mode = force;
            CREATE TEMP TABLE historical (k bigint, name text) USING vexec_parquet
              WITH (iceberg_metadata='{latest}', iceberg_snapshot_id='{snapshot.snapshot_id}');
            SELECT k, name FROM historical ORDER BY k;
        """)
        assert rows == [f"{k}|{name}" for k, name in expected]
    legacy = new_table_metadata(schema, PartitionSpec(), SortOrder(), location + "/legacy", {"format-version": "1"})
    old = prefix + "legacy/metadata/initial.metadata.json"
    s3.put_object(Bucket=bucket, Key=old, Body=legacy.model_dump_json(by_alias=True, exclude_none=True))
    head, = sql(f"""
        CREATE TABLE ice_legacy (k bigint, name text) USING vexec_parquet
          WITH (iceberg_metadata='s3://{bucket}/{old}', iceberg_writable=true);
        INSERT INTO ice_legacy VALUES (1, 'first');
        INSERT INTO ice_legacy VALUES (2, 'second');
        SELECT option_value FROM pg_options_to_table(
            (SELECT reloptions FROM pg_class WHERE oid = 'ice_legacy'::regclass))
        WHERE option_name = 'iceberg_metadata';
    """)
    legacy_table = StaticTable.from_metadata(head, properties=properties)
    assert legacy_table.metadata.format_version == 1
    assert sorted(legacy_table.scan().to_arrow()["k"].to_pylist()) == [1, 2]
    print("PyIceberg and PostgreSQL agree on v1 and partitioned v2 S3 snapshots. Rollback cleaned up.")
finally:
    for key in list(objects(include_markers=True)):
        s3.delete_object(Bucket=bucket, Key=key)
