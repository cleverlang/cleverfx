#!/usr/bin/env python3
"""A minimal rig for skinning tests: a two-bone bending tube with one morph target and one clip.

Bone `root` at the origin, bone `tip` 1 m up (+Y, glTF). Vertices blend smoothly between them
around the joint; the morph target `bulge` pushes the upper half outward. Clip `bend` rotates
`tip` 0 -> 90 deg about +Z over 1 s and drives `bulge` 0 -> 1.
"""

import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gltf_writer import (ARRAY_BUFFER, ELEMENT_ARRAY_BUFFER, FLOAT, UBYTE, USHORT, GltfBuilder, quat_axis,
                         translation_inverse)


def build(path, rings=24, segments=16, radius=0.15, height=2.0):
    g = GltfBuilder("CleverFX gen_test_rig")
    pos, nrm, uv, joints, weights, bulge = [], [], [], [], [], []
    for r in range(rings + 1):
        y = height * r / rings
        w_tip = min(max((y - 0.8) / 0.4, 0.0), 1.0)  # blend zone 0.8..1.2 m around the joint at 1 m
        w_tip = w_tip * w_tip * (3 - 2 * w_tip)
        for s in range(segments):
            a = 2 * math.pi * s / segments
            x, z = math.cos(a), math.sin(a)
            pos.append((radius * x, y, radius * z))
            nrm.append((x, 0.0, z))
            uv.append((s / segments, r / rings))
            # Unused influences point at joint 0 (glTF: zero-weight slots should reference joint 0).
            joints.append((0, 1 if w_tip > 0 else 0, 0, 0) if w_tip < 1 else (1, 0, 0, 0))
            weights.append((1 - w_tip, w_tip, 0.0, 0.0) if w_tip < 1 else (1.0, 0.0, 0.0, 0.0))
            k = 0.08 * max(0.0, math.sin(math.pi * (y - 1.0) / 1.0)) if y > 1.0 else 0.0
            bulge.append((k * x, 0.0, k * z))
    idx = []
    for r in range(rings):
        for s in range(segments):
            a = r * segments + s
            b = r * segments + (s + 1) % segments
            c, d = a + segments, b + segments
            idx += [a, c, b, b, c, d]
    mat = g.material("tube", (0.8, 0.35, 0.2), rough=0.5)
    attrs = {"POSITION": g.accessor(pos, "VEC3", target=ARRAY_BUFFER, bounds=True),
             "NORMAL": g.accessor(nrm, "VEC3", target=ARRAY_BUFFER),
             "TEXCOORD_0": g.accessor(uv, "VEC2", target=ARRAY_BUFFER),
             "JOINTS_0": g.accessor(joints, "VEC4", UBYTE, target=ARRAY_BUFFER),
             "WEIGHTS_0": g.accessor(weights, "VEC4", target=ARRAY_BUFFER)}
    target = {"POSITION": g.accessor(bulge, "VEC3", target=ARRAY_BUFFER, bounds=True)}
    prim = {"attributes": attrs, "indices": g.accessor(idx, "SCALAR", USHORT, target=ELEMENT_ARRAY_BUFFER),
            "material": mat, "targets": [target]}
    g.doc["meshes"].append({"name": "tube", "primitives": [prim], "weights": [0.0], "extras": {"targetNames": ["bulge"]}})
    tip = g.node("tip", translation=[0, 1, 0])
    root = g.node("root", children=[tip])
    ibm = g.accessor([translation_inverse((0, 0, 0)), translation_inverse((0, 1, 0))], "MAT4")
    g.doc["skins"] = [{"joints": [root, tip], "inverseBindMatrices": ibm, "skeleton": root}]
    body = g.node("tube", mesh=0, skin=0)
    g.doc["scenes"][0]["nodes"] = [root, body]
    times = [i / 10 for i in range(11)]
    t_in = g.accessor(times, "SCALAR", bounds=True)
    rot = g.accessor([quat_axis((0, 0, 1), math.radians(90) * t) for t in times], "VEC4")
    wts = g.accessor([t for t in times], "SCALAR")
    g.doc["animations"] = [{"name": "bend", "samplers": [{"input": t_in, "output": rot}, {"input": t_in, "output": wts}],
                            "channels": [{"sampler": 0, "target": {"node": tip, "path": "rotation"}},
                                         {"sampler": 1, "target": {"node": body, "path": "weights"}}]}]
    return g.write(path)


if __name__ == "__main__":
    out = Path(sys.argv[1] if len(sys.argv) > 1 else "out/test_rig.glb")
    out.parent.mkdir(parents=True, exist_ok=True)
    print(f"wrote {out} ({build(out)} bytes)")
