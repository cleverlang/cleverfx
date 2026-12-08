#!/usr/bin/env bash
# Render the confession room: the 1080p video (with the speech track muxed in) and two stills.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$here/../.."
"$here/make_assets.sh"
mkdir -p out
./cleverfx render "$here" --w 1920 --h 1080 --fps 24 --spp 48 --denoiser oidn --oidn-q high --grade film \
  --out out/v2_confession_room.mp4 \
  --dump-frame 170 out/v2_character_gesture.png \
  --dump-frame 310 out/v2_character_talking.png "$@" 2>&1 | tee out/v2_confession_room.log
