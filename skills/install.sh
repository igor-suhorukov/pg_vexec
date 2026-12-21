#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Install the shared pgvexec skill without replacing a local copy.
set -eu

usage() {
    echo "Usage: $0 {codex|claude-code|qwen-code|opencode|antigravity} [--project DIR]"
}

case ${1-} in
    -h|--help) usage; exit 0 ;;
esac

if [ "$#" -eq 1 ]; then
    root=${HOME:?Set HOME for a user installation}
    case "$1" in
        codex)       base=$root/.agents ;;
        claude-code) base=${CLAUDE_CONFIG_DIR:-$root/.claude} ;;
        qwen-code)   base=$root/.qwen ;;
        opencode)    base=${XDG_CONFIG_HOME:-$root/.config}/opencode ;;
        antigravity) base=$root/.gemini/config ;;
        *) usage >&2; exit 2 ;;
    esac
elif [ "$#" -eq 3 ] && [ "$2" = --project ]; then
    root=$(CDPATH= cd -- "${3:?Missing project directory}" && pwd)
    case "$1" in
        codex|antigravity) base=$root/.agents ;;
        claude-code)       base=$root/.claude ;;
        qwen-code)         base=$root/.qwen ;;
        opencode)          base=$root/.opencode ;;
        *) usage >&2; exit 2 ;;
    esac
else
    usage >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/pgvexec" && pwd)
dest=$base/skills/pgvexec
mkdir -p "$base/skills"
mkdir "$dest"
cp -R "$source_dir/." "$dest/"
printf 'Installed pgvexec in %s\n' "$dest"
