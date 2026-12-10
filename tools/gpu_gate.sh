#!/usr/bin/env bash
# CleverFX v3 GPU gate: every pure-CleverLang shader module in engine/src/gpu through
#   clever check -> clever metal --msl --emit-reflection -> xcrun metal -Werror -c (.air) -> metallib
#   clever spirv --emit-reflection -> spirv-val --target-env vulkan1.3
# then the ABI check against the wire contracts, and out/gpu/summary.json for DONE.md.
# Outputs: out/gpu/<module>.{metal,msl.json,air,metallib,spv,spv.json}
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

STAGES=/Users/betterclever/projects/clever/worktrees/gpu-graphics-stages
CLEVER=${CLEVER_STAGES_BIN:-$STAGES/.lake/build/bin/clever}
SPIRV_VAL=${SPIRV_VAL:-$(command -v spirv-val || echo "$STAGES/out/khronos/build/spirv-val")}
[[ -x "$CLEVER" ]] || { echo "gpu_gate: CleverLang stages compiler not found at $CLEVER" >&2; exit 1; }
[[ -x "$SPIRV_VAL" ]] || { echo "gpu_gate: spirv-val not found (set SPIRV_VAL)" >&2; exit 1; }

SRC=engine/src/gpu
OUT=out/gpu
mkdir -p "$OUT/metal-cache"
MODULES=(types adapters shading dynamic_scene post wavefront)
MFLAGS=(-Werror -O3 -fmodules-cache-path="$OUT/metal-cache")

for m in "${MODULES[@]}"; do
  f="$SRC/$m.clvr"
  printf '%-14s ' "$m"
  "$CLEVER" check "$f" >/dev/null
  "$CLEVER" metal "$f" --msl -o "$OUT/$m.metal" --emit-reflection "$OUT/$m.msl.json"
  xcrun -sdk macosx metal "${MFLAGS[@]}" -c "$OUT/$m.metal" -o "$OUT/$m.air"
  xcrun -sdk macosx metallib "$OUT/$m.air" -o "$OUT/$m.metallib"
  "$CLEVER" spirv "$f" -o "$OUT/$m.spv" --emit-reflection "$OUT/$m.spv.json"
  "$SPIRV_VAL" --target-env vulkan1.3 "$OUT/$m.spv"
  echo "check ok  msl+air ok  spirv ok  spirv-val ok"
done

python3 tools/gpu_abi_check.py "$OUT"

python3 - "$SRC" "$OUT" "${MODULES[@]}" > "$OUT/summary.json" << 'EOF'
import json, os, sys
src, out, mods = sys.argv[1], sys.argv[2], sys.argv[3:]
summary = {}
for m in mods:
    lines = open(f"{src}/{m}.clvr").read().splitlines()
    msl = json.load(open(f"{out}/{m}.msl.json"))
    spv = json.load(open(f"{out}/{m}.spv.json"))
    entries = []
    for e in msl["entryPoints"]:
        entries.append({"name": e["name"], "source": e["sourceName"], "stage": e["stage"],
                        "workgroup": e.get("workgroupSize"), "sharedBytes": e.get("workgroupStorageBytes", 0),
                        "bindings": [(b["binding"], b["kind"], b["name"], b["access"]) for b in e.get("bindings", [])]})
    summary[m] = {
        "lines": len(lines),
        "code_lines": sum(1 for l in lines if l.strip() and not l.strip().startswith("//")),
        "msl_bytes": os.path.getsize(f"{out}/{m}.metal"),
        "air_bytes": os.path.getsize(f"{out}/{m}.air"),
        "metallib_bytes": os.path.getsize(f"{out}/{m}.metallib"),
        "spv_bytes": os.path.getsize(f"{out}/{m}.spv"),
        "raytracing": msl.get("requiresRaytracing", False),
        "vulkan_extensions": spv.get("requiredExtensions", []),
        "records": len(msl.get("structs", [])),
        "entries": entries,
    }
json.dump(summary, sys.stdout, indent=1)
EOF
echo "gpu_gate: all ${#MODULES[@]} modules passed; summary in $OUT/summary.json"
