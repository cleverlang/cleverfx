#!/usr/bin/env python3
"""GPU skinning against an independent oracle: Blender's glTF importer.

For each (rig, clip, time) the runtime renders one frame of the rig with CLEVERFX_SKIN_DUMP set
(the deformed vertices the GPU wrote, as shading and the BLAS refit see them). Blender imports the
same .glb, plays the same clip to the same time, and dumps its evaluated mesh. Vertices are matched
by their bind position (exact float32 equality, axes mapped as both do: glTF (x, y, z) -> (x, -z, y)),
which is robust to the importer reordering or splitting primitives. Positions are keyed on a 10 um
grid: the importer's axis conversion can differ from ours by one float32 ulp.

  python3 tools/test_skinning.py                      # the two-bone test rig (generated)
  python3 tools/test_skinning.py rig.glb CLIP T [T ...]   # any rigged .glb
Needs Blender (BLENDER env or /Applications/Blender.app). Exits non-zero past the tolerance.
"""

import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BLENDER = os.environ.get("BLENDER", "/Applications/Blender.app/Contents/MacOS/Blender")
TOLERANCE = 1e-4   # metres: float32 skinning in two independent implementations


def glb_positions(path):
    """POSITION of every primitive of every mesh node, in the loader's order, mapped to Z-up."""
    data = Path(path).read_bytes()
    jlen = struct.unpack_from("<I", data, 12)[0]
    doc = json.loads(data[20:20 + jlen])
    bin_ = data[20 + jlen + 8:]
    out = []

    def accessor(i):
        a = doc["accessors"][i]
        v = doc["bufferViews"][a["bufferView"]]
        off = v.get("byteOffset", 0) + a.get("byteOffset", 0)
        stride = v.get("byteStride", 12)
        return [struct.unpack_from("<3f", bin_, off + k * stride) for k in range(a["count"])]

    visited = []

    def walk(n):
        visited.append(n)
        for c in doc["nodes"][n].get("children", []):
            walk(c)

    for n in doc["scenes"][doc.get("scene", 0)]["nodes"]:
        walk(n)
    for n in visited:
        node = doc["nodes"][n]
        if "mesh" not in node:
            continue
        for prim in doc["meshes"][node["mesh"]]["primitives"]:
            out += [(x, -z, y) for x, y, z in accessor(prim["attributes"]["POSITION"])]
    return out


def runtime_verts(glb, clip, t, work):
    scene = work / "scene.cfx"
    scene.write_text(
        "sky zenith 0.5 0.5 0.5 nadir 0.2 0.2 0.2\ncamera pos 0 -5 1 target 0 0 1 lens 35\n"
        "material m plastic col 0.5 0.5 0.5 rough 0.5\n"
        f'mesh path "{glb}?clip={clip}" pos 0 0 0 mat m\n')
    stream = work / "stream.jsonl"
    stream.write_text(json.dumps({"time": t}) + "\n")
    dump = work / "dump.json"
    env = dict(os.environ, CLEVERFX_SKIN_DUMP=str(dump))
    subprocess.run([str(ROOT / "out/cleverfx-rt"), "--scene", str(scene), "--stream", str(stream), "--out",
                    str(work / "out.mp4"), "--w", "64", "--h", "64", "--spp", "1"], cwd=ROOT, env=env, check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return json.loads(dump.read_text())[0]["verts"]


def blender_verts(glb, clip, t, work):
    out = work / "oracle.json"
    subprocess.run([BLENDER, "-b", "--factory-startup", "--python", str(ROOT / "tools/blender_oracle.py"), "--",
                    str(glb), clip, str(t), str(out)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return json.loads(out.read_text())


def compare(glb, clip, times):
    rest = glb_positions(glb)
    index = {}
    key = lambda p: tuple(round(c * 1e5) for c in p)
    for i, p in enumerate(rest):
        index.setdefault(key(p), i)
    worst = 0.0
    with tempfile.TemporaryDirectory(prefix="cfx-skin-") as d:
        work = Path(d)
        for t in times:
            ours = runtime_verts(glb, clip, t, work)
            if len(ours) != len(rest):
                raise SystemExit(f"runtime dumped {len(ours)} verts, the file has {len(rest)}")
            oracle = blender_verts(glb, clip, t, work)
            errs, unmatched = [], 0
            for p, q in zip(oracle["rest"], oracle["verts"]):
                j = index.get(key(p))
                if j is None:
                    unmatched += 1
                    continue
                o = ours[j]
                errs.append(((o[0] - q[0]) ** 2 + (o[1] - q[1]) ** 2 + (o[2] - q[2]) ** 2) ** 0.5)
            errs.sort()
            if not errs:
                raise SystemExit("no vertices matched between the runtime and Blender")
            mean = sum(errs) / len(errs)
            p99 = errs[int(0.99 * (len(errs) - 1))]
            worst = max(worst, errs[-1])
            v = oracle["validator"]
            print(f"{Path(glb).name} {clip} t={t:g}: {len(errs)} verts matched ({unmatched} unmatched), "
                  f"error max {errs[-1]:.2e} m, p99 {p99:.2e}, mean {mean:.2e} | Blender import: {v['armatures']} armature, "
                  f"{v['bones']} bones, {len(v['shape_keys'])} shape keys, actions {v['actions']}")
    return worst


def main():
    if len(sys.argv) >= 4:
        glb, clip, times = Path(sys.argv[1]).resolve(), sys.argv[2], [float(x) for x in sys.argv[3:]]
    else:
        tmp = Path(tempfile.mkdtemp(prefix="cfx-rig-"))
        glb, clip, times = tmp / "test_rig.glb", "bend", [0.0, 0.37, 0.8]
        subprocess.run([sys.executable, str(ROOT / "tools/gen_test_rig.py"), str(glb)], check=True,
                       stdout=subprocess.DEVNULL)
    worst = compare(glb, clip, times)
    ok = worst <= TOLERANCE
    print(f"skinning vs Blender: worst {worst:.2e} m (tolerance {TOLERANCE:g}) -> {'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
