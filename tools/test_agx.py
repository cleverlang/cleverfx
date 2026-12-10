#!/usr/bin/env python3
"""Check `--grade agx` against Blender's own OCIO AgX view (display sRGB, view AgX).

Run with Blender's bundled Python, which ships numpy and PyOpenColorIO:
  /Applications/Blender.app/Contents/Resources/5.3/python/bin/python3.13 tools/test_agx.py

A linear Rec.709 test chart (grey ramp over 22 stops, saturated primaries and secondaries at
many exposures, skin tones, out-of-gamut and negative values) goes through
`out/cleverfx-rt --tonemap-test` (the GPU kernel) and through OCIO with Blender's config.ocio.
The GPU writes fp16, so agreement is expected to within about 1/1000.
"""
import glob
import os
import subprocess
import sys
import tempfile

import numpy as np
import PyOpenColorIO as OCIO

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def chart():
    rows = []
    stops = np.linspace(-14.0, 8.0, 256)
    grey = np.repeat((0.18 * 2.0 ** stops)[:, None], 3, axis=1)
    rows.append(grey)
    hues = [(1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 1, 0), (0, 1, 1), (1, 0, 1),
            (1, 0.5, 0.1), (0.1, 0.6, 1), (0.8, 0.45, 0.35), (0.35, 0.18, 0.1)]
    for h in hues:
        rows.append(np.array(h, dtype=np.float64)[None, :] * (0.18 * 2.0 ** stops)[:, None])
    rng = np.random.default_rng(7)
    rows.append(rng.uniform(-0.05, 1.0, (256, 3)) * 2.0 ** rng.uniform(-8, 6, (256, 1)))
    img = np.stack(rows).astype(np.float32)  # (rows, 256, 3)
    return np.repeat(img, 4, axis=0)


def write_pfm(path, img):
    h, w, _ = img.shape
    with open(path, "wb") as f:
        f.write(b"PF\n%d %d\n-1.0\n" % (w, h))
        f.write(np.ascontiguousarray(img[::-1]).astype("<f4").tobytes())


def read_ppm16(path):
    with open(path, "rb") as f:
        data = f.read()
    parts = data.split(maxsplit=4)
    w, h = int(parts[1]), int(parts[2])
    px = np.frombuffer(parts[4], dtype=">u2")[: w * h * 3]
    return px.reshape(h, w, 3).astype(np.float64) / 65535.0


def main():
    config_path = sorted(glob.glob("/Applications/Blender.app/Contents/Resources/*/datafiles/colormanagement/config.ocio"))
    if not config_path:
        sys.exit("test_agx: Blender's config.ocio not found")
    config = OCIO.Config.CreateFromFile(config_path[-1])
    view = OCIO.DisplayViewTransform(src="Linear Rec.709", display="sRGB", view="AgX")
    cpu = config.getProcessor(view).getDefaultCPUProcessor()

    img = chart()
    ref = img.copy()
    cpu.applyRGB(ref)
    ref = np.clip(ref.astype(np.float64), 0.0, 1.0)

    with tempfile.TemporaryDirectory() as tmp:
        src, out = os.path.join(tmp, "chart.pfm"), os.path.join(tmp, "agx.ppm")
        write_pfm(src, img)
        subprocess.run([os.path.join(ROOT, "out/cleverfx-rt"), "--grade", "agx", "--tonemap-test", src, out],
                       check=True, cwd=ROOT)
        got = read_ppm16(out)

    err = np.abs(got - ref) * 255.0
    finite = np.isfinite(img).all(axis=2)
    print(f"test_agx: {img.shape[1]}x{img.shape[0]} chart vs Blender OCIO AgX ({os.path.dirname(config_path[-1])})")
    print(f"  max |diff| = {err[finite].max():.3f} / 255, mean = {err[finite].mean():.4f} / 255, "
          f"99.9th pct = {np.percentile(err[finite], 99.9):.3f} / 255")
    grey = img.shape[0] // 11
    mid = np.argmin(np.abs(img[0, :, 0] - 0.18))
    print(f"  18% grey -> GPU {got[0, mid]} vs OCIO {ref[0, mid]}")
    ok = err[finite].max() < 1.0
    print("test_agx: PASS" if ok else "test_agx: FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
