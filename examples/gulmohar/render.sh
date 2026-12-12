#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
output="$PWD/examples/gulmohar/out"
mkdir -p "$output"
export CLEVER_CACHE=${CLEVER_CACHE:-"$output/cache"}
export CLEVER_BIN=${CLEVER_BIN:-${CLEVER:-"$HOME/projects/clever/worktrees/cfx3-compiler-ray/.lake/build/bin/clever"}}
export OIDN_LIB=${OIDN_LIB:-/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib}
lod=${1:-hero}
case $lod in
  hero) scene=examples/gulmohar;;
  near|close) scene=examples/gulmohar/$lod;;
  *) echo 'Expected hero, near or close' >&2; exit 64;;
esac
./cleverfx render "$scene" --frames 1 --w 1536 --h 1152 --spp 32 --wavefront \
  --temporal 0 --strict --adaptive 0 --grade agx --exposure 1.55 --denoiser oidn \
  --dump-frame 0 "$output/$lod.png" --out "$output/$lod.mp4"
