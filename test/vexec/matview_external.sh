#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Run in the isolated Parquet test container, using its local socket.
set -eu
root="$(cd "$(dirname "$0")/../.." && pwd)"
data="$root/modules/vexec_parquet/test/data"
tests="$root/modules/vexec_matview/sql"
python="${VPQ_PYTHON:-/opt/arrow/bin/python}"
export MV_FILES
MV_FILES="$(mktemp -d /tmp/mv-files-XXXXXX)"
"$python" -I "$data/make_iceberg.py" "$MV_FILES"
"$(dirname "$python")/moto_server" -H 127.0.0.1 -p 9000 > "$MV_FILES/s3.log" 2>&1 &
s3_pid=$!
"$python" -I "$data/iceberg_rest.py" "$MV_FILES" > "$MV_FILES/rest.log" 2>&1 &
api_pid=$!
trap 'kill "$s3_pid" "$api_pid" 2>/dev/null || true' EXIT
for attempt in $(seq 100); do
    [ -s "$MV_FILES/rest.url" ] || { sleep 0.1; continue; }
    "$python" -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:9000/')" 2>/dev/null && break
    sleep 0.1
done
cp "$MV_FILES/iceberg/data/part-1.parquet" "$MV_FILES/first.parquet"
AWS_ACCESS_KEY_ID=test AWS_SECRET_ACCESS_KEY=test "$python" -I - <<'PY'
import boto3, os
s3 = boto3.client("s3",endpoint_url="http://127.0.0.1:9000",region_name="us-east-1")
s3.create_bucket(Bucket="vpq-repo")
for version, part in [('a',1),('b',2)]:
    s3.upload_file(os.environ["MV_FILES"]+f"/iceberg/data/part-{part}.parquet",
                   "vpq-repo",version*64+"/events/part.parquet")
s3.create_bucket(Bucket="vpq-test")
s3.upload_file(os.environ["MV_FILES"]+"/first.parquet","vpq-test","data/first.parquet")
PY
psql -X -q -v ON_ERROR_STOP=1 -d postgres -v root="$MV_FILES" -f "$tests/manifest.sql"
psql -X -q -v ON_ERROR_STOP=1 -d postgres -v root="$MV_FILES" -f "$tests/iceberg.sql"
psql -X -q -v ON_ERROR_STOP=1 -d postgres -v root="$MV_FILES" -f "$tests/external_incremental.sql"
psql -X -q -v ON_ERROR_STOP=1 -d postgres -v catalog="$(cat "$MV_FILES/rest.url")" -f "$tests/lakefs.sql"

psql -X -q -v ON_ERROR_STOP=1 -d postgres -v root="$MV_FILES" -f "$tests/iceberg_external.sql"
export PGDATABASE=postgres
export PGOPTIONS="${PGOPTIONS:-} -c vexec_parquet.s3_endpoint=http://127.0.0.1:9000 \
-c vexec_parquet.s3_access_key_id=test -c vexec_parquet.s3_secret_access_key=test \
-c vexec_parquet.s3_region=us-east-1"
psql -Xq -v target_root=s3://vpq-test/ice_totals -f "$tests/iceberg_target.sql"
# Verify physical retention independently of the PostgreSQL reader.
AWS_ACCESS_KEY_ID=test AWS_SECRET_ACCESS_KEY=test "$python" -I - <<'PY'
import boto3, json
s3 = boto3.client("s3", endpoint_url="http://127.0.0.1:9000", region_name="us-east-1")
files = [x["Key"] for x in s3.list_objects_v2(Bucket="vpq-test", Prefix="ice_totals/")["Contents"]]
assert len([p for p in files if p.endswith(".parquet")]) == 10, files
versions = [json.loads(s3.get_object(Bucket="vpq-test", Key=p)["Body"].read())
            for p in files if p.endswith(".metadata.json")]
# The initialization file predates registration and stays outside the inventory.
assert sorted(len(t.get("snapshots", [])) for t in versions) == [0, 1], files
current = next(t for t in versions if t.get("snapshots"))
assert len(current["snapshot-log"]) == 1 and current["metadata-log"] == []
PY
"$python" -I "$root/test/vexec/iceberg_concurrent.py"
psql -Xq -v root="$MV_FILES" -v catalog="$(cat "$MV_FILES/rest.url")" -f "$tests/iceberg_publish.sql"
