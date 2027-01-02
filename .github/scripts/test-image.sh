#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

image=$1
extra_extension=${2:-}
profile=${3:-}
expected_preload=vexec,vexec_pgvector,vexec_postgis,vexec_flight${extra_extension:+,$extra_extension}
settings=(-c vexec.mode=auto)
if [[ "$profile" == mobilitydb ]]; then
  expected_preload=postgis-3,$expected_preload
elif [[ "$profile" == ml || "$profile" == vulkan ]]; then
  expected_preload+=,lance_tam
elif [[ "$profile" == probe ]]; then
  expected_preload+=,pg_otel_probe
  settings+=(-c "shared_preload_libraries=$expected_preload")
fi
test "$(docker image inspect --format '{{.Os}}/{{.Architecture}}' "$image")" = "linux/$ARCH"
test "$(docker image inspect --format '{{index .Config.Labels "org.opencontainers.image.authors"}}' "$image")" = 'Igor Suhorukov'
test "$(docker image inspect --format '{{index .Config.Labels "org.opencontainers.image.url"}}' "$image")" = 'https://github.com/igor-suhorukov/pg_vexec'
container=$(docker run -d --network none -e POSTGRES_HOST_AUTH_METHOD=trust "$image" "${settings[@]}")
trap 'docker rm -fv "$container" >/dev/null' EXIT
test "$(docker exec "$container" cat /usr/share/postgresql/19/pg_vexec.commit)" = "$GITHUB_SHA"
for package in pg_vexec vexec_flight; do
  for file in LICENSE NOTICE; do
    docker exec "$container" cat "/usr/share/postgresql/19/$package/$file" | cmp - "$file"
  done
done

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
docker exec "$container" /usr/lib/postgresql/19/bin/pg_otel_probe_agent -V
test "$("${psql[@]}" -Atc "SELECT count(*) FROM pg_available_extensions WHERE name='pg_otel_probe'")" = 1
if [[ "$profile" == probe ]]; then
  "${psql[@]}" -c 'CREATE EXTENSION pg_otel_probe'
  for attempt in {1..30}; do
    if [[ $("${psql[@]}" -Atc "SELECT value FROM otel_probe.stats() WHERE name='agent.pid'") -gt 0 ]]; then
      exit 0
    fi
    sleep 1
  done
  echo "$image: pg_otel_probe_agent did not start" >&2
  docker logs "$container"
  exit 1
fi
if [[ "$profile" == full || "$profile" == ml ]]; then
  embedding_type='real[]'
  if [[ "$profile" == full ]]; then
    embedding_type='vector(2)'
  fi
  clustered=$(docker exec --user postgres "$container" pgvexec -no-init --profile "$profile" -csv -noheader \
    -c "CREATE TEMP TABLE points AS
          SELECT i AS id, ARRAY[(i/5)*100,i%5]::$embedding_type AS v FROM generate_series(0,9) i;
        SELECT count(*) FROM vexec_cluster.kmeans('points','id','v',2)
        JOIN vexec_cluster.hdbscan('points','id','v',3,2) USING (id,cluster_id)
        WHERE cluster_id = id/5")
  test "$clustered" = 10
fi
if [[ "$profile" == full ]]; then
  result=$(docker exec --user postgres "$container" pgvexec -no-init --profile full -csv -noheader \
    -c "SELECT '[1,2,3]'::vector <-> '[1,2,4]'::vector, ST_AsText(ST_Point(17,25)), 'key=>value'::hstore->'key', similarity('hello','hello'), length(digest('abc','sha256'))")
  test "$result" = '1,POINT(17 25),value,1,32'
  vector_distance=$(printf '%s\n' embedding '"[1,2,3]"' | \
    docker exec -i --user postgres "$container" pgvexec -no-init --profile vector \
      --schema 'embedding vector(3)' --read-csv records=- -csv -noheader \
      -c "SELECT embedding <-> '[1,2,4]'::vector FROM records")
  test "$vector_distance" = 1
  integrations=$(docker exec --user postgres "$container" pgvexec -no-init --profile full -csv --list-extensions)
  grep -Fxq 'vector,1.0.0,1.0.0,t,compatible pack loaded' <<< "$integrations"
  grep -q '^postgis,3.7.0,3.7.0,t,compatible pack loaded$' <<< "$integrations"
fi
if [[ "$profile" == mobilitydb ]]; then
  test "$("${psql[@]}" -Atc "SELECT extversion FROM pg_extension WHERE extname='mobilitydb'")" = 1.4.0
  test "$("${psql[@]}" -Atc "SELECT minDistance(ARRAY[tgeompoint 'Point(0 0)@2020-01-01'],
    ARRAY[tgeompoint 'Point(3 4)@2020-02-01'])")" = 5
  instants=$("${psql[@]}" -Atc "SELECT numInstants(tgeompoint '[Point(0 0)@2026-01-01 00:00:00+00, Point(1 1)@2026-01-01 00:01:00+00]')")
  test "$instants" = 2
fi
"${psql[@]}" -c 'CREATE EXTENSION vexec' -c 'SELECT count(*) FROM vexec.kernels()'
test "$("${psql[@]}" -Atc 'SELECT project,author,homepage,license FROM vexec.about()')" = \
  'pg_vexec|Igor Suhorukov|https://github.com/igor-suhorukov/pg_vexec|Apache-2.0'
if [[ "$profile" == mobilitydb ]]; then
  docker exec -i "$container" psql -X -h 127.0.0.1 -U postgres -v ON_ERROR_STOP=1 \
    < test/vexec/mobilitydb.sql
fi
if [[ -z "$profile" || "$profile" == parquet ]]; then
  test "$("${psql[@]}" -Atc "SELECT count(*) FROM pg_available_extensions WHERE name='vexec_cluster'")" = 0
  docker exec "$container" sh -ec 'test ! -e "$(pg_config --pkglibdir)/vexec_cluster.so"'
else
  "${psql[@]}" -c 'CREATE EXTENSION vexec_cluster' \
    -c 'CREATE TABLE cluster_points AS SELECT i AS id, ARRAY[(i/5)*100,i%5]::real[] AS v FROM generate_series(0,9) i'
  test "$("${psql[@]}" -Atc "SELECT count(*) FROM vexec_cluster.kmeans('cluster_points','id','v',2) WHERE cluster_id = id/5")" = 10
  test "$("${psql[@]}" -Atc "SELECT count(*) FROM vexec_cluster.hdbscan('cluster_points','id','v',3,2) WHERE cluster_id = id/5")" = 10
  test "$("${psql[@]}" -Atc "SELECT array_agg(medoid_id ORDER BY medoid_id) FROM vexec_cluster.hdbscan_medoids('cluster_points','id','v',3,2,'cpu')")" = '{2,7}'
fi
if [[ "$profile" == vulkan ]]; then
  docker exec -i "$container" psql -X -U postgres -v device=llvmpipe \
    < modules/vexec_cluster/test/vulkan.sql
  docker exec -i "$container" psql -X -U postgres -v device=llvmpipe \
    < modules/vexec_cluster/test/vulkan_matrix.sql
fi
if [[ "$extra_extension" == vexec_parquet ]]; then
  "${psql[@]}" -c 'CREATE EXTENSION vexec_parquet' \
    -c 'CREATE TABLE readings (value int) USING vexec_parquet' \
    -c 'INSERT INTO readings VALUES (17), (25)'
  values=$("${psql[@]}" -Atc 'SELECT value FROM readings ORDER BY value')
  test "$values" = $'17\n25'
  local_sum=$(docker exec --user postgres "$container" pgvexec -no-init -csv -noheader \
    -c 'CREATE TABLE readings (value int) USING vexec_parquet; INSERT INTO readings VALUES (17), (25); SELECT sum(value) FROM readings')
  test "$local_sum" = 42
  json_sum=$(printf '%s\n' '{"value":17}' '{"value":25}' | \
    docker exec -i --user postgres "$container" pgvexec -no-init --read-jsonl readings=- \
      -csv -noheader -c 'SELECT sum(value) FROM readings')
  test "$json_sum" = 42
  printf '%s\n' 'value' '17' '25' | \
    docker exec -i --user postgres "$container" pgvexec -no-init --read-csv readings=- \
      --write-parquet /tmp/pgvexec-ci.parquet -c 'SELECT * FROM readings'
  parquet_sum=$(docker exec --user postgres "$container" pgvexec -no-init \
    --parquet readings=/tmp/pgvexec-ci.parquet -csv -noheader -c 'SELECT sum(value) FROM readings')
  test "$parquet_sum" = 42
fi
if [[ "$profile" == ml ]]; then
  "${psql[@]}" -c 'CREATE EXTENSION lance_tam' \
    -c 'CREATE TABLE lance_points (LIKE cluster_points) USING lance' \
    -c 'INSERT INTO lance_points SELECT * FROM cluster_points'
  test "$("${psql[@]}" -Atc "SELECT count(*) FROM vexec_cluster.kmeans('lance_points','id','v',2) WHERE cluster_id = id/5")" = 10
  "${psql[@]}" -c 'CREATE EXTENSION pg_knowledge_base' \
    -c "SELECT kb.sparql_update('INSERT DATA { <urn:model> <urn:score> 42 }')"
  score=$("${psql[@]}" -Atc "SELECT * FROM kb.sparql('SELECT ?score WHERE { <urn:model> <urn:score> ?score }') AS t(score int)")
  test "$score" = 42
  docker exec --user postgres "$container" python3 /opt/pgvexec/examples/sklearn_train.py
  docker exec --user postgres "$container" pgvexec -no-init /tmp/ml-workspace \
    --profile ml --param model_path=/tmp/vexec-sklearn-v1.joblib -bail \
    -c '.read /opt/pgvexec/examples/sklearn_buffers.sql'
  printf '%s\n' 'id,x,y' '1,3,1' '2,,4' '3,5,2' | \
    docker exec -i --user postgres "$container" pgvexec -no-init /tmp/ml-workspace \
      --schema 'id integer, x double precision, y double precision' \
      --read-csv samples=- --write-parquet /tmp/ml-predictions.parquet \
      -c 'SELECT id, sklearn_predict_buffers(x,y) AS score FROM samples'
  valid=$(docker exec --user postgres "$container" pgvexec -no-init \
    --parquet scores=/tmp/ml-predictions.parquet -csv -noheader \
    -c 'SELECT count(*)=3 AND count(score)=2 AND bool_and((score IS NULL)=(id=2))
               AND bool_and(abs(score-CASE id WHEN 1 THEN 5 WHEN 3 THEN 8 END)<1e-9)
        FROM scores')
  test "$valid" = t
  "${psql[@]}" -c 'CREATE EXTENSION plpython3u' \
    -f /opt/pgvexec/examples/sklearn.sql -f /opt/pgvexec/examples/sklearn_buffers.sql \
    -f /opt/pgvexec/examples/check_sklearn.sql
fi
