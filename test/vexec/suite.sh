#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# vexec's own regression suite (modules/vexec/sql, expected), against a
# server of the container's PostgreSQL with vexec preloaded: built, a
# server made, the suite run by PGXS's installcheck, and the server's log
# and the diffs kept in RESULTS_DIR when it is set.  vexec_testpack, the
# kernel pack of the tests (modules/vexec_testpack), is preloaded before
# vexec, which the packs' registry allows (vexec_kernels.h): vexec_packs
# binds its declarations.  vexec_test is preloaded after vexec, which it
# reaches by symbol: the batch source and sink of its access method are
# registered only then (vexec_source).  The server has an exchange area of
# two blocks (vexec.exchange_memory, M1 of pg_vector_executor.md §3.21):
# a parallel aggregation's third participant cuts its partitions from a
# segment of its own while the others take the blocks (vexec_agg).
#
#   VEXEC_PRELOAD   the server's shared_preload_libraries:
#                   vexec_testpack,vexec,vexec_test
#   VEXEC_SETTINGS  more settings for it, one a line
#   VEXEC_WITH_DUCKDB  preload and test the optional DuckDB table AM
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
"$here/build.sh" || exit 1
. "$here/lib.sh"

D="$(mktemp -d "${TMPDIR:-/tmp}/vexec-suite-XXXXXX")"
preload="${VEXEC_PRELOAD:-vexec_testpack,vexec,vexec_test}"
if [ "${VEXEC_WITH_DUCKDB:-0}" = 1 ] && [[ ,$preload, != *,vexec_duckdb,* ]]; then
	preload+=,vexec_duckdb
fi
settings=("shared_preload_libraries = '$preload'"
	"vexec.exchange_memory = 8")
while IFS= read -r line; do [ -n "$line" ] && settings+=("$line"); done <<< "${VEXEC_SETTINGS:-}"
server_init "$D" "${settings[@]}" || exit 1
server_start "$D" || { echo "the server did not start"; tail -20 "$D/log"; exit 1; }

BUILD="${VEXEC_BUILD:-/tmp/vexec-build}"
PGHOST="$D/sock" PGUSER=postgres make -C "$BUILD/modules/vexec" -s \
	PG_CONFIG="$BINDIR/pg_config" installcheck
rc=$?
if [ -n "${RESULTS_DIR:-}" ]; then
	cp -r "$BUILD/modules/vexec/results" "$RESULTS_DIR/" 2> /dev/null
	cp "$BUILD/modules/vexec/regression.diffs" "$RESULTS_DIR/" 2> /dev/null
	cp "$D/log" "$RESULTS_DIR/server.log"
fi
[ $rc -ne 0 ] && [ -f "$BUILD/modules/vexec/regression.diffs" ] && head -200 "$BUILD/modules/vexec/regression.diffs"
if [ "$rc" -eq 0 ]; then
	PGHOST="$D/sock" PGUSER=postgres PGDATABASE=contrib_regression python3 "$here/metamorphic.py" || rc=1
fi
if [ "$rc" -eq 0 ]; then
	PGHOST="$D/sock" PGUSER=postgres PGDATABASE=contrib_regression PG_BINDIR="$BINDIR" python3 "$here/remote.py" || rc=1
fi
if [ "$rc" -eq 0 ] && [ -f "$("$BINDIR/pg_config" --sharedir)/extension/file_fdw.control" ]; then
	PGHOST="$D/sock" PGUSER=postgres "$BINDIR/psql" -X -q -v ON_ERROR_STOP=1 \
		-d postgres -f "$here/fdw.sql" > /dev/null || rc=1
	[ "$rc" -ne 0 ] || echo "Foreign scan batch checks passed"
fi
if [ "$rc" -eq 0 ] && [ "${VEXEC_WITH_PYTHON:-0}" = 1 ]; then
	PGHOST="$D/sock" PGUSER=postgres make -s -C "$BUILD/modules/vexec_python" \
		PG_CONFIG="$BINDIR/pg_config" REGRESS_OPTS=--dbname=vexec_python_regression installcheck || rc=$?
fi
if [ "$rc" -eq 0 ] && [ -n "${HDBSCAN_SRC:-}" ]; then
	PGHOST="$D/sock" PGUSER=postgres make -s -C "$BUILD/modules/vexec_cluster" \
		PG_CONFIG="$BINDIR/pg_config" REGRESS_OPTS="--inputdir=test --outputdir=test --dbname=vexec_cluster_regression" installcheck || rc=$?
fi
if [ "$rc" -eq 0 ] && [ "${VEXEC_WITH_DUCKDB:-0}" = 1 ]; then
	PGHOST="$D/sock" PGUSER=postgres make -s -C "$BUILD/modules/vexec_duckdb" \
		PG_CONFIG="$BINDIR/pg_config" REGRESS_OPTS="--inputdir=test --outputdir=test --dbname=vexec_duckdb_regression" installcheck || rc=$?
fi
server_stop "$D"
exit $rc
