#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# One independent capture, using an installed PostgreSQL 19, vexec and pg_otel_probe.
# See profile_optimizer.md for the corresponding advisor and verification commands.
set -euo pipefail
umask 077
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$here/lib.sh"
: "${PROBE_SRC:?Set PROBE_SRC to the probe checkout containing tools/capture.py}"
[ "$#" -ge 3 ] || { echo "usage: $0 OUTPUT off|auto|force PACK... [--source PATH] [--tests DIR]" >&2; exit 2; }
mode=$2
case "$mode" in off|auto|force) ;; *) echo "unknown vexec.mode $mode" >&2; exit 2 ;; esac
profile=${VEXEC_PROFILE_WORK:-on}
case "$profile" in on|off) ;; *) echo "VEXEC_PROFILE_WORK must be on or off" >&2; exit 2 ;; esac
mkdir "$1"
out="$(cd "$1" && pwd)"
shift 2
dir=$(mktemp -d)
cleanup() {
    if [ -f "$dir/data/postmaster.pid" ]; then
        server_stop "$dir" || return 1
    fi
    if [ -f "$dir/log" ]; then cp "$dir/log" "$out/server.log"; fi
    if [ -f "$dir/data/pg_otel_probe/agent.log" ]; then
        cp "$dir/data/pg_otel_probe/agent.log" "$out/agent.log"
    fi
    rm -rf "$dir"
}
trap cleanup EXIT
python3 "$here/profile_optimizer.py" generate "$dir" "$@" > "$out/cases.csv"
preload=vexec
if compgen -G "$dir/du_*.sql" >/dev/null; then preload+=,vexec_duckdb; fi
unset PGHOSTADDR PGSERVICE PGOPTIONS
export PATH="$BINDIR:$PATH" PGHOST="$dir/sock" PGUSER=postgres PGDATABASE=ports PGPORT=5432
mkdir "$out/parquet"
server_init "$dir" "shared_preload_libraries='$preload,pg_otel_probe'" \
    "vexec.mode=$mode" "vexec.profile_work=$profile" "max_parallel_workers_per_gather=0" "jit=off" "compute_query_id=on" \
    "track_io_timing=on" "pg_otel_probe.profile=development" "pg_otel_probe.enable_otlp=off" \
    "pg_otel_probe.query_records=off" "pg_otel_probe.ring_size='256MB'" \
    "pg_otel_probe.host_metrics_lock_path='$dir/host.lock'" \
    "pg_otel_probe.parquet_dir='${out//\'/\'\'}/parquet'"
server_start "$dir" || { tail -20 "$dir/log"; exit 1; }
sql() { psql -XqAt -v ON_ERROR_STOP=1 -c "$1"; }
PGDATABASE=postgres sql 'CREATE DATABASE ports'
sql 'CREATE EXTENSION pg_otel_probe; CREATE EXTENSION vexec'
if [[ $preload == *,vexec_duckdb ]]; then sql 'CREATE EXTENSION vexec_duckdb'; fi
for i in {1..100}; do
    if [ "$(sql "SELECT count(*) FROM otel_probe.stats() WHERE name='ring.consumer.parquet.lag'")" -gt 0 ]; then break; fi
    if [ "$i" -eq 100 ]; then echo "Probe agent unavailable" >&2; exit 1; fi
    sleep 0.1
done
metadata=()
if [[ -n ${PROBE_REVISION:-} ]]; then metadata+=(--probe-revision "$PROBE_REVISION"); fi
if [[ -n ${VEXEC_REVISION:-} ]]; then metadata+=(--engine-revision "$VEXEC_REVISION"); fi
python3 "$PROBE_SRC/tools/capture.py" begin "$out/parquet" --require-drain \
    --workload optimizer --run "$(basename "$out")" "${metadata[@]}"
for path in "$dir"/*.sql; do
    echo "Running $(basename "$path")"
    psql -XqAt -v ON_ERROR_STOP=1 -c "SET statement_timeout='30s'" -f "$path" > /dev/null
done
python3 "$PROBE_SRC/tools/capture.py" end "$out/parquet"
