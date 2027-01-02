#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
set -eu
src=$1
build=$2
case "$("$3" --version)" in
    "PostgreSQL 19"*) ;;
    *) echo 'Use matching PostgreSQL 19 sources and pg_config' >&2; exit 1 ;;
esac
mkdir -p "$build"
cp "$src"/*.h "$src"/*.sql "$src"/*.control "$src/Makefile" "$build/"
for f in connection deparse option shippable; do
    cp "$src/$f.c" "$build/"
done
cp batches.inc "$build/"
awk '
    /bool[[:space:]]+eof_reached;/ { print "    bool vexec_binary;"; fields++ }
    /^static int[[:space:]]+get_batch_size_option\(Relation rel\);/ {
        print
        print "#include \"batches.inc\""
        includes++
        next
    }
    /routine->IterateForeignScan = postgresIterateForeignScan;/ {
        print "    vexec_fdw_publish_v2(&pg_batch_reader);"
        handlers++
    }
    { print }
    END { if (fields != 1 || includes != 1 || handlers != 1) exit 1 }
' "$src/postgres_fdw.c" > "$build/source.tmp"
mv "$build/source.tmp" "$build/postgres_fdw.c"
