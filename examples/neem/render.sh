#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
output="$PWD/examples/neem/out"
mkdir -p "$output"
export CLEVER_CACHE=${CLEVER_CACHE:-"$output/cache"}
export CLEVER_BIN=${CLEVER_BIN:-${CLEVER:-"$HOME/projects/clever/worktrees/cfx3-compiler-ray/.lake/build/bin/clever"}}
export OIDN_LIB=${OIDN_LIB:-/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib}
./cleverfx render examples/neem --frames 1 --w 1536 --h 1536 --spp 48 --wavefront \
  --temporal 0 --strict --adaptive 0 --grade agx --exposure 1.55 --denoiser oidn \
  --dump-frame 0 "$output/wave.png" --out "$output/wave.mp4"
