#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Create a fresh delegated scope. systemd removes the tree when it empties.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ ${1:-} != --delegated ]]; then
    unit="vexec-resource-test-$$-$RANDOM.scope"
    exec systemd-run --user --scope --quiet --unit="$unit" -p Delegate=yes \
        "$here/cgroup.sh" --delegated "$unit"
fi
root="/sys/fs/cgroup$(sed -n 's/^0:://p' /proc/self/cgroup)"
[[ $2 == vexec-resource-test-*.scope && $root == */"$2" && $EUID != 0 ]]
mkdir "$root/baseline" "$root/batch" "$root/interactive"
echo 0 > "$root/baseline/cgroup.procs"
echo '+cpu +memory' > "$root/cgroup.subtree_control"
echo '20000 100000' > "$root/batch/cpu.max"
echo 268435456 > "$root/batch/memory.high"
# Leave interactive/cpu.max unlimited to test refusing unenforced work.
"$here/run.sh" --cgroup "$root"
[[ -z $(cat "$root/batch/cgroup.procs" "$root/interactive/cgroup.procs") ]]
