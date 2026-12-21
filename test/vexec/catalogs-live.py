# SPDX-License-Identifier: Apache-2.0
"""Provision disposable services on catalogs-live.sh's isolated loopback."""
import sys
import time

import boto3
import requests

provider = sys.argv[1]
session = requests.Session()
s3 = "http://127.0.0.1:9300"
host = "http://127.0.0.1:8181"


def wait_ready(url):
    for _ in range(90):
        try:
            if session.get(url, timeout=2).ok:
                return
        except requests.RequestException:
            pass
        time.sleep(1)
    raise RuntimeError(f"Service did not start at {url}")


def call(url, payload=None, **kw):
    method = "POST" if payload is not None or kw else "GET"
    response = session.request(method, url, json=payload, timeout=30, **kw)
    response.raise_for_status()
    return response.json() if response.content else {}


if provider in ("lakefs", "verify"):
    url = "http://127.0.0.1:8000/api/v1/repositories"
    # Public lakeFS quickstart credentials.
    session.auth = ("AKIAIOSFOLQUICKSTART", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY")
    wait_ready(url)
    if provider == "lakefs":
        call(url, {"name": "vpq-live", "storage_namespace": "local://vpq-live", "default_branch": "main"})
    else:
        branches = call(url + "/vpq-live/branches")
        assert sorted(b["id"] for b in branches["results"]) == ["main", "review"]
        print("lakeFS publication, versioned reads and branch cleanup passed.")
    sys.exit(0)

bucket = "vpq-" + provider
root = "s3://" + bucket
wait_ready(s3 + "/minio/health/live")
client = boto3.client("s3", endpoint_url=s3, region_name="us-east-1",
                      aws_access_key_id="localtest", aws_secret_access_key="localpassword")
client.create_bucket(Bucket=bucket)
logical = "demo"

if provider in ("keeper", "fga"):
    if provider == "fga":
        from pathlib import Path
        import subprocess

        session.headers["Authorization"] = "Bearer " + Path("/tmp/owner.jwt").read_text()
    url = host + "/catalog/v1"
    wait_ready(host + "/health")
    call(host + "/management/v1/bootstrap", {"accept-terms-of-use": True})
    call(host + "/management/v1/warehouse", {
        "warehouse-name": logical, "project-id": "00000000-0000-0000-0000-000000000000",
        "storage-profile": {
            "type": "s3", "bucket": bucket, "key-prefix": "data", "endpoint": s3,
            "sts-endpoint": s3, "region": "us-east-1", "path-style-access": True,
            "flavor": "s3-compat", "sts-enabled": True,
        },
        "storage-credential": {
            "type": "s3", "credential-type": "access-key",
            "access-key-id": "localtest", "secret-access-key": "localpassword",
        },
    })
elif provider == "pol":
    url = host + "/api/catalog/v1"
    wait_ready("http://127.0.0.1:8182/q/health")
    session.headers["Polaris-Realm"] = "POLARIS"
    token = call(url + "/oauth/tokens", data={
        "grant_type": "client_credentials", "client_id": "root", "client_secret": "localonly",
        "scope": "PRINCIPAL_ROLE:ALL",
    })
    session.headers["Authorization"] = "Bearer " + token["access_token"]
    call(host + "/api/management/v1/catalogs", {"catalog": {
        "name": logical, "type": "INTERNAL", "readOnly": False,
        "properties": {"default-base-location": root + "/data"},
        "storageConfigInfo": {
            "storageType": "S3", "allowedLocations": [root], "endpoint": s3, "endpointInternal": s3,
            "pathStyleAccess": True, "region": "us-east-1",
        },
    }})
elif provider == "grav":
    logical = ""
    url = "http://127.0.0.1:9002/iceberg/v1"
    wait_ready(url + "/config")
else:
    raise ValueError(provider)

cfg = call(url + "/config" + ("?warehouse=" + logical if logical else ""))
prefix = cfg.get("overrides", {}).get("prefix", cfg.get("defaults", {}).get("prefix"))
ns = url + ("/" + prefix if prefix else "") + "/namespaces"
call(ns, {"namespace": ["sales"]})
columns = [("k", "long"), ("d", "date"), ("label", "string")]
fields = [{"id": i, "name": field, "type": typ, "required": False}
          for i, (field, typ) in enumerate(columns, 1)]
for name in ("events", "more"):
    result = call(ns + "/sales/tables", {
        "name": name, "schema": {"type": "struct", "schema-id": 0, "fields": fields},
        "properties": {"format-version": "2", "write.metadata.compression-codec": "gzip"},
    })
    print(result["metadata-location"])

if provider == "fga":
    def sql(query, deny=False):
        result = subprocess.run(["psql", "-XqAt", "-h", "/tmp/fga/sock", "-U", "postgres",
                                 "-v", "ON_ERROR_STOP=1", "-c", query], capture_output=True, text=True)
        if deny:
            assert result.returncode and any(f"HTTP {s}" in result.stderr for s in (403, 404)), result
        else:
            assert not result.returncode, result.stderr
        return result.stdout.strip()

    sql("CREATE EXTENSION vexec_parquet; CREATE ROLE reader LOGIN")
    for role, name in [("postgres", "owner"), ("reader", "reader")]:
        oid = sql(f"SELECT '{role}'::regrole::oid")
        token = Path(f"/tmp/{name}.jwt")
        if role == "reader":
            auth = {"Authorization": "Bearer " + token.read_text()}
        token.rename(f"/tmp/fga/{oid}")
    setup = f"SET vexec_parquet.iceberg_catalog_url='{url}/{prefix}'; "
    sql(setup + "CREATE TABLE events(k bigint, d date, label text) USING vexec_parquet "
        "WITH (iceberg_table='sales.events', iceberg_writable=true); GRANT SELECT ON events TO reader")
    sql(setup + "INSERT INTO events(k) VALUES (42)")
    read = setup + "SET SESSION AUTHORIZATION reader; SELECT sum(k) FROM events"
    sql(read, deny=True)
    session.get(url + "/config?warehouse=demo", headers=auth, timeout=10)
    who = session.get(host + "/management/v1/whoami", headers=auth, timeout=10).json()
    uid = who.get("user", who)["id"]
    namespace = call(ns + "/sales")["properties"]["namespace_id"]
    assignments = host + f"/management/v1/permissions/namespace/{namespace}/assignments"
    grant = [{"type": "select", "user": uid}]
    call(assignments, {"writes": grant})
    assert sql(read) == "42"
    # Generic Parquet tables share the same namespace policy, using the
    # data API and fresh storage grants instead of Iceberg LoadTable.
    import pyarrow as pa
    import pyarrow.parquet as pq

    path = root + "/data/export"
    call(host + f"/lakekeeper/v1/{prefix}/namespaces/sales/generic-tables",
         {"name": "daily", "format": "parquet", "base-location": path})
    buf = pa.BufferOutputStream()
    pq.write_table(pa.table({"k": [3, 8]}), buf)
    client.put_object(Bucket=bucket, Key="data/export/part.parquet", Body=buf.getvalue().to_pybytes())
    config = f"SET vexec_parquet.iceberg_catalog_url='{url}'; SET vexec_parquet.iceberg_catalog_name='demo'; "
    sql(config + "CREATE TABLE daily(k bigint) USING vexec_parquet WITH (lakekeeper_table='sales.daily'); "
        "GRANT SELECT ON daily TO reader")
    generic = config + "SET SESSION AUTHORIZATION reader; SELECT sum(k) FROM daily"
    assert sql(generic) == "11"
    call(host + f"/lakekeeper/v1/{prefix}/namespaces/sales/generic-tables",
         {"name": "vectors", "format": "lance", "base-location": root + "/data/vectors.lance"})
    Path("/tmp/fga/warehouse").write_text(prefix)
    call(assignments, {"deletes": grant})
    sql(read, deny=True)
    sql(generic, deny=True)
    print("OpenFGA denial, grant, Iceberg and generic Parquet reads and revocation passed.")
