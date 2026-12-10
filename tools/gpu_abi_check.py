#!/usr/bin/env python3
"""Assert the CleverFX v3 GPU ABI from compiler reflection.

Reads every *.msl.json and *.spv.json manifest in DIR (tools/gpu_gate.sh output) and checks:
  * each ABI-locked record has the contract size and the contract offsets of its key fields
    (CGEO0001, CFXT0001 / BodyPose48, CFXV0001, Metal instance descriptors, HwRtInstance,
    skinning and mesh layouts from runtime/*_shared.h and hwrt_mesh.metal);
  * every scalar-only record is tightly packed (offset = 4 * field index, size = 4 * fields);
  * MSL and SPIR-V manifests agree on every record's size and field offsets.
Exit status 1 on any mismatch.
"""
import glob
import json
import os
import sys

# name -> (size, {field: offset}) from CLEVERFX_V3_CONTRACT.md, clever-world SPEC.md and the
# legacy Metal headers these kernels replace.
CONTRACT = {
    "CgeoHeader": (64, {"magic0": 0, "version": 8, "flags": 12, "vertexCount": 16, "triCount": 20,
                        "meshletCount": 24, "partCount": 28, "bondCount": 32, "aabbMinX": 40, "aabbMaxX": 52}),
    "CgeoVertex": (32, {"px": 0, "nx": 12, "u": 24, "v": 28}),
    "CgeoTriangle": (12, {"i0": 0, "i2": 8}),
    "CgeoMeshlet": (48, {"vertOffset": 0, "triOffset": 8, "boundCx": 16, "boundR": 28, "cone": 32,
                         "partId": 36, "lodLevel": 40}),
    "CgeoPart": (64, {"vertOffset": 0, "comX": 16, "mass": 28, "inertiaX": 32, "volume": 44,
                      "aabbMinX": 48, "materialId": 60}),
    "CgeoBond": (32, {"partA": 0, "anchorX": 8, "area": 20, "flagsF": 28}),
    "CfxtHeader": (64, {"magic0": 0, "version": 8, "flags": 12, "bodyCount": 16, "frameCount": 20,
                        "fpsNum": 24, "fpsDen": 28, "poseStride": 32, "meshTableOffset": 36,
                        "frameIndexLo": 40, "frameIndexHi": 44, "reserved0": 48}),
    "CfxtBody": (32, {"bodyId": 0, "meshId": 4, "materialId": 8, "flags": 12, "halfX": 16, "colorRgba": 28}),
    "BodyPose48": (48, {"px": 0, "qx": 12, "qw": 24, "vx": 28, "scale": 40, "flags": 44}),
    "VolumeHeader": (64, {"magic0": 0, "version": 8, "flags": 12, "nx": 16, "ny": 20, "nz": 24,
                          "frameCount": 28, "fpsNum": 32, "fpsDen": 36, "aabbMinX": 40, "aabbMaxX": 52}),
    "CfxUserIDInstance": (68, {"m0": 0, "m11": 44, "options": 48, "mask": 52, "functionTableOffset": 56,
                               "structureIndex": 60, "userID": 64}),
    "CfxMotionInstance": (44, {"options": 0, "structureIndex": 12, "userID": 16, "motionStart": 20,
                               "motionCount": 24, "startBorder": 28, "endBorder": 32, "startTime": 36,
                               "endTime": 40}),
    "HwRtInstance": (208, {"inv0": 0, "inv3": 48, "nrm0": 64, "nrm2": 96, "prev0": 112, "prev3": 160,
                           "origin": 176, "moved": 192}),
    "CfxTakeBody": (20, {"blas": 0, "sx": 4, "userID": 16}),
    "CfxTakeFrame": (64, {"bodyCount": 0, "stride": 16, "prev1": 32, "motionBase": 44, "curAlpha": 48,
                          "teleport": 60}),
    "SkinVertexIn": (96, {"pos": 0, "nrm": 16, "tan": 32, "joints": 48, "weights": 64, "morphStart": 80,
                          "morphCount": 84}),
    "SkinMorphDelta": (32, {"dp": 0, "dn": 16}),
    "SkinPalette": (64, {"c0": 0, "c3": 48}),
    "SkinParams": (16, {"count": 0, "weightCount": 8}),
    "MeshVert": (48, {"px": 0, "nx": 12, "u": 24, "tx": 32, "tw": 44}),
    "MeshTri": (16, {"i0": 0, "surface": 12}),
    "AccumRgb": (12, {"r": 0, "b": 8}),
    "DispatchArgs": (16, {"x": 0, "count": 12}),
    "GBufferTexel": (64, {"dr": 0, "nx": 24, "rough": 36, "depth": 40, "mvx": 44, "reactive": 56, "hit": 60}),
    "Bgra8": (4, {"bits": 0}),
}
SCALARS = {"f32", "u32", "i32"}


def records(path):
    out = {}
    for s in json.load(open(path)).get("structs", []):
        name = s["name"].split("::")[-1].split("/")[-1]
        out[name] = s
    return out


def main(d):
    errors = []
    msl, spv = {}, {}
    for path in sorted(glob.glob(os.path.join(d, "*.msl.json"))):
        msl.update(records(path))
    for path in sorted(glob.glob(os.path.join(d, "*.spv.json"))):
        spv.update(records(path))
    if not msl:
        sys.exit(f"gpu_abi_check: no *.msl.json in {d}")
    for name, (size, fields) in CONTRACT.items():
        s = msl.get(name)
        if s is None:
            errors.append(f"{name}: not reflected")
            continue
        if s["size"] != size:
            errors.append(f"{name}: size {s['size']} != contract {size}")
        offs = {f["name"]: f["offset"] for f in s["fields"]}
        for f, o in fields.items():
            if offs.get(f) != o:
                errors.append(f"{name}.{f}: offset {offs.get(f)} != contract {o}")
    packed = 0
    for name, s in msl.items():
        if all(f["type"] in SCALARS for f in s["fields"]):
            packed += 1
            for i, f in enumerate(s["fields"]):
                if f["offset"] != 4 * i:
                    errors.append(f"{name}.{f['name']}: scalar record not tightly packed")
            if s["size"] != 4 * len(s["fields"]):
                errors.append(f"{name}: scalar record size {s['size']} != {4 * len(s['fields'])}")
        t = spv.get(name)
        if t is not None:
            a = [(f["name"], f["offset"]) for f in s["fields"]]
            b = [(f["name"], f["offset"]) for f in t["fields"]]
            if s["size"] != t["size"] or a != b:
                errors.append(f"{name}: MSL and SPIR-V layouts differ")
    for e in errors:
        print("ABI MISMATCH:", e)
    print(f"gpu_abi_check: {len(msl)} records reflected, {len(CONTRACT)} contract layouts, "
          f"{packed} scalar records packed, {len(set(msl) & set(spv))} cross-checked MSL/SPIR-V, "
          f"{len(errors)} errors")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "out/gpu"))
