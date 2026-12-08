#!/usr/bin/env python3
"""Thin-sheet foliage tests: energy (white furnace), mesh parts, IR/lint/DSL plumbing.

Run after ./cleverfx build. Needs FFmpeg on PATH (to read the rendered frames).
"""

import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RT = ROOT / "out" / "cleverfx-rt"
FAILURES = []


def check(name, ok, detail=""):
    print(f"{'PASS' if ok else 'FAIL'} {name}{(' — ' + str(detail)) if detail and not ok else ''}")
    if not ok:
        FAILURES.append(name)


def render(scene, out_ppm, *args):
    run = subprocess.run([str(RT), "--scene", str(scene), "--out", str(out_ppm.with_suffix(".mp4")), "--frames", "1",
                          "--dump-frame", "0", str(out_ppm), "--denoiser", "none", "--adaptive", "0", *args],
                         cwd=ROOT, capture_output=True, text=True)
    return run


def read_ppm(path):
    data = path.read_bytes()
    parts = data.split(maxsplit=4)
    w, h = int(parts[1]), int(parts[2])
    return w, h, parts[4][-w * h * 3:]


def panel_mean(img, x0, x1, y0, y1):
    w, h, px = img
    total, n = 0.0, 0
    for y in range(y0, y1):
        for x in range(x0, x1):
            o = (y * w + x) * 3
            total += (px[o] + px[o + 1] + px[o + 2]) / 3.0
            n += 1
    return total / n


# ------------------------------------------------------------------ energy

FURNACE = """sky zenith 1 1 1 nadir 1 1 1
camera pos 0 -9 0 target 0 0 0 lens 40
bounces diffuse 8 glossy 8 transmission 8 total 16 clamp 100 rr 64
material white lambert col 1 1 1
material grey lambert col 0.6 0.6 0.6
material leafA leaf col 0.5 0.5 0.5 rough 0.3 ior 1.48 trans 1 transtint 1 1 1 leafvar 0
material leafB leaf col 0.9 0.9 0.9 rough 0.3 ior 1.48 trans 2 transtint 1 1 1 leafvar 0
material leafC leaf col 0.3 0.3 0.3 rough 0.3 ior 1.48 trans 1 transtint 1 1 1 leafvar 0
material leafD leaf col 0.3 0.3 0.3 rough 0.3 ior 1.48 trans 0 transtint 1 1 1 leafvar 0
rect c -3.2 0 0 u 0.6 0 0 v 0 0 0.6 mat white
rect c -1.6 0 0 u 0.6 0 0 v 0 0 0.6 mat leafA
rect c 0 0 0 u 0.6 0 0 v 0 0 0.6 mat leafB
rect c 1.6 0 0 u 0.6 0 0 v 0 0 0.6 mat leafC
rect c 3.2 0 0 u 0.6 0 0 v 0 0 0.6 mat leafD
rect c 0 0 -1.6 u 0.6 0 0 v 0 0 0.6 mat grey
"""


def white_hdri(path):
    """A uniform white Radiance panorama, so the optics megakernel (HDRI path) sees a furnace."""
    sys.path.insert(0, str(ROOT / "tools"))
    from gen_studio_hdri import panorama
    panorama(path, 64, 32, lambda azimuth, elevation: (1.0, 1.0, 1.0))


def test_furnace(work, mode):
    """mode: megakernel (default sky path), wavefront, or optics (uniform HDRI forces trace_optics)."""
    scene = work / f"furnace_{mode}.cfx"
    text, extra = FURNACE, []
    if mode == "optics":
        white_hdri(work / "white.hdr")
        text += "hdri path white.hdr rot 0 strength 1\n"
    if mode == "wavefront":
        extra = ["--wavefront"]
    scene.write_text(text)
    ppm = work / f"furnace_{mode}.ppm"
    run = render(scene, ppm, "--spp", "256", "--w", "480", "--h", "270", "--exposure", "0.35", *extra)
    check(f"[{mode}] furnace renders", run.returncode == 0 and ppm.is_file(), run.stderr[-500:])
    if run.returncode:
        return
    img = read_ppm(ppm)
    w, h, _ = img

    def panel(cx, cz):
        # Project the panel centre (pinhole, 40 mm lens on a 36 mm film, camera 9 m away).
        f = 40.0 / 36.0 * w
        px, py = int(w / 2 + f * cx / 9.0), int(h / 2 - f * cz / 9.0)
        return panel_mean(img, px - 6, px + 6, py - 6, py + 6)

    white, a, b, c, d, grey = panel(-3.2, 0), panel(-1.6, 0), panel(0, 0), panel(1.6, 0), panel(3.2, 0), panel(0, -1.6)
    print(f"  [{mode}] furnace 8-bit means: white {white:.1f}  leaf(rho .5, tau .5) {a:.1f}  leaf(asks 2.7) {b:.1f}  "
          f"leaf(.3,.3) {c:.1f}  leaf(.3, 0) {d:.1f}  lambert .6 {grey:.1f}")
    # rho + tau = 1 plus a Fresnel coat that only redistributes: within 3% of a white Lambertian.
    check(f"[{mode}] furnace: rho + tau = 1 matches white", abs(a - white) <= 0.03 * white, (a, white))
    # Asking for rho 0.9 with tau 1.8 is limited to tau 0.1: never brighter than white.
    check(f"[{mode}] furnace: over-asked transmittance is clamped (no energy gain)", b <= white * 1.01, (b, white))
    check(f"[{mode}] furnace: rho .3 + tau .3 sits near Lambert .6", abs(c - grey) <= 0.05 * grey, (c, grey))
    check(f"[{mode}] furnace: transmission adds energy (tau 0.3 vs 0)", c > d * 1.15, (c, d))


# ------------------------------------------------------------------ parts

def write_glb(path):
    """Two materials: 'twig-bark' (two triangles) and 'twig-leaf' (one triangle)."""
    pos = struct.pack("<15f", 0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 0.5, 0.5, 1)
    bark = struct.pack("<6H", 0, 1, 2, 0, 2, 3)
    leaf = struct.pack("<3H", 0, 1, 4)
    blob = pos + bark + leaf
    blob += b"\0" * (-len(blob) % 4)
    doc = {
        "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
        "materials": [{"name": "twig-bark"}, {"name": "twig-leaf"}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0},
                                   {"attributes": {"POSITION": 0}, "indices": 2, "material": 1}]}],
        "buffers": [{"byteLength": len(blob)}],
        "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 60},
                        {"buffer": 0, "byteOffset": 60, "byteLength": 12},
                        {"buffer": 0, "byteOffset": 72, "byteLength": 6}],
        "accessors": [{"bufferView": 0, "componentType": 5126, "count": 5, "type": "VEC3",
                       "min": [0, 0, 0], "max": [1, 1, 1]},
                      {"bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR"},
                      {"bufferView": 2, "componentType": 5123, "count": 3, "type": "SCALAR"}],
    }
    js = json.dumps(doc).encode()
    js += b" " * (-len(js) % 4)
    body = struct.pack("<II", len(js), 0x4E4F534A) + js + struct.pack("<II", len(blob), 0x004E4942) + blob
    path.write_bytes(struct.pack("<III", 0x46546C67, 2, 12 + len(body)) + body)


def triangles(run):
    m = re.search(r"(\d+) unique triangles", run.stderr)
    return int(m[1]) if m else None


def test_parts(work):
    write_glb(work / "twig.glb")
    base = ("sky zenith 0.6 0.7 0.9 nadir 0.2 0.2 0.2\ncamera pos 0.5 -4 0.5 target 0.5 0 0.5 lens 50\n"
            "material bark plastic col 0.3 0.2 0.1 rough 0.8\n"
            "material leaf leaf col 0.08 0.16 0.04 trans 0.9 transtint 1 1 0.45 leafvar 0.5\n")
    cases = {"all": ('"twig.glb"', 3), "leaf": ('"twig.glb#leaf"', 1), "bark": ('"twig.glb#!leaf"', 2),
             "suffix": ('"twig.glb#*-leaf"', 1), "empty": ('"twig.glb#flower"', 1)}
    for name, (path, tris) in cases.items():
        scene = work / f"part_{name}.cfx"
        scene.write_text(base + f"mesh path {path} mat {'leaf' if 'leaf' in path and '!' not in path else 'bark'}\n")
        run = render(scene, work / f"part_{name}.ppm", "--spp", "4", "--w", "160", "--h", "90")
        check(f"mesh part {name}: {tris} triangle(s)", run.returncode == 0 and triangles(run) == tris,
              (triangles(run), run.stderr[-300:]))
        if name == "empty":
            check("empty mesh part warns instead of failing", "no triangles match mesh part" in run.stderr, run.stderr[-300:])
    both = work / "part_both.cfx"
    both.write_text(base + 'mesh path "twig.glb#!*-leaf" mat bark\nmesh path "twig.glb#*-leaf" mat leaf\n')
    run = render(both, work / "both.ppm", "--spp", "4", "--w", "160", "--h", "90")
    check("one asset as two parts (bark + leaf) builds two BLASes", run.returncode == 0 and "2 BLASes" in run.stderr,
          run.stderr[-300:])
    lint = subprocess.run([sys.executable, str(ROOT / "tools" / "lint.py"), str(both)], cwd=ROOT,
                          capture_output=True, text=True)
    check("lint accepts leaf materials and #part mesh paths", lint.returncode == 0, (lint.stdout + lint.stderr)[-400:])


def test_dsl(work):
    (work / "hero").mkdir()
    run = subprocess.run([sys.executable, str(ROOT / "tools" / "scene_input.py"), str(ROOT / "examples" / "botanical_hero"),
                          str(work / "hero")], cwd=ROOT, capture_output=True, text=True)
    ir = (work / "hero" / "scene.cfx").read_text() if (work / "hero" / "scene.cfx").is_file() else ""
    check("DSL Foliage emits a leaf material", re.search(r"^material m\d+ leaf col .* trans 0\.9\d* transtint .* leafvar 1",
                                                         ir, re.M) is not None, run.stderr[-400:])


def main():
    if not RT.is_file():
        print("build first: ./cleverfx build")
        return 1
    with tempfile.TemporaryDirectory(prefix="cfx-foliage-") as tmp:
        work = Path(tmp)
        for mode in ("megakernel", "wavefront", "optics"):
            test_furnace(work, mode)
        test_parts(work)
        test_dsl(work)
    print(f"\n{'ALL PASS' if not FAILURES else f'{len(FAILURES)} FAILED: ' + ', '.join(FAILURES)}")
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
