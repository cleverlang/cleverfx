#!/usr/bin/env python3
"""Fetch CC0 Poly Haven PBR texture sets (albedo, OpenGL normal, roughness) for material maps.

  python3 tools/fetch_polyhaven.py OUT_DIR rock_boulder_dry:1k mossy_rock:1k rock_face:2k ...

Writes OUT_DIR/<slug>_diff_<res>.jpg, _nor_gl_<res>.jpg and _rough_<res>.jpg (skipping files
already present) and appends the attribution to OUT_DIR/CREDITS.md. Poly Haven assets are CC0;
credit is appreciated, not required. Use the maps with a CleverFX material:

  clay(Clay(col = rgb(1, 1, 1), tex = "assets/rock_face_diff_2k.jpg",
            normalMap = "assets/rock_face_nor_gl_2k.jpg", roughMap = "assets/rock_face_rough_2k.jpg",
            triplanar = true, texScale = 0.25))
"""
import json
import sys
import urllib.request
from pathlib import Path

API = "https://api.polyhaven.com/files/"
MAPS = {"Diffuse": "diff", "nor_gl": "nor_gl", "Rough": "rough"}


def fetch(url, dest):
    request = urllib.request.Request(url, headers={"User-Agent": "cleverfx-asset-fetch/1.0"})
    with urllib.request.urlopen(request, timeout=120) as response:
        data = response.read()
    dest.write_bytes(data)
    return len(data)


def main():
    if len(sys.argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    credits = out / "CREDITS.md"
    lines = credits.read_text().splitlines() if credits.exists() else ["# Texture credits", "",
                                                                         "All textures: Poly Haven (polyhaven.com), CC0.", ""]
    for spec in sys.argv[2:]:
        slug, _, res = spec.partition(":")
        res = res or "1k"
        targets = {key: out / f"{slug}_{suffix}_{res}.jpg" for key, suffix in MAPS.items()}
        if all(p.is_file() and p.stat().st_size > 0 for p in targets.values()):
            print(f"{slug}: present")
            continue
        with urllib.request.urlopen(urllib.request.Request(API + slug, headers={"User-Agent": "cleverfx-asset-fetch/1.0"}),
                                    timeout=60) as response:
            files = json.load(response)
        for key, dest in targets.items():
            if dest.is_file() and dest.stat().st_size > 0:
                continue
            url = files[key][res]["jpg"]["url"]
            size = fetch(url, dest)
            print(f"{slug}: {dest.name} ({size / 1e6:.1f} MB)")
        entry = f"- `{slug}` ({res}): https://polyhaven.com/a/{slug}"
        if entry not in lines:
            lines.append(entry)
    credits.write_text("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
