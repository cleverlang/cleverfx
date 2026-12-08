#!/usr/bin/env python3
"""Structural checks of a .glb against the glTF 2.0 specification (pure Python).

Not the Khronos glTF-Validator: a focused checker for the rules a skinned, morphing, animated
character depends on. It checks:

  container: GLB header, version 2, chunk types, 4-byte chunk alignment and declared lengths.
  buffers:   every bufferView inside its buffer, every accessor inside its bufferView,
             accessor offsets aligned to their component size, byteStride in [4, 252] and a
             multiple of 4.
  accessors: valid componentType/type pairs; min/max present on POSITION; sparse indices strictly
             increasing and below count.
  meshes:    indices are unsigned and in range; JOINTS_0 is unsigned byte/short; WEIGHTS_0 is float
             or normalised; weights are non-negative and sum to 1 (+-2e-3); joint indices are inside
             the skin; zero weights use joint 0; every primitive of a mesh has the same morph target
             count; mesh.weights length matches.
  skins:     joints are existing nodes; inverseBindMatrices is MAT4 float with one per joint.
  nodes:     a forest (one parent each, no cycles); the scene's roots are not children.
  animation: inputs are float SCALAR, strictly increasing, with min/max; output counts match
             (x3 for CUBICSPLINE, x targets for weights); rotations are unit quaternions.

  python3 tools/check_gltf.py file.glb [--json]
Exit status 1 when any error is found.
"""

import json
import math
import struct
import sys
from pathlib import Path

COMPONENT = {5120: ("b", 1), 5121: ("B", 1), 5122: ("h", 2), 5123: ("H", 2), 5125: ("I", 4), 5126: ("f", 4)}
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT2": 4, "MAT3": 9, "MAT4": 16}
NORMALIZE = {5120: 127.0, 5121: 255.0, 5122: 32767.0, 5123: 65535.0}


class Checker:
    def __init__(self, path):
        self.errors, self.warnings, self.stats = [], [], {}
        data = Path(path).read_bytes()
        self.doc, self.bin = self.container(data)

    def err(self, where, msg):
        self.errors.append(f"{where}: {msg}")

    def container(self, data):
        if len(data) < 20 or data[:4] != b"glTF":
            raise SystemExit("not a GLB file")
        magic, version, length = struct.unpack_from("<4sII", data, 0)
        if version != 2:
            self.err("header", f"version {version}, expected 2")
        if length != len(data):
            self.err("header", f"declared length {length} != file size {len(data)}")
        off, doc, binary = 12, None, b""
        while off < len(data):
            clen, ctype = struct.unpack_from("<II", data, off)
            if clen % 4:
                self.err("chunk", f"length {clen} is not 4-byte aligned")
            body = data[off + 8:off + 8 + clen]
            if ctype == 0x4E4F534A:
                doc = json.loads(body.decode("utf-8"))
            elif ctype == 0x004E4942:
                binary = body
            off += 8 + clen
        if doc is None:
            raise SystemExit("GLB has no JSON chunk")
        if doc.get("asset", {}).get("version") != "2.0":
            self.err("asset", "version is not 2.0")
        return doc, binary

    # ------------------------------------------------------------------ accessors
    def read(self, i):
        """Dense values of accessor i (sparse applied), as a flat list of rows."""
        a = self.doc["accessors"][i]
        ctype, size = COMPONENT[a["componentType"]]
        w = WIDTH[a["type"]]
        rows = [[0.0] * w for _ in range(a["count"])]
        if "bufferView" in a:
            v = self.doc["bufferViews"][a["bufferView"]]
            stride = v.get("byteStride", size * w)
            base = v.get("byteOffset", 0) + a.get("byteOffset", 0)
            for k in range(a["count"]):
                rows[k] = list(struct.unpack_from("<" + ctype * w, self.bin, base + k * stride))
        sp = a.get("sparse")
        if sp:
            iv = self.doc["bufferViews"][sp["indices"]["bufferView"]]
            ic, isz = COMPONENT[sp["indices"]["componentType"]]
            idx = struct.unpack_from("<" + ic * sp["count"], self.bin, iv.get("byteOffset", 0) + sp["indices"].get("byteOffset", 0))
            vv = self.doc["bufferViews"][sp["values"]["bufferView"]]
            vals = struct.unpack_from("<" + ctype * (w * sp["count"]), self.bin, vv.get("byteOffset", 0) + sp["values"].get("byteOffset", 0))
            for n, j in enumerate(idx):
                rows[j] = list(vals[n * w:(n + 1) * w])
        if a.get("normalized"):
            rows = [[x / NORMALIZE[a["componentType"]] for x in r] for r in rows]
        return rows

    def check_buffers(self):
        blen = len(self.bin)
        for i, b in enumerate(self.doc.get("buffers", [])):
            if b["byteLength"] > blen:
                self.err(f"buffers[{i}]", f"byteLength {b['byteLength']} exceeds the BIN chunk ({blen})")
        for i, v in enumerate(self.doc.get("bufferViews", [])):
            end = v.get("byteOffset", 0) + v["byteLength"]
            if end > self.doc["buffers"][v["buffer"]]["byteLength"]:
                self.err(f"bufferViews[{i}]", "extends past its buffer")
            if "byteStride" in v and (v["byteStride"] % 4 or not 4 <= v["byteStride"] <= 252):
                self.err(f"bufferViews[{i}]", f"byteStride {v['byteStride']}")
        for i, a in enumerate(self.doc.get("accessors", [])):
            where = f"accessors[{i}]"
            if a.get("componentType") not in COMPONENT or a.get("type") not in WIDTH:
                self.err(where, "invalid componentType/type")
                continue
            if a["count"] < 1:
                self.err(where, "count < 1")
            ctype, size = COMPONENT[a["componentType"]]
            w = WIDTH[a["type"]]
            if a["type"].startswith("MAT") and a["componentType"] != 5126:
                self.warnings.append(f"{where}: non-float matrix")
            if "bufferView" in a:
                v = self.doc["bufferViews"][a["bufferView"]]
                off = a.get("byteOffset", 0)
                if (v.get("byteOffset", 0) + off) % size:
                    self.err(where, "offset not aligned to its component size")
                stride = v.get("byteStride", size * w)
                if off + stride * (a["count"] - 1) + size * w > v["byteLength"]:
                    self.err(where, "does not fit in its bufferView")
            sp = a.get("sparse")
            if sp:
                idx = self.read_sparse_indices(sp)
                if any(b <= a_ for a_, b in zip(idx, idx[1:])):
                    self.err(where, "sparse indices are not strictly increasing")
                if idx and idx[-1] >= a["count"]:
                    self.err(where, "sparse index out of range")

    def read_sparse_indices(self, sp):
        iv = self.doc["bufferViews"][sp["indices"]["bufferView"]]
        ic, _ = COMPONENT[sp["indices"]["componentType"]]
        return list(struct.unpack_from("<" + ic * sp["count"], self.bin, iv.get("byteOffset", 0) + sp["indices"].get("byteOffset", 0)))

    # ------------------------------------------------------------------ meshes, skins, nodes
    def check_meshes(self):
        nodes = self.doc.get("nodes", [])
        skinned = {n["mesh"]: n.get("skin") for n in nodes if "mesh" in n}
        tris = verts = 0
        for mi, mesh in enumerate(self.doc.get("meshes", [])):
            counts = {len(p.get("targets", [])) for p in mesh["primitives"]}
            if len(counts) > 1:
                self.err(f"meshes[{mi}]", f"primitives have different morph target counts {sorted(counts)}")
            ntargets = counts.pop() if counts else 0
            if "weights" in mesh and len(mesh["weights"]) != ntargets:
                self.err(f"meshes[{mi}]", "weights length differs from the target count")
            names = mesh.get("extras", {}).get("targetNames")
            if names is not None and len(names) != ntargets:
                self.err(f"meshes[{mi}]", "extras.targetNames length differs from the target count")
            skin = skinned.get(mi)
            njoints = len(self.doc["skins"][skin]["joints"]) if skin is not None else 0
            for pi, prim in enumerate(mesh["primitives"]):
                where = f"meshes[{mi}].primitives[{pi}]"
                at = prim["attributes"]
                pos = self.doc["accessors"][at["POSITION"]]
                n = pos["count"]
                verts += n
                if "min" not in pos or "max" not in pos:
                    self.err(where, "POSITION has no min/max")
                for name, aid in at.items():
                    if self.doc["accessors"][aid]["count"] != n:
                        self.err(where, f"{name} count differs from POSITION")
                if "indices" in prim:
                    ia = self.doc["accessors"][prim["indices"]]
                    if ia["componentType"] not in (5121, 5123, 5125) or ia["type"] != "SCALAR":
                        self.err(where, "indices must be unsigned SCALAR")
                    if self.doc["bufferViews"][ia["bufferView"]].get("byteStride"):
                        self.err(where, "index bufferView has a byteStride")
                    idx = [r[0] for r in self.read(prim["indices"])]
                    if max(idx) >= n:
                        self.err(where, "index out of range")
                    tris += len(idx) // 3
                if ("JOINTS_0" in at) != ("WEIGHTS_0" in at):
                    self.err(where, "JOINTS_0 and WEIGHTS_0 must come together")
                if "JOINTS_0" in at:
                    if skin is None:
                        self.err(where, "skinned attributes on a mesh whose node has no skin")
                    ja, wa = self.doc["accessors"][at["JOINTS_0"]], self.doc["accessors"][at["WEIGHTS_0"]]
                    if ja["componentType"] not in (5121, 5123) or ja["type"] != "VEC4":
                        self.err(where, "JOINTS_0 must be unsigned byte/short VEC4")
                    if wa["type"] != "VEC4" or not (wa["componentType"] == 5126 or (wa.get("normalized") and wa["componentType"] in (5121, 5123))):
                        self.err(where, "WEIGHTS_0 must be float or normalised unsigned VEC4")
                    J, W = self.read(at["JOINTS_0"]), self.read(at["WEIGHTS_0"])
                    bad_sum = bad_joint = bad_zero = 0
                    for j, w in zip(J, W):
                        if min(w) < 0 or abs(sum(w) - 1) > 2e-3:
                            bad_sum += 1
                        if max(j) >= njoints:
                            bad_joint += 1
                        if any(wk == 0 and jk != 0 for jk, wk in zip(j, w)):
                            bad_zero += 1
                    if bad_sum:
                        self.err(where, f"{bad_sum} vertices with weights not summing to 1")
                    if bad_joint:
                        self.err(where, f"{bad_joint} vertices reference joints outside the skin")
                    if bad_zero:
                        self.warnings.append(f"{where}: {bad_zero} vertices with zero weight on a non-zero joint")
                for ti, t in enumerate(prim.get("targets", [])):
                    for name, aid in t.items():
                        a = self.doc["accessors"][aid]
                        if name in ("POSITION", "NORMAL") and (a["type"] != "VEC3" or a["componentType"] != 5126):
                            self.err(f"{where}.targets[{ti}]", f"{name} must be float VEC3")
                        if name == "POSITION" and ("min" not in a or "max" not in a):
                            self.err(f"{where}.targets[{ti}]", "POSITION target has no min/max")
                        if a["count"] != n:
                            self.err(f"{where}.targets[{ti}]", f"{name} count differs from POSITION")
        self.stats.update(vertices=verts, triangles=tris)

    def check_skins_nodes(self):
        nodes = self.doc.get("nodes", [])
        parent = {}
        for i, n in enumerate(nodes):
            for c in n.get("children", []):
                if c in parent:
                    self.err(f"nodes[{c}]", "has more than one parent")
                if c >= len(nodes):
                    self.err(f"nodes[{i}]", f"child {c} does not exist")
                parent[c] = i
            if "matrix" in n and any(k in n for k in ("translation", "rotation", "scale")):
                self.err(f"nodes[{i}]", "has both matrix and TRS")
            if "rotation" in n and abs(math.sqrt(sum(x * x for x in n["rotation"])) - 1) > 1e-3:
                self.err(f"nodes[{i}]", "rotation is not a unit quaternion")
        for i in range(len(nodes)):
            seen, k = set(), i
            while k in parent:
                if k in seen:
                    self.err(f"nodes[{i}]", "is in a cycle")
                    break
                seen.add(k)
                k = parent[k]
        for s in self.doc.get("scenes", []):
            for r in s.get("nodes", []):
                if r in parent:
                    self.err("scenes", f"root node {r} is also a child")
        for si, skin in enumerate(self.doc.get("skins", [])):
            if any(j >= len(nodes) for j in skin["joints"]):
                self.err(f"skins[{si}]", "joint is not a node")
            if "inverseBindMatrices" in skin:
                a = self.doc["accessors"][skin["inverseBindMatrices"]]
                if a["type"] != "MAT4" or a["componentType"] != 5126 or a["count"] != len(skin["joints"]):
                    self.err(f"skins[{si}]", "inverseBindMatrices must be one float MAT4 per joint")
        self.stats.update(nodes=len(nodes), joints=sum(len(s["joints"]) for s in self.doc.get("skins", [])))

    def check_animations(self):
        meshes = self.doc.get("meshes", [])
        nodes = self.doc.get("nodes", [])
        for ai, anim in enumerate(self.doc.get("animations", [])):
            for ci, ch in enumerate(anim["channels"]):
                where = f"animations[{ai}].channels[{ci}]"
                smp = anim["samplers"][ch["sampler"]]
                node, path = ch["target"].get("node"), ch["target"]["path"]
                if node is None or node >= len(nodes):
                    self.err(where, "target node does not exist")
                    continue
                ia = self.doc["accessors"][smp["input"]]
                if ia["type"] != "SCALAR" or ia["componentType"] != 5126 or "min" not in ia or "max" not in ia:
                    self.err(where, "input must be float SCALAR with min/max")
                times = [r[0] for r in self.read(smp["input"])]
                if any(b <= a for a, b in zip(times, times[1:])):
                    self.err(where, "input times are not strictly increasing")
                interp = smp.get("interpolation", "LINEAR")
                per = 3 if interp == "CUBICSPLINE" else 1
                if path == "weights":
                    per *= len(meshes[nodes[node]["mesh"]]["primitives"][0].get("targets", [])) if "mesh" in nodes[node] else 0
                out = self.doc["accessors"][smp["output"]]
                if out["count"] != len(times) * per:
                    self.err(where, f"output count {out['count']} != {len(times)} x {per}")
                want = {"translation": "VEC3", "scale": "VEC3", "rotation": "VEC4", "weights": "SCALAR"}[path]
                if out["type"] != want:
                    self.err(where, f"{path} output must be {want}")
                if path == "rotation" and out["componentType"] == 5126:
                    bad = sum(1 for q in self.read(smp["output"]) if abs(math.sqrt(sum(x * x for x in q)) - 1) > 1e-3)
                    if bad:
                        self.err(where, f"{bad} rotation keys are not unit quaternions")
            self.stats.setdefault("animations", []).append(
                {"name": anim.get("name"), "channels": len(anim["channels"]),
                 "duration": max(self.doc["accessors"][s["input"]]["max"][0] for s in anim["samplers"])})

    def run(self):
        self.check_buffers()
        self.check_skins_nodes()
        self.check_meshes()
        self.check_animations()
        m = self.doc.get("meshes", [])
        self.stats.update(meshes=len(m), primitives=sum(len(x["primitives"]) for x in m),
                          materials=len(self.doc.get("materials", [])), skins=len(self.doc.get("skins", [])),
                          morph_targets=[x.get("extras", {}).get("targetNames") for x in m])
        return not self.errors


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    c = Checker(sys.argv[1])
    ok = c.run()
    if "--json" in sys.argv:
        print(json.dumps({"ok": ok, "errors": c.errors, "warnings": c.warnings, "stats": c.stats}, indent=1))
    else:
        for e in c.errors:
            print("error:", e)
        for w in c.warnings[:20]:
            print("warning:", w)
        print(f"{Path(sys.argv[1]).name}: {'OK' if ok else 'INVALID'} - {len(c.errors)} errors, {len(c.warnings)} warnings | "
              + ", ".join(f"{k} {v}" for k, v in c.stats.items()))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
