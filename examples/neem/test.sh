#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
export CLEVER_CACHE=${CLEVER_CACHE:-"$PWD/out/cache"}
export CLEVER_BIN=${CLEVER_BIN:-${CLEVER:-"$HOME/projects/clever/worktrees/cfx3-compiler-ray/.lake/build/bin/clever"}}
"$CLEVER_BIN" check src/main.clvr
"$CLEVER_BIN" build test --release --no-lock -o out/test
for lod in mid near hero; do
  ./export.sh "$PWD/out/test/$lod.bin" "$lod"
  ./export.sh "$PWD/out/test/repeat.bin" "$lod"
  cmp "out/test/$lod.bin" out/test/repeat.bin
  out/test/neem_test < "out/test/$lod.bin"
  echo "Verified $lod geometry and deterministic Y-up export."
done
if head -c 12 out/test/hero.bin | out/test/neem_test; then exit 1; fi
