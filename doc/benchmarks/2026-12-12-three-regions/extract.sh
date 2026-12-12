#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Arguments are the local map directory and a fresh output directory.
set -euo pipefail
map=$1
out=$2
mkdir -p "$out"
osmium sort "$map/berlin/metro/2026-10-31/subways.osm" -o "$out/berlin.pbf"
for city in berlin moscow; do
    file="$out/berlin.pbf"
    if [ "$city" = moscow ]; then file="$map/moscow/moscow-261028.osm.pbf"; fi
    osmium export -f pg -a id --geometry-types linestring -n "$file" > "$out/$city.pg"
    osmium cat -t way -f opl "$file" | awk '{
        sub(/^w/,"",$1)
        sub(/^N/,"",$NF)
        gsub(/n/,"",$NF)
        print $1 "\t{" $NF "}"
    }' > "$out/$city.refs"
done
