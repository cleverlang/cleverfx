#!/usr/bin/env bash
# CleverFX build. Produces:
#   out/cleverfx_core                         CleverLang scene parser + SAH BVH + blue-noise exporter (release)
#   out/build/cleverfx_rt.metallib            CleverLang renderPass_k0 (software BVH, constant scene buffer)
#   out/build/cleverfx_gbuf.metallib          CleverLang renderPrimaryGbuf_k2 (software BVH)
#   out/build/cleverfx_rt_hwrt.metallib       renderPass_k0 on Apple Silicon hardware RT
#   out/build/cleverfx_gbuf_hwrt.metallib     renderPrimaryGbuf_k2 on hardware RT
#   out/build/cleverfx_{rt,gbuf}_plain.metallib  hardware kernels for scenes without water waves
#   out/build/cleverfx_wavefront.metallib     compact HW-RT wavefront backend
#   out/build/cleverfx_{rt,gbuf,wavefront}_mesh.metallib  corresponding HW-RT mesh variants
#   out/build/cleverfx_optics{,_mesh}.metallib optical megakernel and wavefront pipelines
#   out/build/cleverfx_fx_bridge.metallib     MetalFX/OIDN packing, adaptive sampler, tonemap & film grade
#   out/build/cleverfx_take.metallib          .cfxtake BodyPose48 -> dynamic TLAS instance streaming
#   out/build/cleverfx_skinning.metallib      glTF morph targets + linear-blend skinning (characters)
#   out/build/cleverfx_volume.metallib        .cfxvol majorant grids + impact dust-puff bake (volumes)
#   out/build/live/*.metallib                 CleverLang path tracer of the live renderer (wavefront, present)
#   out/cleverfx-live                         portable warm renderer over hal/ (cleverfx live)
#   out/cleverfx-rt                           Metal 4 + OIDN/MetalFX + VideoToolbox renderer
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

CLEVER=${CLEVER_BIN:-$(command -v clever || true)}
[[ -n "$CLEVER" && -x "$CLEVER" ]] || { echo "build.sh: CleverLang compiler not found (set CLEVER_BIN or install clever on PATH)" >&2; exit 1; }

B=out/build
mkdir -p "$B"

echo "[1/5] cleverfx_core (clever build --release)..."
"$CLEVER" build engine --target exe --release --no-lock -o "$B/core" >/dev/null
cp "$B/core/cleverfx_rt" out/cleverfx_core

echo "[2/5] Emitting Metal kernels and moving the scene buffer to constant address space..."
"$CLEVER" metal engine/src/main.clvr --msl -o "$B/all_kernels.metal"
python3 runtime/mesh_variant.py engine "$B/mesh_engine"
"$CLEVER" metal "$B/mesh_engine/src/main.clvr" --msl -o "$B/mesh_all_kernels.metal"
python3 - "$B" << 'EOF'
import sys
b = sys.argv[1]
marker = "// Clever kernel "

def upgrade_constant_scene(code, entry_prefix):
    # buffer(1) holds the read-only 256 KB scene + BVH + blue-noise words
    code = code.replace("device uint* clv_b1 [[buffer(1)]]", "constant uint* clv_b1 [[buffer(1)]]")
    out = []
    for line in code.splitlines():
        if entry_prefix in line:
            # first device uint* is the output buffer, the second is the scene
            i1 = line.find("device uint*")
            if i1 != -1:
                i2 = line.find("device uint*", i1 + 12)
                if i2 != -1:
                    line = line[:i2] + "constant uint*" + line[i2 + 12:]
            out.append(line)
        elif "kernel void " in line:
            out.append(line)
        else:
            # every helper takes only the read-only scene buffer as device uint*
            out.append(line.replace("device uint*", "constant uint*"))
    return "\n".join(out) + "\n"

for prefix in ("", "mesh_"):
    parts = open(f"{b}/{prefix}all_kernels.metal").read().split(marker)
    assert len(parts) == 4, f"expected 3 kernels, found {len(parts) - 1}"
    assert "renderPass_k0" in parts[1] and "renderPrimaryGbuf_k2" in parts[3]
    open(f"{b}/{prefix}cleverfx_rt.metal", "w").write(upgrade_constant_scene(marker + parts[1], "clv_f0_gpu_0_"))
    open(f"{b}/{prefix}cleverfx_gbuf.metal", "w").write(upgrade_constant_scene(marker + parts[3], "clv_f0_gpu_2_"))
EOF

MFLAGS="-O3 -fno-fast-math -fmetal-math-mode=safe -ffp-contract=fast"
metallib() { # src.metal name [flags...]
  local src=$1 name=$2; shift 2
  xcrun -sdk macosx metal "$@" -c "$src" -o "$B/$name.air"
  xcrun -sdk macosx metallib "$B/$name.air" -o "$B/$name.metallib"
}

echo "[3/5] Compiling software-BVH and fx-bridge Metal libraries..."
metallib "$B/cleverfx_rt.metal"   cleverfx_rt   $MFLAGS
metallib "$B/cleverfx_gbuf.metal" cleverfx_gbuf $MFLAGS
metallib runtime/fx_bridge.metal  cleverfx_fx_bridge -O3
metallib runtime/cfxtake.metal    cleverfx_take -O3 -I runtime
metallib runtime/skinning.metal   cleverfx_skinning -O3
metallib runtime/volume.metal     cleverfx_volume -O3 -I runtime

echo "[4/5] Hardware-RT transform + Metal libraries..."
python3 runtime/hwrt_xform.py "$B/cleverfx_rt.metal"   "$B/cleverfx_rt_hwrt.metal"   rt "$B/wavefront_helpers.h"
python3 runtime/hwrt_xform.py "$B/cleverfx_gbuf.metal" "$B/cleverfx_gbuf_hwrt.metal" gbuf
metallib "$B/cleverfx_rt_hwrt.metal"   cleverfx_rt_hwrt   $MFLAGS
metallib "$B/cleverfx_gbuf_hwrt.metal" cleverfx_gbuf_hwrt $MFLAGS
metallib "$B/cleverfx_rt_hwrt.metal"   cleverfx_rt_plain   $MFLAGS -DCFX_PLAIN_GLASS=1
metallib "$B/cleverfx_gbuf_hwrt.metal" cleverfx_gbuf_plain $MFLAGS -DCFX_PLAIN_GLASS=1

metallib runtime/wavefront.metal cleverfx_wavefront $MFLAGS -I "$B"
python3 runtime/hwrt_xform.py "$B/mesh_cleverfx_rt.metal" "$B/cleverfx_rt_mesh.metal" rt "$B/wavefront_mesh_helpers.h" --mesh
python3 runtime/hwrt_xform.py "$B/mesh_cleverfx_gbuf.metal" "$B/cleverfx_gbuf_mesh.metal" gbuf --mesh
metallib "$B/cleverfx_rt_mesh.metal" cleverfx_rt_mesh $MFLAGS -I runtime
metallib "$B/cleverfx_gbuf_mesh.metal" cleverfx_gbuf_mesh $MFLAGS -I runtime -DMESH_SURFACE_NOINLINE=1
metallib runtime/wavefront.metal cleverfx_wavefront_mesh $MFLAGS -I "$B" -I runtime -DHWRT_MESH=1
metallib runtime/wavefront.metal cleverfx_optics $MFLAGS -std=metal3.1 -DCFX_OPTICS=1 -I "$B"
metallib runtime/wavefront.metal cleverfx_optics_mesh $MFLAGS -std=metal3.1 -DCFX_OPTICS=1 -DHWRT_MESH=1 -I "$B" -I runtime

echo "[canvas2d] CleverLang 2D canvas kernel (Metal + WGSL) and MSDF font atlas..."
tools/gen_faces.sh   # TrueType -> src/font/faces_data.clvr (CleverLang font_bake)
"$CLEVER" metal src/canvas2d/gpu/gpu.clvr --msl -o "$B/canvas2d.metal"
metallib "$B/canvas2d.metal" cleverfx_canvas2d $MFLAGS -Wno-unused-function
"$CLEVER" wgsl src/canvas2d/gpu/gpu.clvr -o "$B/canvas2d.wgsl"
"$CLEVER" c tools/canvas2d_bake/src/main.clvr --exe -o "$B/canvas2d_bake" >/dev/null
"$B/canvas2d_bake" < /dev/null > "$B/canvas2d_atlas.bin"

echo "[5/5] Linking out/cleverfx-rt (Metal 4 + MetalFX + VideoToolbox)..."
clang -O2 -fobjc-arc -Wall -Wno-deprecated-declarations -Iruntime runtime/cleverfx_rt.m \
  -Wl,-rpath,@executable_path/../lib -Wl,-rpath,@executable_path/lib \
  -framework Metal -framework MetalFX -framework CoreVideo -framework VideoToolbox \
  -framework AVFoundation -framework CoreMedia -framework Foundation -framework CoreGraphics -framework CoreText -framework ImageIO -lz \
  -o out/cleverfx-rt

echo "[live] Pure CleverLang path tracer and out/cleverfx-live (live/ + thin Metal HAL)..."
mkdir -p "$B/live"
for m in wavefront present; do
  "$CLEVER" metal "engine/src/gpu/$m.clvr" --msl -o "$B/live/$m.metal" --emit-reflection "$B/live/$m.msl.json"
  xcrun -sdk macosx metal -O3 -c "$B/live/$m.metal" -o "$B/live/$m.air"
  xcrun -sdk macosx metallib "$B/live/$m.air" -o "$B/live/$m.metallib"
done
cp "$B/canvas2d_atlas.bin" "$B/live/"
JSONC=$(pkg-config --variable=libdir json-c)/libjson-c.a
[[ -f "$JSONC" ]] || { echo "build.sh: json-c is missing (brew install json-c)" >&2; exit 1; }
LIVE_FLAGS="-O2 -Wall -Wno-misleading-indentation -Ihal/include -Ihal/common $(pkg-config --cflags json-c)"
clang $LIVE_FLAGS -std=gnu11 -c hal/common/hal_common.c -o "$B/live/hal_common.o"
clang $LIVE_FLAGS -fobjc-arc -c hal/metal4/hal_metal.m -o "$B/live/hal_metal.o"
clang -O2 -Wall -fobjc-arc -c hal/render/movie.m -o "$B/live/movie.o"
"$CLEVER" c live/src/main.clvr --caps=host --exe -o out/cleverfx-live \
  --link "$B/live/hal_common.o" --link "$B/live/hal_metal.o" --link "$B/live/movie.o" \
  --link "$JSONC" --link -Wl,-framework,Metal,-framework,MetalFX,-framework,AVFoundation,-framework,CoreMedia,-framework,CoreVideo,-framework,Foundation,-framework,CoreGraphics,-framework,Accelerate

echo "[import] out/cleverfx-import (native pure-CleverLang .blend SDNA importer, zero Blender)..."
mkdir -p "$B/importer"
"$CLEVER" build src/importer --target exe --release --no-lock -o "$B/importer"
cp "$B/importer/blendimport" out/cleverfx-import

echo "[host] out/cleverfx-cli (lint, ask, session, mcp, probe: CleverLang, cli/)..."
mkdir -p out/build/cli
CLEVER_TV=off "$CLEVER" build cli --target exe --release --no-lock -o out/build/cli
cp out/build/cli/cleverfx_cli out/cleverfx-cli

ls -l out/cleverfx_core out/cleverfx-live out/cleverfx-import out/cleverfx-cli out/cleverfx-rt "$B"/*.metallib | awk '{printf "  %8d  %s\n", $5, $NF}'
echo "build.sh: done"
