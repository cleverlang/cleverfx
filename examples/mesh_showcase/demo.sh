#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$here/../.."
assets="$here/assets"
result="$PWD/out/mesh_showcase"
mkdir -p "$result"

mode=${1:-all}
case "$mode" in all|showcase|bench|test) ;; *) echo "usage: $0 [all|showcase|bench|test]" >&2; exit 2 ;; esac
python3 "$here/make_assets.py"

run() {
  local tag=$1 scene=$2; shift 2
  ./cleverfx render "$scene" --out "$result/$tag.mp4" "$@" 2>&1 | tee "$result/$tag.log"
}

different() {
  if cmp -s "$result/$1.ppm" "$result/$2.ppm"; then
    echo "expected different frames for $1 and $2" >&2
    exit 1
  fi
}

if [[ "$mode" == all || "$mode" == test ]]; then
  cat > "$assets/overrides.cfx" <<'SCENE'
camera pos 0 -6 2.8 target 0 0 1.2 lens 44
sky zenith 0.3 0.33 0.4 nadir 0.06 0.07 0.1
material floor plastic col 0.16 0.16 0.18 rough 0.42
material object plastic col 0.9 0.93 0.97 rough 0.85
material light emit emit 11 10 9
box lo -20 -20 -0.25 hi 20 20 0 mat floor
rect c -2 -2 5 u 2 0 0 v 0 1.4 0 mat light light rad 11 10 9 nocam
mesh path low.obj pos 0 0 1.25 mat object tex checker.png norm normal.png rough roughness.png
SCENE
  sed 's/normal.png/flat-normal.png/' "$assets/overrides.cfx" > "$assets/flat-normal.cfx"
  sed '/^mesh /s/$/ nosmooth/' "$assets/overrides.cfx" > "$assets/faceted.cfx"
  printf '%s\n' '{"frame":0,"objs":[]}' > "$assets/rest.jsonl"
  printf '%s\n' '{"frame":0,"objs":[{"i":2,"pos":[0.5,0,0.25],"rot":[0,0.5,0.45],"scale":[0.8,1,1.1],"col":[0.55,1,0.8],"em":[0,0,0],"rough":0.5}]}' > "$assets/pose.jsonl"
  raw=(--w 384 --h 216 --spp 12 --adaptive 0 --denoiser none --grade none --frames 1 --glass-split off)
  for backend in megakernel wavefront; do
    for variant in overrides flat-normal faceted; do
      tag="$backend-$variant"
      run "$tag" "$assets/$variant.cfx" "--$backend" "${raw[@]}" --stream "$assets/rest.jsonl" \
        --dump-frame 0 "$result/$tag.ppm"
    done
    run "$backend-posed" "$assets/overrides.cfx" "--$backend" "${raw[@]}" --stream "$assets/pose.jsonl" \
      --dump-frame 0 "$result/$backend-posed.ppm"
    different "$backend-overrides" "$backend-flat-normal"
    different "$backend-overrides" "$backend-faceted"
    different "$backend-overrides" "$backend-posed"
  done
fi

if [[ "$mode" == all || "$mode" == showcase ]]; then
  for backend in megakernel wavefront; do
    tag="showcase-$backend"
    run "$tag" "$here" "--$backend" --w 1920 --h 1080 --frames 1 --spp 64 \
      --adaptive 0 --denoiser oidn --oidn-q high --grade film --dump-frame 0 "$result/$tag.png"
  done
  run showcase-motion "$here" --w 1280 --h 720 --fps 30 --frames 48 --spp 24 \
    --denoiser oidn --oidn-q high --grade film --dump-frame 24 "$result/showcase-motion.png"
fi

if [[ "$mode" == all || "$mode" == bench ]]; then
  for round in 1 2 3; do
    order=(megakernel wavefront)
    if [[ "$round" == 2 ]]; then order=(wavefront megakernel); fi
    for backend in "${order[@]}"; do
      run "instanced-$backend-$round" "$assets/instanced.cfx" "--$backend" \
        --stream "$assets/instanced.jsonl" --w 1920 --h 1080 --fps 30 --spp 16 \
        --adaptive 0 --denoiser none --grade none --glass-split off
    done
  done
  run million "$assets/million.cfx" --w 640 --h 360 --frames 1 --spp 8 --adaptive 0 --denoiser none --grade none
fi
