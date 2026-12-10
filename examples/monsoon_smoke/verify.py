"""Render and check the three-frame MONSOON integration scene after ./cleverfx build."""
import argparse
import hashlib
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

SCENE = Path(__file__).resolve().parent
ROOT = SCENE.parents[1]
WIDTH, HEIGHT, FRAMES = 320, 180, 3


def make_mist():
    path = SCENE / "mist.cfxvol"
    if path.exists():
        return
    with tempfile.TemporaryDirectory(dir=SCENE) as work:
        tmp = Path(work)
        gen = tmp / "plume"
        subprocess.run(["clang", "-O3", ROOT / "tools/gen_cfxvol_plume.c", "-o", gen], check=True)
        subprocess.run([gen, tmp / path.name, "128", "128", "128", str(FRAMES), "24", "--zup", "--t0", "1"], check=True)
        (tmp / path.name).replace(path)


def read_frame(path):
    with path.open("rb") as file:
        assert file.readline().strip() == b"PF", path
        assert tuple(map(int, file.readline().split())) == (WIDTH, HEIGHT), path
        scale = float(file.readline())
        assert abs(scale) == 1.0, (path, scale)
        data = file.read()
    rgb = struct.unpack(("<" if scale < 0 else ">") + f"{WIDTH * HEIGHT * 3}f", data)
    assert all(map(math.isfinite, rgb)), f"nonfinite RGB in {path}"
    assert max(rgb) > max(0.0, min(rgb)), f"flat or black image in {path}"
    print(f"{path.name}  {len(rgb)} finite RGB values  range [{min(rgb):.6g}, {max(rgb):.6g}]")
    return hashlib.sha256(data).digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--denoiser", choices=["none", "oidn"], default="none")
    parser.add_argument("--out", type=Path, default=ROOT / "out/integration/final")
    args = parser.parse_args()
    folder = args.out.resolve()
    folder.mkdir(parents=True, exist_ok=True)
    make_mist()
    cmd = [ROOT / "cleverfx", "render", SCENE, "--w", str(WIDTH), "--h", str(HEIGHT),
           "--fps", "24", "--frames", str(FRAMES), "--spp", "16", "--denoiser", args.denoiser,
           "--light-tree", "on", "--restir", "di", "--caustics", "lt", "--grade", "agx",
           "--dump-frame", "2", folder / "frame.png", "--out", folder / "smoke.mp4"]
    for i in range(FRAMES):
        cmd.extend(["--dump-linear", str(i), folder / f"{i}.pfm"])
    env = dict(os.environ)
    env.setdefault("OIDN_LIB", "/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib")
    env.setdefault("MTL_DEBUG_LAYER", "1")
    env["CFX_VALIDATE_RADIANCE"] = "1"
    log = folder / "render.log"
    with log.open("w") as output:
        result = subprocess.run(cmd, cwd=ROOT, env=env, stdout=output, stderr=subprocess.STDOUT)
    report = log.read_text()
    print(report, end="")
    result.check_returncode()
    for marker in ["rt=HW-RT", f"denoiser={args.denoiser}", "grade=agx", "16 spp", "3 frames, codec=",
                   "417 emitters (1 lights, 416 mesh triangles), 833 nodes", "restir: DI",
                   "light tracing from 1 light(s) through 2 glass target(s), 57600 photons/sample",
                   "cfxvol 128x128x128) | frame blits: 3", "overlay: 3 frames composited",
                   "canvas2d: 3 frames shaded on the GPU", "skinning: 1 characters, 64 verts"]:
        assert marker in report, f"missing renderer evidence {marker!r}"
    assert re.search(r"light tree: [1-9]\d* animation rebuilds", report), log
    assert re.search(r"gpu_rebuild .*\(3 frames\)", report), log
    for i in range(FRAMES):
        assert f"frame {i}: {WIDTH * HEIGHT * 3} finite radiance values before postprocessing" in report
    assert len({read_frame(folder / f"{i}.pfm") for i in range(FRAMES)}) == FRAMES, "duplicate frame captures"


if __name__ == "__main__":
    main()
