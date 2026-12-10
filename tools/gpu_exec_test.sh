#!/usr/bin/env bash
# Runs the v3 kernels on the local Metal GPU against the legacy kernels they replace.
# Needs out/gpu from tools/gpu_gate.sh. Legacy libraries are built from runtime/*.metal.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
OUT=out/gpu
LEG=$OUT/legacy
mkdir -p "$LEG"
[[ -f $OUT/wavefront.metallib ]] || tools/gpu_gate.sh
leg() { # src name [flags...]
  local src=$1 name=$2; shift 2
  xcrun -sdk macosx metal -O3 "$@" -c "$src" -o "$LEG/$name.air"
  xcrun -sdk macosx metallib "$LEG/$name.air" -o "$LEG/$name.metallib"
}
leg runtime/cfxtake.metal take -I runtime
leg runtime/skinning.metal skinning
leg runtime/fx_bridge.metal fx_bridge
clang -O2 -fobjc-arc -Wall -Wno-unused-variable tools/gpu_exec_test.m -framework Metal -framework Foundation -o "$OUT/gpu_exec_test"
"$OUT/gpu_exec_test" "$OUT" "$LEG"
