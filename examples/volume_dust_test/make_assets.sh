#!/usr/bin/env bash
# Builds examples/volume_dust_test/assets (gitignored): CC0 Poly Haven PBR maps, the 128^3
# CFXV0001 plume (48 frames @ 24 fps, +Y up) and the multi-material take + impact table.
set -euo pipefail
cd "$(dirname "$0")/../.."
A=examples/volume_dust_test/assets
mkdir -p "$A" out
python3 tools/fetch_polyhaven.py "$A" rock_boulder_dry:1k mossy_rock:1k old_planks_02:1k \
  concrete_wall_001:1k rock_face:2k rock_ground:1k
clang -O3 -o out/gen_cfxvol_plume tools/gen_cfxvol_plume.c -lm
[[ -s "$A/plume_128.cfxvol" ]] || out/gen_cfxvol_plume "$A/plume_128.cfxvol" 128 128 128 48 24
python3 tools/gen_material_take.py --out "$A"
