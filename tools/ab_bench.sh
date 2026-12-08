#!/usr/bin/env bash
# Alternate renders of one scene between a baseline checkout ($BASE, already built) and this one.
#   BASE=/path/to/v1.1.0 tools/ab_bench.sh <scene> <pairs> [renderer options]
# Prints "old|new <RENDER ms/frame>" per run; compare medians.
set -euo pipefail
NEW="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
: "${BASE:?set BASE to a built baseline checkout}"
scene=$1; pairs=$2; shift 2
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for _ in $(seq 1 "$pairs"); do
  for which in old new; do
    dir=$([[ $which == old ]] && echo "$BASE" || echo "$NEW")
    ms=$(cd "$dir" && ./cleverfx render "$scene" "$@" --out "$tmp/$which.mp4" 2>&1 |
         sed -n 's/.*RENDER: [0-9.]* s (\([0-9.]*\) ms\/frame.*/\1/p')
    echo "$which $ms"
  done
done
