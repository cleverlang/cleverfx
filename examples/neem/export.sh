#!/bin/bash
set -euo pipefail
[[ $# -ge 1 && $# -le 3 && $1 == /* ]] || { echo "Usage: $0 /absolute/file.bin [near|mid|hero|court] [u32-seed]" >&2; exit 64; }
cd "$(dirname "$0")"
case ${2:-near} in
  court) level='\3';;
  near) level='\1';;
  mid) level='\2';;
  hero) level='\0';;
  *) echo 'Expected near, mid or hero' >&2; exit 64;;
esac
export CLEVER_CACHE=${CLEVER_CACHE:-"$PWD/out/cache"}
compiler=${CLEVER_BIN:-${CLEVER:-"$HOME/projects/clever/worktrees/cfx3-compiler-ray/.lake/build/bin/clever"}}
"$compiler" build export --release --no-lock -o out/export >&2
mkdir -p "$(dirname "$1")"
tmp=$(mktemp "$1.XXXXXXXX")
trap 'rm -f "$tmp"' EXIT
printf '%b%s' "$level" "${3:-73}" | out/export/neem_export > "$tmp"
mv "$tmp" "$1"
