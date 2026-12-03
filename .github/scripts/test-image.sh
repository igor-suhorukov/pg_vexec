#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

image=$1
extra_extension=${2:-}
expected_preload=vexec,vexec_pgvector,vexec_postgis,vexec_flight${extra_extension:+,$extra_extension}
test "$(docker image inspect --format '{{.Os}}/{{.Architecture}}' "$image")" = "linux/$ARCH"
container=$(docker run -d --network none -e POSTGRES_HOST_AUTH_METHOD=trust "$image" -c vexec.mode=auto)
trap 'docker rm -fv "$container" >/dev/null' EXIT
test "$(docker exec "$container" cat /usr/share/postgresql/19/pg_vexec.commit)" = "$GITHUB_SHA"

for attempt in {1..60}; do
  if docker exec "$container" pg_isready -q -h 127.0.0.1 -U postgres; then
    break
  fi
  if (( attempt == 60 )); then
    docker logs "$container"
    exit 1
  fi
  sleep 1
done

psql=(docker exec "$container" psql -X -h 127.0.0.1 -U postgres -v ON_ERROR_STOP=1)
preload=$("${psql[@]}" -Atc 'SHOW shared_preload_libraries')
if [[ "$preload" != "$expected_preload" ]]; then
  echo "$image: expected shared_preload_libraries=$expected_preload, got '$preload'" >&2
  exit 1
fi
"${psql[@]}" -c 'CREATE EXTENSION vexec' -c 'SELECT count(*) FROM vexec.kernels()'
if [[ "$extra_extension" == vexec_parquet ]]; then
  "${psql[@]}" -c 'CREATE EXTENSION vexec_parquet' \
    -c 'CREATE TABLE readings (value int) USING vexec_parquet' \
    -c 'INSERT INTO readings VALUES (17), (25)'
  values=$("${psql[@]}" -Atc 'SELECT value FROM readings ORDER BY value')
  test "$values" = $'17\n25'
fi
