#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run unmodified upstream TAP, including the pg_dump calls from pg_dumpall
# (which looks for pg_dump beside its own executable, not on PATH).
set -euo pipefail
src=$1
config=$2
bin=$("$config" --bindir)
export PG_REGRESS=$(dirname "$("$config" --pgxs)")/../test/regress/pg_regress
export LD_LIBRARY_PATH="$("$config" --libdir)${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
work=$(mktemp -d "$PWD/build/tap.XXXXXXXX")
cp pg_dump_parquet "$work/pg_dump"
cp "$bin/pg_dumpall" "$work/"
export PATH="$work:$bin:$PATH" TESTDATADIR="$work/tmp" TESTLOGDIR="$work/log"
export PGPORT=65432 GZIP_PROGRAM=gzip LZ4=lz4 ZSTD=zstd TAR=tar with_icu=no
if grep -q '^#define USE_ICU 1' "$("$config" --includedir)/pg_config.h"; then
    with_icu=yes
fi
echo "Running PostgreSQL pg_dump tests with $(command -v pg_dump)"
cd "$src/src/bin/pg_dump"
prove -I "$src/src/test/perl" -I . t/*.pl
