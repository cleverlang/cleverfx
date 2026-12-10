#!/usr/bin/env bash
# Lane 4 stills (BENCH_RESTIR_OPENPBR.md): the Lamp Hall at 8 spp with ReSTIR DI and light-traced
# caustics, and the release hero's prism caustics at 128 spp, light traced and path traced, under AgX.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$here/../.."
python3 "$here/make_assets.py"
result="$PWD/out/lane4"
mkdir -p "$result"
still=(--w 1920 --h 1080 --frames 1 --grade agx --denoiser oidn --no-overlay)
./cleverfx render "$here" "${still[@]}" --spp 8 --restir di --out "$result/lamp_hall.mp4" \
  --dump-frame 0 "$result/lamp_hall_8spp_restir_agx.png"
./cleverfx render examples/v2_release_hero.clvr "${still[@]}" --spp 128 --out "$result/hero.mp4" \
  --dump-frame 0 "$result/hero_lt128_agx.png"
./cleverfx render examples/v2_release_hero.clvr "${still[@]}" --spp 128 --caustics path --out "$result/hero.mp4" \
  --dump-frame 0 "$result/hero_pt128_agx.png"
