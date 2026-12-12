#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
export CLEVER_CACHE=${CLEVER_CACHE:-"$PWD/out/cache"}
export CLEVER_BIN=${CLEVER_BIN:-${CLEVER:-"$HOME/projects/clever/worktrees/cfx3-compiler-ray/.lake/build/bin/clever"}}
"$CLEVER_BIN" check src/main.clvr
"$CLEVER_BIN" build test --release --no-lock -o out/test
for lod in near close hero; do
  ./export.sh "$PWD/out/test/$lod.bin" "$lod"
  ./export.sh "$PWD/out/test/repeat.bin" "$lod"
  cmp "out/test/$lod.bin" out/test/repeat.bin
  out/test/gulmohar_test < "out/test/$lod.bin"
  echo "Verified $lod geometry and deterministic Y-up export."
done
if head -c 12 out/test/hero.bin | out/test/gulmohar_test; then exit 1; fi
./export.sh "$PWD/out/test/variant.bin" near 4294967295
if cmp -s out/test/near.bin out/test/variant.bin; then exit 1; fi
if ./export.sh "$PWD/out/test/invalid.bin" near 4294967296; then exit 1; fi
