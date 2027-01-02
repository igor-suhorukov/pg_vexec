#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Full protocol tests. All services share only a private loopback interface.
set -euo pipefail
src="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
dev="${VPQ_DEV_IMAGE:-pg_accel/vexec-dev:vanilla-parquet}"
lk=quay.io/lakekeeper/catalog:v0.13.4
pol=apache/polaris@sha256:f2a9a03f4e6ef40045c629bbd0d83d404f638e5900759438f5f4b6711a93d61c
fs=treeverse/lakefs@sha256:d0cf7c5b296abf8388b788a7e93f160a2259993e61d1829c11278b1fcebbf4a9
silo=pgsty/silo:RELEASE.2026-09-03T13-18-01Z
grav=apache/gravitino-iceberg-rest:1.3.0
pg="$(docker run --rm -d --network none --shm-size=1g \
	-v "$src/modules:/src/modules:ro" -v "$src/include:/src/include:ro" \
	-v "$src/LICENSE:/src/LICENSE:ro" -v "$src/NOTICE:/src/NOTICE:ro" \
	-v "$src/test/vexec:/src/test/vexec:ro" "$dev" sleep 3600)"
ids=("$pg")
cleanup() {
	local i
	for (( i=${#ids[@]}-1; i>=0; i-- )); do
		docker stop -t 2 "${ids[i]}" >/dev/null 2>&1 || true
	done
}
trap cleanup EXIT
start_service() {
	id="$(docker run -d --rm --network "container:$pg" "$@")"
	ids+=("$id")
}
provision() {
	docker exec "$pg" /opt/arrow/bin/python -I /src/test/vexec/catalogs-live.py "$1"
}
check_iceberg() {
	local provider="$1"
	shift
	provision "$provider"
	docker exec -e AWS_REGION=us-east-1 -e AWS_ENDPOINT_URL_S3=http://127.0.0.1:9300 \
		-e VPQ_ICEBERG_TEST_TABLE=sales.events -e "VPQ_ICEBERG_TEST_WAREHOUSE=s3://vpq-$provider/data" \
		"$@" "$pg" bash /src/test/vexec/iceberg-rest.sh
}

docker exec -e MAKE_JOBS="${MAKE_JOBS:-4}" "$pg" bash /src/test/vexec/build.sh
start_service -e MINIO_ROOT_USER=localtest -e MINIO_ROOT_PASSWORD=localpassword \
	"$silo" server /data --address :9300 --console-address :9301
start_service -e POSTGRES_PASSWORD=test postgres:16-alpine
for i in {1..60}; do
	if docker exec "$id" pg_isready -q -h 127.0.0.1 -U postgres; then break; fi
	sleep 1
done
keeper=(-e LAKEKEEPER__PG_ENCRYPTION_KEY=local-test-only-key
	-e LAKEKEEPER__PG_DATABASE_URL_READ=postgresql://postgres:test@127.0.0.1:5432/postgres
	-e LAKEKEEPER__PG_DATABASE_URL_WRITE=postgresql://postgres:test@127.0.0.1:5432/postgres)
if [[ ${VPQ_OPENFGA:-0} == 1 ]]; then
	start_service openfga/openfga:v1.14 run --playground-enabled=false
	docker exec -d "$pg" /opt/arrow/bin/python -I /src/test/vexec/test-issuer.py
	keeper+=(-e LAKEKEEPER__AUTHZ_BACKEND=openfga
		-e LAKEKEEPER__OPENFGA__ENDPOINT=http://127.0.0.1:8081
		-e LAKEKEEPER__OPENID_PROVIDER_URI=http://127.0.0.1:9350
		-e LAKEKEEPER__OPENID_AUDIENCE=lakekeeper)
	docker exec "$pg" /opt/arrow/bin/python -I -c '
import urllib.request, time
for url in ("http://127.0.0.1:8080/healthz", "http://127.0.0.1:9350/keys"):
    for i in range(60):
        try:
            urllib.request.urlopen(url, timeout=2).close()
            break
        except OSError:
            time.sleep(1)
    else:
        raise RuntimeError(url)'
fi
keeper+=("$lk")
docker run --rm --network "container:$pg" "${keeper[@]}" migrate
start_service "${keeper[@]}" serve
if [[ ${VPQ_OPENFGA:-0} == 1 ]]; then
	docker exec -i "$pg" bash -e <<'CHECK'
. /src/test/vexec/lib.sh
server_init /tmp/fga "shared_preload_libraries='vexec,vexec_parquet'" \
	"vexec_parquet.iceberg_vending=on" "vexec_parquet.iceberg_audit=on" \
	"vexec_parquet.iceberg_token_directory='/tmp/fga'" \
	"vexec_parquet.iceberg_warehouse='s3://vpq-fga/data'" \
	"vexec_parquet.s3_region='us-east-1'" "vexec_parquet.s3_endpoint='http://127.0.0.1:9300'"
server_start /tmp/fga || { cat /tmp/fga/log; exit 1; }
/opt/arrow/bin/python -I /src/test/vexec/catalogs-live.py fga
server_stop /tmp/fga
CHECK
	if [[ -n ${VPQ_LANCE_IMAGE:-} ]]; then
		ml=(docker run --rm -i --network "container:$pg" --user postgres)
		"${ml[@]}" -e AWS_ACCESS_KEY_ID=localtest -e AWS_SECRET_ACCESS_KEY=localpassword \
			--entrypoint pgvexec "$VPQ_LANCE_IMAGE" --no-init --bail --preload lance_tam --extension lance_tam <<'SQL'
CREATE SERVER storage FOREIGN DATA WRAPPER lance_storage OPTIONS
  (aws_endpoint 'http://127.0.0.1:9300', aws_region 'us-east-1', allow_http 'true');
CREATE TABLE seed(k bigint) USING lance WITH (uri='s3://vpq-fga/data/vectors.lance', server='storage');
INSERT INTO seed VALUES (41), (42);
SQL
		warehouse="$(docker exec "$pg" cat /tmp/fga/warehouse)"
		result="$(docker exec "$pg" cat /tmp/fga/10 | "${ml[@]}" \
			-v "$src/cli/pgvexec/pgvexec-lance:/tmp/pgvexec-lance:ro" \
			--entrypoint python3 "$VPQ_LANCE_IMAGE" /tmp/pgvexec-lance \
			--catalog http://127.0.0.1:8181 --warehouse "$warehouse" --root s3://vpq-fga/data \
			--endpoint http://127.0.0.1:9300 --region us-east-1 sales.vectors -c 'SELECT sum(k) FROM dataset')"
		grep -qw 83 <<< "$result"
		echo "Generic Lance read with a vended S3 session passed."
	fi
	exit 0
fi
check_iceberg keeper -e VPQ_ICEBERG_TEST_REST_URL=http://127.0.0.1:8181/catalog/v1 \
	-e VPQ_ICEBERG_TEST_CATALOG_NAME=demo -e VPQ_ICEBERG_TEST_SECOND=sales.more -e VPQ_ICEBERG_TEST_VENDING=on
# Polaris uses the same port as Lakekeeper.
docker stop -t 2 "$id" >/dev/null
aws=(-e AWS_ACCESS_KEY_ID=localtest -e AWS_SECRET_ACCESS_KEY=localpassword)
start_service "${aws[@]}" -e AWS_REGION=us-east-1 -e POLARIS_BOOTSTRAP_CREDENTIALS=POLARIS,root,localonly \
	-e polaris.realm-context.realms=POLARIS -e quarkus.otel.sdk.disabled=true "$pol"
check_iceberg pol "${aws[@]}" -e VPQ_ICEBERG_TEST_REST_URL=http://127.0.0.1:8181/api/catalog/v1 \
	-e VPQ_ICEBERG_TEST_CATALOG_NAME=demo -e VPQ_ICEBERG_TEST_REALM=POLARIS -e VPQ_ICEBERG_TEST_SECOND=sales.more \
	-e VPQ_ICEBERG_TEST_OAUTH_URL=http://127.0.0.1:8181/api/catalog/v1/oauth/tokens \
	-e VPQ_ICEBERG_TEST_CLIENT_ID=root -e VPQ_ICEBERG_TEST_CLIENT_SECRET=localonly \
	-e VPQ_ICEBERG_TEST_SCOPE=PRINCIPAL_ROLE:ALL

start_service -e GRAVITINO_ICEBERG_REST_HTTP_PORT=9002 -e GRAVITINO_ICEBERG_REST_CATALOG_BACKEND=jdbc \
	-e GRAVITINO_ICEBERG_REST_URI=jdbc:sqlite:/tmp/vpq.db -e GRAVITINO_ICEBERG_REST_WAREHOUSE=s3://vpq-grav/data \
	-e GRAVITINO_ICEBERG_REST_IO_IMPL=org.apache.iceberg.aws.s3.S3FileIO -e GRAVITINO_ICEBERG_REST_S3_REGION=us-east-1 \
	-e GRAVITINO_ICEBERG_REST_S3_ACCESS_KEY=localtest -e GRAVITINO_ICEBERG_REST_S3_SECRET_KEY=localpassword \
	-e GRAVITINO_ICEBERG_REST_S3_PATH_STYLE_ACCESS=true -e GRAVITINO_ICEBERG_REST_S3_ENDPOINT=http://127.0.0.1:9300 "$grav"
check_iceberg grav "${aws[@]}" -e VPQ_ICEBERG_TEST_REST_URL=http://127.0.0.1:9002/iceberg/v1 \
	-e VPQ_ICEBERG_TEST_DISCOVERY=on

start_service "$fs" run --quickstart
provision lakefs
docker exec "$pg" bash /src/test/vexec/lakefs-live.sh
provision verify
