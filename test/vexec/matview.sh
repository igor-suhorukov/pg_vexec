#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Run in the vanilla Parquet test image via test/vexec/run.sh matview.
# Three clusters with separate data directories, one PostgreSQL build.
set -eu
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$here/lib.sh"
"$here/build.sh"
module="${VEXEC_BUILD:-/tmp/vexec-build}/modules/vexec_matview"
work="$(mktemp -d "${TMPDIR:-/tmp}/matview-XXXXXX")"
export PGUSER=postgres

for config in standalone vector parquet; do
	dir="$work/$config"
	opts=""
	am=heap
	unset PGOPTIONS
	case "$config" in
		standalone) libs="" ;; # LOAD in each reader, no shared preload
		vector) libs="vexec,vexec_matview" ;;
		parquet) libs="vexec,vexec_parquet,vexec_matview" ;;
	esac
	echo "== vexec_matview on $config"
	server_init "$dir" "shared_preload_libraries = '$libs'"
	server_start "$dir" || { tail -30 "$dir/log"; exit 1; }
	trap 'server_stop "$dir"' EXIT
	export PGHOST="$dir/sock"
	psql=("$BINDIR/psql" -X -q -v ON_ERROR_STOP=1 -d postgres)
	if [ "$config" != standalone ]; then
		"${psql[@]}" -c 'CREATE EXTENSION vexec'
		opts="--load-extension=vexec"
		export PGOPTIONS="-c vexec.mode=force"
	fi
	if [ "$config" = parquet ]; then
		"${psql[@]}" -c 'CREATE EXTENSION vexec_parquet'
		am=vexec_parquet
		opts+=" --load-extension=vexec_parquet"
	fi
	make -s -C "$module" PG_CONFIG="$BINDIR/pg_config" installcheck \
		REGRESS_OPTS="$opts" ISOLATION_OPTS="$opts"
	"${psql[@]}" -v am="$am" -f "$here/matview_compare.sql"
	"${psql[@]}" -f "$module/sql/maintenance_compare.sql"
	"${psql[@]}" -f "$module/sql/external_delta.sql"
	if [ "$config" = vector ]; then
		"${psql[@]}" -f "$here/fdw.sql"
		"${psql[@]}" -v test_batches=1 -f "$module/sql/external_fdw.sql"
		"${psql[@]}" -v test_batches=1 -f "$module/sql/remote_version.sql"
	elif [ "$config" = standalone ]; then
		"${psql[@]}" -f "$module/sql/external_fdw.sql"
		"${psql[@]}" -f "$module/sql/remote_version.sql"
	fi
	if [ "$config" = parquet ]; then
		"${psql[@]}" -v target=vexec_parquet -f "$module/sql/managed_target.sql"
		bash "$here/matview_external.sh"
	fi
	server_stop "$dir"
	trap - EXIT
done
