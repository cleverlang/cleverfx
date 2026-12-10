#!/usr/bin/env bash
# Build the cfx-nedo plugin:
#   src/gpu/*.clvr --(CleverLang stages compiler)--> out/<module>.metal + out/<module>.msl.json
#   out/*.metal --(xcrun metal)--> .air --(metallib)--> out/nedo_step.metallib
#   host/nedo_sim.m --(clang)--> out/nedo_sim
# Generated MSL is concatenated (for reading) into out/nedo_step.metal.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"
STAGES=${CLEVER_STAGES_BIN:-/Users/betterclever/projects/clever/worktrees/gpu-graphics-stages/.lake/build/bin/clever}
[[ -x "$STAGES" ]] || { echo "cfx-nedo: CleverLang stages compiler not found at $STAGES (set CLEVER_STAGES_BIN)" >&2; exit 1; }
OUT=out
mkdir -p "$OUT/metal-cache"
MODULES=(${NEDO_MODULES:-network energy collision})
# -Wno-parentheses-equality: the compiler emits `if ((a == b))`. Strict IEEE math, matching the
# PyTorch / Warp references (no fast-math reassociation).
MFLAGS=(-Werror -Wno-parentheses-equality -O3 -fno-fast-math -fmodules-cache-path="$OUT/metal-cache")
airs=()
: > "$OUT/nedo_step.metal"
for m in "${MODULES[@]}"; do
  "$STAGES" check "src/gpu/$m.clvr" > /dev/null
  "$STAGES" metal "src/gpu/$m.clvr" --msl -o "$OUT/$m.metal" --emit-reflection "$OUT/$m.msl.json"
  xcrun -sdk macosx metal "${MFLAGS[@]}" -c "$OUT/$m.metal" -o "$OUT/$m.air"
  airs+=("$OUT/$m.air")
  { echo "// ===== module $m (generated from src/gpu/$m.clvr) ====="; cat "$OUT/$m.metal"; } >> "$OUT/nedo_step.metal"
done
xcrun -sdk macosx metallib "${airs[@]}" -o "$OUT/nedo_step.metallib"
clang -O2 -fobjc-arc -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
  host/nedo_sim.m -framework Metal -framework Foundation -o "$OUT/nedo_sim"
echo "cfx-nedo: built $OUT/nedo_step.metallib (${MODULES[*]}) and $OUT/nedo_sim"
