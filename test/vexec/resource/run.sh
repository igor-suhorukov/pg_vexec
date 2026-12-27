#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# One disposable stock PostgreSQL 19 node. No distributed extensions.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$here/../lib.sh"
"$BINDIR/pg_config" --version | grep '^PostgreSQL 19\.'
work="$(mktemp -d "${TMPDIR:-/tmp}/vexec-resource-XXXXXX")"
export PGHOST="$work/sock" PGPORT=5432 PGUSER=postgres PGDATABASE=postgres
unset PGOPTIONS PGHOSTADDR PGSERVICE
cleanup() {
    if [[ -f "$work/data/postmaster.pid" ]]; then
        server_stop "$work" || return 1
    fi
    if [[ ${KEEP_RESOURCE_TEST:-0} == 1 ]]; then echo "Logs in $work"; else rm -rf -- "$work"; fi
}
trap cleanup EXIT
libs=vexec
extra=()
script=local.sql
if [[ ${1:-} == --cgroup ]]; then
    extra=("vexec_resource.cgroup_root = '$2'"
           "vexec_resource.batch_controllers = 'cpu,memory'"
           "vexec_resource.interactive_controllers = 'cpu'")
    script=cgroup.sql
fi
if [[ ${WITHOUT_PROVIDER:-0} != 1 ]]; then libs+=,vexec_resource; fi
if [[ ${WITH_PARQUET:-0} == 1 ]]; then
    libs+=,vexec_parquet
    "${VPQ_PYTHON:-/opt/arrow/bin/python}" -I \
        "$here/../../../modules/vexec_parquet/test/data/make_iceberg.py" "$work"
fi
if [[ ${WITH_DUCKDB:-0} == 1 ]]; then libs+=,vexec_duckdb; fi
if [[ ${WITH_PGVECTOR:-0} == 1 ]]; then libs+=,vexec_pgvector; fi
server_init "$work" "shared_preload_libraries = '$libs'" "vexec.mode = 'auto'" \
    "max_parallel_workers_per_gather = 0" "plpgsql.check_asserts = on" \
    "statement_timeout = '30s'" "vexec_resource.batch_slots = 1" \
    "vexec_resource.interactive_memory_kb = 64" "${extra[@]}"
server_start "$work" || { tail -30 "$work/log"; exit 1; }
inc="$("$BINDIR/pg_config" --includedir-server)"
cc -Werror -fPIC -shared -I"$inc" -I"$inc/extension/vexec" \
    "$here/probe.c" -o "$work/probe.so"
"$BINDIR/psql" -X -q -v ON_ERROR_STOP=1 -v library="$work/probe.so" \
    -v no_provider="${WITHOUT_PROVIDER:-0}" -v parquet="${WITH_PARQUET:-0}" \
    -v duckdb="${WITH_DUCKDB:-0}" -v cluster="${WITH_CLUSTER:-0}" \
    -v pgvector="${WITH_PGVECTOR:-0}" -v meta="$work/iceberg/metadata/table.metadata.json" \
    -f "$here/$script"
