#!/usr/bin/env bash
# Fast iteration: rebuild only the fx-bridge Metal library and relink out/cleverfx-rt.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
B=out/build
xcrun -sdk macosx metal -O3 -c runtime/fx_bridge.metal -o "$B/cleverfx_fx_bridge.air"
xcrun -sdk macosx metallib "$B/cleverfx_fx_bridge.air" -o "$B/cleverfx_fx_bridge.metallib"
clang -O2 -fobjc-arc -Wall -Wno-deprecated-declarations -Iruntime runtime/cleverfx_rt.m \
  -framework Metal -framework MetalFX -framework CoreVideo -framework VideoToolbox \
  -framework AVFoundation -framework CoreMedia -framework Foundation -framework CoreGraphics -framework CoreText -framework ImageIO -lz \
  -o out/cleverfx-rt
