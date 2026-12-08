#!/usr/bin/env bash
# Generate the confession room's assets: the rigged character (.glb) and the speech track (.wav).
#   character.glb  tools/gen_rigged_character.py (needs numpy: Blender's bundled Python works)
#   voice.wav      macOS `say` (any voice; Daniel when installed), 48 kHz mono, 0.6 s lead-in
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$here/../.."
mkdir -p "$here/assets"

py=""
for candidate in python3 /Applications/Blender.app/Contents/Resources/*/python/bin/python3*; do
  if command -v "$candidate" >/dev/null 2>&1 && "$candidate" -c "import numpy" 2>/dev/null; then py=$candidate; break; fi
done
[[ -n "$py" ]] || { echo "make_assets: need a Python with numpy for the character generator" >&2; exit 1; }
[[ -s "$here/assets/character.glb" ]] || "$py" "$root/tools/gen_rigged_character.py" "$here/assets/character.glb" --duration 18

if [[ ! -s "$here/assets/voice.wav" ]]; then
  voice=()
  if say -v '?' 2>/dev/null | grep -q '^Daniel (English (UK))'; then voice=(--voice "Daniel (English (UK))"); fi
  python3 "$root/tools/lipsync.py" "$here/assets/voice.wav" "$here/assets/voice.curves.json" --lead 0.6 "${voice[@]}" \
    --say "Okay. So. Honestly? I did not come here to make friends. But this week... this week changed something. I trusted the wrong person, and I said things I really regret. If you are watching this, I'm sorry. Tomorrow, I start again."
fi
