#!/usr/bin/env python3
"""Checks src/host/loaders/{obj_glb,gltf_skin,glb_math}.clvr against independent Python.

Builds the CleverLang driver in tests/host/obj_glb, then:

  OBJ     a file with negative indices, polygons, shared and split corners, comments and
          missing normals, against a parser written here (every stream) and tools/ask.py.
  GLB     generated files (tools/gen_test_rig.py, tools/gen_rigged_character.py, the two-material
          twig of tools/test_foliage.py, and a "zoo" built here: matrix and TRS nodes, a mirrored
          node, strips, fans, points, byteStride, normalized UVs, sparse accessors, a node
          outside the scene) against a glTF reader written here from the specification
          (positions, normals, UVs, triangles, materials), tools/ask.py load_glb (triangle
          soup) and tools/check_gltf.py (counts). Tangent frames and component keys are checked
          for their defining properties.
  #part   triangle counts for PART, !PART, *SUFFIX and a part that matches nothing, against
          tools/ask.py and a reimplementation here.
  rig     weight sums, joint ranges, palette, morph weights and deformed vertices and normals
          for several (clip, time, start, speed, loop) against a pure-Python evaluation of glTF
          skinning (LINEAR / STEP / CUBICSPLINE, slerp, morph targets, rigid nodes, lipsync
          curves), within 1e-4 m; and against Blender's glTF importer when Blender is installed.
  bad     truncated, corrupted and cyclic files, and a seeded mutation fuzz, must exit 1 with a
          message (or load): a trap, a signal or a hang is a failure.

  python3 tests/host/test_obj_glb.py [--keep] [--no-blender] [--no-character]
"""

import json
import math
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
CLEVER = os.environ.get("CLEVER_BIN") or "/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever"
BLENDER = os.environ.get("BLENDER", "/Applications/Blender.app/Contents/MacOS/Blender")
BLENDER_PY = next(iter(sorted(Path("/Applications/Blender.app/Contents/Resources").glob("*/python/bin/python3*"))), None)
TOLERANCE = 1e-4   # metres, deformed vertices

checks = 0
skipped = []
WORK = None
DRIVER = None


def ok(cond, what):
    global checks
    if not cond:
        raise AssertionError(what)
    checks += 1


def run(*args, expect=0, timeout=120):
    p = subprocess.run([str(DRIVER), *map(str, args)], cwd=WORK, stdin=subprocess.DEVNULL, capture_output=True,
                       timeout=timeout)
    if expect is not None and p.returncode != expect:
        raise AssertionError(f"driver {' '.join(map(str, args))}: exit {p.returncode}, stderr {p.stderr.decode()!r}")
    return p.returncode, p.stdout.decode(), p.stderr.decode()


def floats(bits):
    return list(struct.unpack(f"<{len(bits)}f", struct.pack(f"<{len(bits)}I", *bits)))


def doubles(bits):
    return list(struct.unpack(f"<{len(bits)}d", struct.pack(f"<{len(bits)}Q", *bits)))


FLOAT_KEYS = ("pos", "nrm", "uv", "tan", "lo", "hi", "values", "palette", "weights", "restPos", "bindPos",
              "durations", "defaultWeights")


def driver(*args):
    d = json.loads(run(*args)[1])
    for k in FLOAT_KEYS:
        if isinstance(d.get(k), list) and not (args[0] == "accessor" and str(args[3]) == "0"):
            d[k] = floats(d[k])
    if "clipTime" in d:
        d["clipTime"] = floats([d["clipTime"]])[0]
    return d


def rows(flat, n):
    return [tuple(flat[i:i + n]) for i in range(0, len(flat), n)]


def dist(a, b):
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))


def worst(a, b):
    ok(len(a) == len(b), f"lengths differ: {len(a)} != {len(b)}")
    return max((dist(p, q) for p, q in zip(a, b)), default=0.0)


# ------------------------------------------------------------------ small matrix library
# 4x4 matrices are row-major nested lists, in double precision.

def ident():
    return [[1.0 if r == c else 0.0 for c in range(4)] for r in range(4)]


def from_cols(v):
    return [[float(v[c * 4 + r]) for c in range(4)] for r in range(4)]


def mm(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)] for r in range(4)]


def point(m, p):
    return tuple(m[r][0] * p[0] + m[r][1] * p[1] + m[r][2] * p[2] + m[r][3] for r in range(3))


def vec(m, p):
    return tuple(m[r][0] * p[0] + m[r][1] * p[1] + m[r][2] * p[2] for r in range(3))


def inverse(m):
    n = len(m)
    a = [list(map(float, m[r])) + [1.0 if r == c else 0.0 for c in range(n)] for r in range(n)]
    for c in range(n):
        piv = max(range(c, n), key=lambda r: abs(a[r][c]))
        a[c], a[piv] = a[piv], a[c]
        d = a[c][c]
        a[c] = [x / d for x in a[c]]
        for r in range(n):
            if r != c and a[r][c] != 0.0:
                f = a[r][c]
                a[r] = [x - f * y for x, y in zip(a[r], a[c])]
    return [row[n:] for row in a]


def linear(m):
    return [row[:3] for row in m[:3]]


def det3(l):
    return (l[0][0] * (l[1][1] * l[2][2] - l[1][2] * l[2][1]) - l[0][1] * (l[1][0] * l[2][2] - l[1][2] * l[2][0])
            + l[0][2] * (l[1][0] * l[2][1] - l[1][1] * l[2][0]))


def normal_matrix(m):
    """transpose(inverse(linear part)), as cofactors over the determinant."""
    a, d = linear(m), det3(linear(m))
    return [[(a[(r + 1) % 3][(c + 1) % 3] * a[(r + 2) % 3][(c + 2) % 3]
              - a[(r + 1) % 3][(c + 2) % 3] * a[(r + 2) % 3][(c + 1) % 3]) / d for c in range(3)] for r in range(3)]


def unit(v, fallback=(0.0, 0.0, 1.0)):
    l = math.sqrt(sum(x * x for x in v))
    return tuple(x / l for x in v) if l > 0 else fallback


def qnorm(q):
    l = math.sqrt(sum(x * x for x in q))
    return tuple(x / l for x in q)


def qmat(q):
    x, y, z, w = qnorm(q)
    return [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
            [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
            [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]


def trs(t, q, s):
    r = qmat(q)
    return [[r[0][0] * s[0], r[0][1] * s[1], r[0][2] * s[2], t[0]],
            [r[1][0] * s[0], r[1][1] * s[1], r[1][2] * s[2], t[1]],
            [r[2][0] * s[0], r[2][1] * s[1], r[2][2] * s[2], t[2]],
            [0.0, 0.0, 0.0, 1.0]]


def axis_quat(angle, axis):
    s = math.sin(angle / 2)
    return (axis[0] * s, axis[1] * s, axis[2] * s, math.cos(angle / 2))


def slerp(a, b, u):
    d = sum(x * y for x, y in zip(a, b))
    if d < 0:
        b, d = tuple(-x for x in b), -d
    if d > 0.9999995:
        return qnorm(tuple(x + (y - x) * u for x, y in zip(a, b)))
    th = math.acos(min(d, 1.0))
    wa, wb = math.sin((1 - u) * th) / math.sin(th), math.sin(u * th) / math.sin(th)
    return tuple(wa * x + wb * y for x, y in zip(a, b))


def zup(p):
    return (p[0], -p[2], p[1])


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def sub(a, b):
    return tuple(x - y for x, y in zip(a, b))


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


# ------------------------------------------------------------------ writing GLB files

FLOAT, UINT, USHORT, UBYTE, SHORT, BYTE = 5126, 5125, 5123, 5121, 5122, 5120
FMT = {FLOAT: ("f", 4), UINT: ("I", 4), USHORT: ("H", 2), UBYTE: ("B", 1), SHORT: ("h", 2), BYTE: ("b", 1)}
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}


class Blob:
    """Accumulates the BIN chunk with its bufferViews and accessors."""

    def __init__(self):
        self.data, self.views, self.accessors = bytearray(), [], []

    def view(self, raw, stride=None):
        self.data += b"\0" * (-len(self.data) % 4)
        v = {"buffer": 0, "byteOffset": len(self.data), "byteLength": len(raw)}
        if stride:
            v["byteStride"] = stride
        self.data += raw
        self.views.append(v)
        return len(self.views) - 1

    def acc(self, values, kind, comp=FLOAT, normalized=False, **extra):
        n = WIDTH[kind]
        flat = [x for row in values for x in (row if n > 1 else [row])]
        a = {"bufferView": self.view(struct.pack(f"<{len(flat)}{FMT[comp][0]}", *flat)), "componentType": comp,
             "count": len(values), "type": kind}
        if normalized:
            a["normalized"] = True
        a.update(extra)
        self.accessors.append(a)
        return len(self.accessors) - 1

    def raw(self, a):
        self.accessors.append(a)
        return len(self.accessors) - 1


def glb_bytes(doc, blob=b"", pad_json=True):
    js = json.dumps(doc).encode()
    if pad_json:
        js += b" " * (-len(js) % 4)
    blob = bytes(blob) + b"\0" * (-len(blob) % 4)
    body = struct.pack("<II", len(js), 0x4E4F534A) + js
    if blob:
        body += struct.pack("<II", len(blob), 0x004E4942) + blob
    return struct.pack("<III", 0x46546C67, 2, 12 + len(body)) + body


def write_glb(name, doc, b):
    doc = dict(doc)
    doc.setdefault("asset", {"version": "2.0"})
    doc["buffers"] = [{"byteLength": len(b.data)}]
    doc["bufferViews"], doc["accessors"] = b.views, b.accessors
    (WORK / name).write_bytes(glb_bytes(doc, b.data))
    return name


def split_glb(data):
    jlen = struct.unpack_from("<I", data, 12)[0]
    return json.loads(data[20:20 + jlen]), data[20 + jlen + 8:]


# ------------------------------------------------------------------ an independent glTF reader

class Ref:
    """glTF 2.0 evaluated straight from the specification, in double precision."""

    def __init__(self, path):
        self.doc, self.bin = split_glb(Path(path).read_bytes())
        d = self.doc
        self.nodes = d.get("nodes", [])
        self.parent = {}
        for i, n in enumerate(self.nodes):
            for c in n.get("children", []):
                self.parent[c] = i
        if "scenes" in d:
            roots = list(d["scenes"][d.get("scene", 0)].get("nodes", []))
        else:
            roots = [i for i in range(len(self.nodes)) if i not in self.parent]
        self.order = []      # breadth first, as the loader flattens
        queue = list(roots)
        while queue:
            n = queue.pop(0)
            self.order.append(n)
            queue += self.nodes[n].get("children", [])

    def read(self, index):
        a = self.doc["accessors"][index]
        fmt, size = FMT[a["componentType"]]
        n, count = WIDTH[a["type"]], a["count"]
        out = [[0.0] * n for _ in range(count)]

        def get(view_index, offset, k, f=fmt, width=n, stride=None):
            v = self.doc["bufferViews"][view_index]
            step = stride or v.get("byteStride") or struct.calcsize("<" + f * width)
            return list(struct.unpack_from("<" + f * width, self.bin, v.get("byteOffset", 0) + offset + k * step))

        if "bufferView" in a:
            out = [get(a["bufferView"], a.get("byteOffset", 0), k) for k in range(count)]
        if "sparse" in a:
            s = a["sparse"]
            ifmt = FMT[s["indices"]["componentType"]][0]
            for k in range(s["count"]):
                at = get(s["indices"]["bufferView"], s["indices"].get("byteOffset", 0), k, ifmt, 1, struct.calcsize(ifmt))[0]
                out[at] = get(s["values"]["bufferView"], s["values"].get("byteOffset", 0), k, fmt, n, size * n)
        if a.get("normalized"):
            scale = {UBYTE: 255.0, USHORT: 65535.0, BYTE: 127.0, SHORT: 32767.0}[a["componentType"]]
            out = [[max(x / scale, -1.0) for x in row] for row in out]
        return [row[0] for row in out] if n == 1 else [tuple(row) for row in out]

    def rest_trs(self, i):
        n = self.nodes[i]
        return (tuple(n.get("translation", (0, 0, 0))), tuple(n.get("rotation", (0, 0, 0, 1))),
                tuple(n.get("scale", (1, 1, 1))))

    def local(self, i, pose=None):
        n = self.nodes[i]
        if "matrix" in n:
            return from_cols(n["matrix"])
        t, r, s = pose[i] if pose else self.rest_trs(i)
        return trs(t, r, s)

    def globals(self, pose=None, override=None):
        g = {}

        def world(i):
            if i not in g:
                m = self.local(i, pose)
                if i in self.parent:
                    m = mm(world(self.parent[i]), m)
                if override and i in override:
                    pitch, yaw, roll = override[i]
                    r = mm3(mm3(qmat(axis_quat(yaw, (0, 1, 0))), qmat(axis_quat(pitch, (1, 0, 0)))),
                            qmat(axis_quat(roll, (0, 0, 1))))
                    l = mm3(r, linear(m))
                    m = [l[0] + [m[0][3]], l[1] + [m[1][3]], l[2] + [m[2][3]], [0.0, 0.0, 0.0, 1.0]]
                g[i] = m
            return g[i]

        for i in range(len(self.nodes)):
            world(i)
        return g

    def mesh_nodes(self):
        """(node, mesh, primitive) for every triangle primitive, in the loader's order."""
        if not self.nodes and "scenes" not in self.doc:
            return [(None, m, p) for m in self.doc.get("meshes", []) for p in m["primitives"] if p.get("mode", 4) > 3]
        out = []
        for n in self.order:
            if "mesh" in self.nodes[n]:
                mesh = self.doc["meshes"][self.nodes[n]["mesh"]]
                out += [(n, mesh, p) for p in mesh["primitives"] if p.get("mode", 4) > 3]
        return out

    @staticmethod
    def triangles(prim, count, indices, flip_all):
        mode = prim.get("mode", 4)
        seq = indices if indices is not None else list(range(count))
        tris = []
        if mode == 4:
            tris = [(seq[k], seq[k + 1], seq[k + 2]) for k in range(0, len(seq) - 2, 3)]
        elif mode == 5:   # spec: p_i = {v_i, v_(i+(1+i%2)), v_(i+(2-i%2))}
            tris = [(seq[i], seq[i + 1 + i % 2], seq[i + 2 - i % 2]) for i in range(len(seq) - 2)]
        elif mode == 6:   # spec: p_i = {v_(i+1), v_(i+2), v_0}
            tris = [(seq[i + 1], seq[i + 2], seq[0]) for i in range(len(seq) - 2)]
        return [(a, c, b) if flip_all else (a, b, c) for a, b, c in tris]

    def flatten(self, bind_space=False):
        """The static mesh: Z-up positions and normals, UVs, triangles, per-triangle material."""
        g = self.globals()
        pos, nrm, uv, tris, mats, given_tan = [], [], [], [], [], []
        for n, mesh, prim in self.mesh_nodes():
            world = ident() if n is None or (bind_space and "skin" in self.nodes[n]) else g[n]
            attr = prim["attributes"]
            p = self.read(attr["POSITION"])
            base = len(pos)
            wp = [point(world, q) for q in p]
            flip = det3(linear(world)) < 0
            idx = self.read(prim["indices"]) if "indices" in prim else None
            local_tris = self.triangles(prim, len(p), idx, flip)
            if "NORMAL" in attr:
                nm = normal_matrix(world)
                wn = [unit(tuple(sum(nm[r][c] * q[c] for c in range(3)) for r in range(3))) for q in self.read(attr["NORMAL"])]
            else:
                acc = [[0.0, 0.0, 0.0] for _ in p]
                for a, b, c in local_tris:
                    f = cross(sub(wp[b], wp[a]), sub(wp[c], wp[a]))
                    for v in (a, b, c):
                        for k in range(3):
                            acc[v][k] += f[k]
                wn = [unit(a) for a in acc]
            pos += [zup(q) for q in wp]
            nrm += [zup(q) for q in wn]
            uv += self.read(attr["TEXCOORD_0"]) if "TEXCOORD_0" in attr else [(0.0, 0.0)] * len(p)
            if "TANGENT" in attr:
                l = linear(world)
                for t in self.read(attr["TANGENT"]):
                    v = unit(tuple(sum(l[r][c] * t[c] for c in range(3)) for r in range(3)))
                    given_tan.append((*zup(v), -t[3] if flip else t[3]))
            else:
                given_tan += [None] * len(p)
            tris += [(a + base, b + base, c + base) for a, b, c in local_tris]
            mats += [prim.get("material", 0xFFFFFFFF)] * len(local_tris)
        return {"pos": pos, "nrm": nrm, "uv": uv, "tris": tris, "mats": mats, "tan": given_tan}

    # ---------------------------------------------------------------- animation

    def clip_time(self, clip, t, start, speed, loop):
        ct = struct.unpack("<f", struct.pack("<f", t * speed + start))[0]
        dur = self.duration(clip)
        if dur <= 0:
            return ct
        return ct % dur if loop else min(max(ct, 0.0), dur)

    def duration(self, clip):
        anim = self.doc["animations"][clip]
        return max((self.read(anim["samplers"][c["sampler"]]["input"])[-1] for c in anim["channels"]), default=0.0)

    def sample(self, sampler, t, width, rotation):
        times = self.read(sampler["input"])
        flat = self.read(sampler["output"])
        flat = [x for row in flat for x in (row if isinstance(row, tuple) else (row,))]
        mode = sampler.get("interpolation", "LINEAR")
        per = width * (3 if mode == "CUBICSPLINE" else 1)
        keys = [flat[k * per:(k + 1) * per] for k in range(len(times))]
        value = (lambda k: keys[k][width:2 * width]) if mode == "CUBICSPLINE" else (lambda k: keys[k])
        if t <= times[0] or len(times) == 1:
            return tuple(value(0))
        if t >= times[-1]:
            return tuple(value(len(times) - 1))
        k = max(i for i in range(len(times) - 1) if times[i] <= t)
        t0, t1 = times[k], times[k + 1]
        u = (t - t0) / (t1 - t0) if t1 > t0 else 0.0
        if mode == "STEP":
            return tuple(value(k))
        if mode == "CUBICSPLINE":
            dt = t1 - t0
            v0, b0 = keys[k][width:2 * width], keys[k][2 * width:]
            a1, v1 = keys[k + 1][:width], keys[k + 1][width:2 * width]
            out = tuple((2 * u ** 3 - 3 * u ** 2 + 1) * v0[i] + dt * (u ** 3 - 2 * u ** 2 + u) * b0[i]
                        + (-2 * u ** 3 + 3 * u ** 2) * v1[i] + dt * (u ** 3 - u ** 2) * a1[i] for i in range(width))
            return qnorm(out) if rotation else out
        if rotation:
            return slerp(tuple(keys[k]), tuple(keys[k + 1]), u)
        return tuple(a + (b - a) * u for a, b in zip(keys[k], keys[k + 1]))

    def targets_of(self, n):
        mesh = self.doc["meshes"][self.nodes[n]["mesh"]]
        return len(mesh["primitives"][0].get("targets", []))

    def target_names(self, n):
        mesh = self.doc["meshes"][self.nodes[n]["mesh"]]
        names = mesh.get("extras", {}).get("targetNames", [])
        return [names[k] if k < len(names) else f"target{k}" for k in range(self.targets_of(n))]

    def pose(self, clip, ct, curves=None, scene_t=0.0):
        """(globals, morph weights per mesh node) of clip `clip` (None: rest) at clip time ct."""
        pose = {i: list(self.rest_trs(i)) for i in range(len(self.nodes))}
        weights = {}
        for n in self.order:
            node = self.nodes[n]
            if "mesh" in node and self.targets_of(n):
                d = node.get("weights") or self.doc["meshes"][node["mesh"]].get("weights") or []
                weights[n] = [d[k] if k < len(d) else 0.0 for k in range(self.targets_of(n))]
        if clip is not None:
            anim = self.doc["animations"][clip]
            for ch in anim["channels"]:
                n, path = ch["target"]["node"], ch["target"]["path"]
                s = anim["samplers"][ch["sampler"]]
                if path == "weights":
                    if n in weights:
                        weights[n] = list(self.sample(s, ct, len(weights[n]), False))
                elif path in ("translation", "rotation", "scale"):
                    slot = ("translation", "rotation", "scale").index(path)
                    pose[n][slot] = self.sample(s, ct, 4 if slot == 1 else 3, slot == 1)
        override = {}
        if curves:
            def at(values):
                x = scene_t * curves["fps"]
                if x <= 0:
                    return values[0]
                if x >= curves["frames"] - 1:
                    return values[curves["frames"] - 1]
                i = int(x)
                return values[i] + (values[i + 1] - values[i]) * (x - i)
            for name, values in curves.get("morph", {}).items():
                for n in weights:
                    for k, have in enumerate(self.target_names(n)):
                        if have.lower() == name.lower():
                            weights[n][k] = at(values)
            for bone, axes in curves.get("bones", {}).items():
                for i, node in enumerate(self.nodes):
                    have = node.get("name", f"node{i}").lower()
                    if have == bone.lower() or any(have.endswith(sep + bone.lower()) for sep in ":_."):
                        o = override.setdefault(i, [0.0, 0.0, 0.0])
                        for a, key in enumerate(("pitch", "yaw", "roll")):
                            if key in axes:
                                o[a] += at(axes[key])
                        break
        return self.globals(pose, override), weights

    def deform(self, clip, ct, curves=None, scene_t=0.0):
        """Deformed Z-up positions and normals in the loader's vertex order."""
        g, weights = self.pose(clip, ct, curves, scene_t)
        rest = self.globals()
        pos, nrm = [], []
        for n, mesh, prim in self.mesh_nodes():
            node = self.nodes[n]
            attr = prim["attributes"]
            p = [list(q) for q in self.read(attr["POSITION"])]
            given = "NORMAL" in attr
            nn = [list(q) for q in self.read(attr["NORMAL"])] if given else None
            for k, target in enumerate(prim.get("targets", [])):
                w = weights[n][k]
                if "POSITION" in target:
                    for q, d in zip(p, self.read(target["POSITION"])):
                        for c in range(3):
                            q[c] += w * d[c]
                if "NORMAL" in target and given:
                    for q, d in zip(nn, self.read(target["NORMAL"])):
                        for c in range(3):
                            q[c] += w * d[c]
            skinned = "skin" in node and "JOINTS_0" in attr and "WEIGHTS_0" in attr
            # a vertex without influences follows its node rigidly, relative to where it was
            # loaded: bind space for the mesh of a skinned node, the rest pose otherwise
            rigid = mm(g[n], inverse(rest[n])) if "skin" in node else g[n]
            if skinned:
                skin = self.doc["skins"][node["skin"]]
                ibm = [from_cols(m) for m in self.read(skin["inverseBindMatrices"])] if "inverseBindMatrices" in skin \
                    else [ident()] * len(skin["joints"])
                jm = [mm(g[j], ibm[k]) for k, j in enumerate(skin["joints"])]
                joints, wts = self.read(attr["JOINTS_0"]), self.read(attr["WEIGHTS_0"])
            for v in range(len(p)):
                m = rigid
                if skinned:
                    infl = [(int(j), w) for j, w in zip(joints[v], wts[v]) if w > 0]
                    total = sum(w for _, w in infl)
                    if total > 0:
                        m = [[sum(w / total * jm[j][r][c] for j, w in infl) for c in range(4)] for r in range(4)]
                pos.append(zup(point(m, p[v])))
                if given:
                    nmx = normal_matrix(m)
                    nrm.append(zup(unit(tuple(sum(nmx[r][c] * nn[v][c] for c in range(3)) for r in range(3)))))
                else:
                    nrm.append(None)
        return pos, nrm, g, weights


def mm3(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(3)) for c in range(3)] for r in range(3)]


def canon(tri):
    k = tri.index(min(tri))
    return tri[k:] + tri[:k]


def soup(pos, tris):
    """Order-independent triangle soup on a 10 um grid."""
    key = lambda p: tuple(round(c * 1e5) for c in p)
    out = []
    for t in tris:
        ks = tuple(key(pos[i]) for i in t)
        k = ks.index(min(ks))
        out.append(ks[k:] + ks[:k])
    return sorted(out)


# ------------------------------------------------------------------ fixtures

def grid(nx, ny, f):
    pos = [f(x / (nx - 1), y / (ny - 1)) for y in range(ny) for x in range(nx)]
    idx = []
    for y in range(ny - 1):
        for x in range(nx - 1):
            a = y * nx + x
            idx += [a, a + 1, a + nx + 1, a, a + nx + 1, a + nx]
    return pos, idx


def make_zoo():
    b = Blob()
    pos, idx = grid(4, 3, lambda u, v: (u, v, 0.2 * math.sin(3 * u) * v))
    nrm = [unit((-0.6 * math.cos(3 * u / 1.0) * 0.5, 0.1, 1.0)) for (u, _, _) in pos]
    uvs = [(p[0], 1 - p[1]) for p in pos]
    tan = [(*unit((1.0, 0.0, 0.3 * p[1])), 1.0 if i % 2 else -1.0) for i, p in enumerate(pos)]
    m0 = {"attributes": {"POSITION": b.acc(pos, "VEC3"), "NORMAL": b.acc(nrm, "VEC3"), "TEXCOORD_0": b.acc(uvs, "VEC2"),
                         "TANGENT": b.acc(tan, "VEC4")}, "indices": b.acc(idx, "SCALAR", UINT), "material": 0}
    # a strip without normals, a fan with normalized u8 UVs, points, interleaved unindexed triangles
    strip = [(0.3 * (i // 2), float(i % 2), 0.05 * i) for i in range(9)]
    p_strip = {"attributes": {"POSITION": b.acc(strip, "VEC3")}, "indices": b.acc(list(range(9)), "SCALAR", USHORT),
               "mode": 5, "material": 1}
    fan = [(0.0, 0.0, 1.0)] + [(math.cos(a), math.sin(a), 1.0 + 0.1 * a) for a in (0.0, 0.7, 1.4, 2.1, 2.8)]
    p_fan = {"attributes": {"POSITION": b.acc(fan, "VEC3"),
                            "TEXCOORD_0": b.acc([(i * 40, 255 - i * 30) for i in range(6)], "VEC2", UBYTE, True)},
             "indices": b.acc([0, 1, 2, 3, 4, 5], "SCALAR", UBYTE), "mode": 6}
    p_points = {"attributes": {"POSITION": b.acc(fan, "VEC3")}, "mode": 0, "material": 0}
    tri_pos = [(0, 0, 2), (1, 0, 2), (0, 1, 2), (1, 0, 2.5), (1, 1, 2.5), (0, 1, 2.5)]
    tri_nrm = [(0, 0, 1)] * 3 + [unit((0.2, 0.1, 1))] * 3
    inter = b"".join(struct.pack("<6f", *p, *n) + b"\xAA" * 4 for p, n in zip(tri_pos, tri_nrm))
    iv = b.view(inter, stride=28)
    p_inter = {"attributes": {
        "POSITION": b.raw({"bufferView": iv, "componentType": FLOAT, "count": 6, "type": "VEC3"}),
        "NORMAL": b.raw({"bufferView": iv, "byteOffset": 12, "componentType": FLOAT, "count": 6, "type": "VEC3"}),
        "TEXCOORD_0": b.acc([(i * 9000, 65535 - i * 7000) for i in range(6)], "VEC2", USHORT, True)}, "material": 2}
    # sparse: a dense base with three displaced vertices, and one with no bufferView at all
    spos, sidx = grid(3, 3, lambda u, v: (u, v, 0.0))
    base = b.acc(spos, "VEC3")
    si = b.view(struct.pack("<3H", 1, 4, 7))
    sv = b.view(struct.pack("<9f", 0.5, 0, 0.4, 0.5, 0.5, 0.9, 0.5, 1, 0.4))
    sparse = b.raw({"bufferView": b.accessors[base]["bufferView"], "componentType": FLOAT, "count": 9, "type": "VEC3",
                    "sparse": {"count": 3, "indices": {"bufferView": si, "componentType": USHORT}, "values": {"bufferView": sv}}})
    zi = b.view(struct.pack("<2B", 1, 2))
    zv = b.view(struct.pack("<6f", 1, 0, 0, 0, 1, 0))
    zeros = b.raw({"componentType": FLOAT, "count": 3, "type": "VEC3",
                   "sparse": {"count": 2, "indices": {"bufferView": zi, "componentType": UBYTE}, "values": {"bufferView": zv}}})
    p_sparse = {"attributes": {"POSITION": sparse}, "indices": b.acc(sidx, "SCALAR", UINT), "material": 1}
    p_zeros = {"attributes": {"POSITION": zeros}, "material": 3}
    q = axis_quat(math.radians(30), (0, 1, 0))
    mirror = [-1, 0, 0, 0, 0, 0.8, 0.6, 0, 0, -0.6, 0.8, 0, 0.5, -1, 2, 1]
    doc = {
        "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [
            {"name": "root", "translation": [1, 2, 3], "rotation": [2 * c for c in q], "scale": [1, 2, 1], "children": [1, 2]},
            {"name": "mirror", "matrix": mirror, "mesh": 0},
            {"name": "mixed", "mesh": 1, "children": [3], "translation": [0, 0, -1]},
            {"name": "sparse", "scale": [-1, 1, 1.5], "rotation": list(axis_quat(1.1, unit((1, 1, 0)))), "mesh": 2},
            {"name": "outside", "mesh": 0},
        ],
        "materials": [{"name": "Bark-A"}, {"name": "leaf-B"}, {}, {"name": "Trunk_bark"}],
        "meshes": [{"primitives": [m0]}, {"primitives": [p_strip, p_fan, p_points, p_inter]},
                   {"primitives": [p_sparse, p_zeros]}],
    }
    return write_glb("zoo.glb", doc, b)


def make_noscene():
    b = Blob()
    pos, idx = grid(3, 3, lambda u, v: (u, 0.3 * u * v, v))
    prim = {"attributes": {"POSITION": b.acc(pos, "VEC3")}, "indices": b.acc(idx, "SCALAR", USHORT)}
    doc = {"nodes": [{"mesh": 0, "translation": [0, 1, 0]}, {"children": [0], "scale": [2, 2, 2]}, {"mesh": 0}],
           "meshes": [{"primitives": [prim]}]}
    write_glb("noscene.glb", doc, b)
    doc = {"meshes": [{"primitives": [prim]}, {"primitives": [prim, prim]}]}
    write_glb("nonodes.glb", doc, b)


def make_rig2():
    """Three joints under a matrix node, a skinned strip, a rigid morphing prop, two clips."""
    b = Blob()
    world = [0.0, 0.0, -1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.2, 0.1, -0.3, 1.0]
    head_rot = axis_quat(0.3, (1, 0, 0))
    nodes = [
        {"name": "Armature_root", "children": [1], "translation": [0, 0.1, 0]},
        {"name": "spine", "children": [2], "translation": [0, 1, 0]},
        {"name": "mixamorig:Head", "children": [4], "translation": [0, 1, 0], "rotation": list(head_rot)},
        {"name": "body", "mesh": 0, "skin": 0, "translation": [5, 5, 5]},
        {"name": "prop", "mesh": 1, "translation": [0.3, 0, 0], "scale": [1, 2, 1], "weights": [0.5]},
        {"name": "world", "matrix": world, "children": [0]},
    ]
    # rest globals of the joints, for the inverse bind matrices
    ref_parent = {1: 0, 2: 1, 0: 5, 4: 2}
    local = {i: (from_cols(n["matrix"]) if "matrix" in n else
                 trs(n.get("translation", (0, 0, 0)), n.get("rotation", (0, 0, 0, 1)), n.get("scale", (1, 1, 1))))
             for i, n in enumerate(nodes)}

    def world_of(i):
        return mm(world_of(ref_parent[i]), local[i]) if i in ref_parent else local[i]

    ibm = [inverse(world_of(j)) for j in (0, 1, 2)]
    ibm_cols = [tuple(m[r][c] for c in range(4) for r in range(4)) for m in ibm]
    rings, pos, nrm, uv, joints, weights, idx = 13, [], [], [], [], [], []
    for r in range(rings):
        y = 2.2 * r / (rings - 1)
        for s in range(4):
            a = 2 * math.pi * s / 4
            n = (math.cos(a), 0.0, math.sin(a))
            pos.append(point(world_of(5), (0.2 * n[0], y + 0.1, 0.2 * n[2])))
            nrm.append(vec(world_of(5), n))
            uv.append((s / 4, r / (rings - 1)))
            w2 = min(max((y - 0.8) / 0.6, 0.0), 1.0)
            w1 = min(max(y / 0.7, 0.0), 1.0) * (1 - w2)
            q = [round(255 * (1 - w1 - w2)), round(255 * w1), 0]
            q[2] = 255 - q[0] - q[1]
            # influences in a shuffled slot order, with an unused slot pointing past the skin
            joints.append((2, 0, 1, 65535))
            weights.append((q[2], q[0], q[1], 0))
    weights[5] = (0, 0, 0, 0)    # no influence: rigid with the mesh node
    for r in range(rings - 1):
        for s in range(4):
            a, c = r * 4 + s, r * 4 + (s + 1) % 4
            idx += [a, c, c + 4, a, c + 4, a + 4]
    smile_p = [(0.05 * p[1], 0.0, 0.02) if i % 3 == 0 else (0.0, 0.0, 0.0) for i, p in enumerate(pos)]
    smile_n = [(0.0, 0.1, 0.0) if i % 3 == 0 else (0.0, 0.0, 0.0) for i in range(len(pos))]
    si = b.view(struct.pack("<3H", 2, 30, 51))
    sv = b.view(struct.pack("<9f", 0.1, 0.2, 0.3, -0.2, 0.1, 0.0, 0.0, 0.3, -0.1))
    sparse = b.raw({"componentType": FLOAT, "count": len(pos), "type": "VEC3",
                    "sparse": {"count": 3, "indices": {"bufferView": si, "componentType": USHORT}, "values": {"bufferView": sv}}})
    body = {"attributes": {"POSITION": b.acc(pos, "VEC3"), "NORMAL": b.acc(nrm, "VEC3"), "TEXCOORD_0": b.acc(uv, "VEC2"),
                           "JOINTS_0": b.acc(joints, "VEC4", USHORT), "WEIGHTS_0": b.acc(weights, "VEC4", UBYTE, True)},
            "indices": b.acc(idx, "SCALAR", USHORT), "material": 0,
            "targets": [{"POSITION": b.acc(smile_p, "VEC3"), "NORMAL": b.acc(smile_n, "VEC3")}, {"POSITION": sparse}]}
    ppos, pidx = grid(3, 3, lambda u, v: (0.2 * u, 0.2 * v, 0.0))
    prop = {"attributes": {"POSITION": b.acc(ppos, "VEC3"), "NORMAL": b.acc([(0.0, 0.0, 1.0)] * 9, "VEC3")},
            "indices": b.acc(pidx, "SCALAR", UBYTE),
            "targets": [{"POSITION": b.acc([(0.0, 0.0, 0.1 * p[0] / 0.2) for p in ppos], "VEC3")}]}
    qa, qb, qc = axis_quat(0.0, (0, 0, 1)), axis_quat(2.4, (0, 0, 1)), axis_quat(-1.0, unit((1, 0, 1)))
    qb = tuple(-x for x in qb)   # the same rotation, the far side of the sphere: slerp must take the short way
    t3 = b.acc([0.0, 1.0, 2.0], "SCALAR")
    t2 = b.acc([0.0, 2.0], "SCALAR")
    t4 = b.acc([0.25, 0.5, 1.5, 1.75], "SCALAR")
    cubic_rot = []
    for q, (tin, tout) in zip((head_rot, axis_quat(1.2, (0, 1, 0)), axis_quat(0.9, unit((1, 1, 0)))),
                              (((0, 0, 0, 0), (0.3, 0, 0.2, 0)), ((0.1, 0.4, 0, 0), (0, -0.5, 0.2, 0.1)),
                               ((0.2, 0, 0, -0.1), (0, 0, 0, 0)))):
        cubic_rot += [tin, q, tout]
    cubic_w = [0.0, 0.0, 1.5, 0.3, 1.0, -0.8, 0.0, 0.2, 0.0]   # in, value, out per key; one target
    wave = {"name": "wave", "samplers": [
        {"input": t3, "output": b.acc([qa, qb, qc], "VEC4")},
        {"input": t3, "output": b.acc(cubic_rot, "VEC4"), "interpolation": "CUBICSPLINE"},
        {"input": t4, "output": b.acc([(0, 0.1, 0), (0.2, 0.1, 0), (0.2, 0.4, 0.1), (0, 0.1, 0.3)], "VEC3"), "interpolation": "STEP"},
        {"input": t2, "output": b.acc([(1, 1, 1), (1.5, 0.7, 1.2)], "VEC3")},
        {"input": t2, "output": b.acc([0.0, 1.0, 0.8, 0.1], "SCALAR")},
        {"input": t3, "output": b.acc(cubic_w, "SCALAR"), "interpolation": "CUBICSPLINE"},
        {"input": t2, "output": b.acc([(0.3, 0, 0), (0.3, 0.5, 0.2)], "VEC3")},
        {"input": t2, "output": b.acc([(5, 5, 5), (5, 5.5, 5)], "VEC3")},
    ], "channels": [
        {"sampler": 0, "target": {"node": 1, "path": "rotation"}},
        {"sampler": 1, "target": {"node": 2, "path": "rotation"}},
        {"sampler": 2, "target": {"node": 0, "path": "translation"}},
        {"sampler": 3, "target": {"node": 1, "path": "scale"}},
        {"sampler": 4, "target": {"node": 3, "path": "weights"}},
        {"sampler": 5, "target": {"node": 4, "path": "weights"}},
        {"sampler": 6, "target": {"node": 4, "path": "translation"}},
        {"sampler": 7, "target": {"node": 3, "path": "translation"}},
        {"sampler": 0, "target": {"node": 0, "path": "weights"}},        # no morph targets there: skipped
        {"sampler": 0, "target": {"node": 1, "path": "pointer"}},        # unknown path: skipped
    ]}
    nod = {"samplers": [{"input": b.acc([0.0, 0.5], "SCALAR"), "output": b.acc([(0, 1, 0), (0.2, 1.1, 0)], "VEC3")}],
           "channels": [{"sampler": 0, "target": {"node": 2, "path": "translation"}}]}
    doc = {
        "scene": 0, "scenes": [{"nodes": [5, 3]}], "nodes": nodes,
        "materials": [{"name": "skin"}],
        "skins": [{"joints": [0, 1, 2], "inverseBindMatrices": b.acc(ibm_cols, "MAT4"), "skeleton": 0}],
        "meshes": [{"primitives": [body], "weights": [0.25, 0.0], "extras": {"targetNames": ["smile"]}},
                   {"primitives": [prop], "weights": [0.9], "extras": {"targetNames": ["open"]}}],
        "animations": [wave, nod],
    }
    write_glb("rig2.glb", doc, b)
    curves = {"fps": 10, "frames": 21,
              "morph": {"SMILE": [0.04 * i for i in range(21)], "nothing": [0.0] * 21},
              "bones": {"head": {"yaw": [0.03 * i for i in range(21)], "pitch": [0.2 - 0.02 * i for i in range(21)]},
                        "SPINE": {"roll": [0.01 * i * i for i in range(21)]},
                        "tail": {"roll": [1.0] * 21}}}
    (WORK / "curves.json").write_text(json.dumps(curves))
    return curves


def make_twig():
    from test_foliage import write_glb as twig
    twig(WORK / "twig.glb")


OBJ_TEXT = """# a comment line
o thing
v 0 0 0
v 1 0 0   # trailing comment
v 1 1 0
v 0 1 0
v 0.5 0.5 1.25
v 2 0 0
v 2 1 0.5
vt 0 0
vt 1 0
vt 1 1
vt 0 1
vt 0.5
vn 0 0 2
vn 0 0 0
vn 1 0 0
s off
usemtl whatever
f 1/1/1 2/2/1 3/3/1 4/4/1
f 1/1 2/2 5/5
f -6//3 -5//3 -3//3
f 2 6 7 3
f 3/3/1 4/4/1 5/5/2
f 1/1/1 4/4/1 5
f +2/2/1 3/3/1 7
"""


# ------------------------------------------------------------------ tests

def obj_reference(text):
    """v / vt / vn / f as the OBJ format defines them, one vertex per distinct corner."""
    v, vt, vn, verts, lookup, tris = [], [], [], [], {}, []
    for line in text.split("\n"):
        f = line.split("#")[0].split()
        if len(f) < 2:
            continue
        if f[0] == "v":
            v.append(tuple(float(x) for x in f[1:4]))
        elif f[0] == "vt":
            vt.append((float(f[1]), 1.0 - (float(f[2]) if len(f) > 2 else 0.0)))
        elif f[0] == "vn":
            vn.append(unit(tuple(float(x) for x in f[1:4])))
        elif f[0] == "f":
            corner = []
            for tok in f[1:]:
                parts = tok.split("/")
                res = lambda s, n: None if not s else (int(s) - 1 if int(s) > 0 else n + int(s))
                key = (res(parts[0], len(v)), res(parts[1], len(vt)) if len(parts) > 1 else None,
                       res(parts[2], len(vn)) if len(parts) > 2 else None)
                if key not in lookup:
                    lookup[key] = len(verts)
                    verts.append(key)
                corner.append(lookup[key])
            tris += [(corner[0], corner[k], corner[k + 1]) for k in range(1, len(corner) - 1)]
    acc = [[0.0] * 3 for _ in v]
    for a, b, c in tris:
        pa, pb, pc = (v[verts[i][0]] for i in (a, b, c))
        f = cross(sub(pb, pa), sub(pc, pa))
        for i in (a, b, c):
            for k in range(3):
                acc[verts[i][0]][k] += f[k]
    pos = [v[p] for p, _, _ in verts]
    uv = [vt[t] if t is not None else (0.0, 0.0) for _, t, _ in verts]
    nrm = [vn[n] if n is not None else unit(acc[p]) for p, _, n in verts]
    return pos, uv, nrm, tris


def check_frames(name, d, given=None):
    """Tangents are unit, orthogonal to the normal and carry a +-1 sign; keys follow connectivity."""
    pos, nrm, tan = rows(d["pos"], 3), rows(d["nrm"], 3), rows(d["tan"], 4)
    tris = rows(d["idx"], 3)
    uvs = rows(d["uv"], 2)
    signs = [set() for _ in pos]     # orientation of the UV mapping of each vertex's triangles
    for a, b, c in tris:
        det = (uvs[b][0] - uvs[a][0]) * (uvs[c][1] - uvs[a][1]) - (uvs[b][1] - uvs[a][1]) * (uvs[c][0] - uvs[a][0])
        for i in (a, b, c):
            signs[i].add(det > 0)
    with_tan = skew = 0
    for i, (n, t) in enumerate(zip(nrm, tan)):
        if t[3] != 0.0:
            with_tan += 1
            ok(abs(math.sqrt(dot(t[:3], t[:3])) - 1) < 1e-4 and abs(t[3]) == 1.0, f"{name}: tangent {t} is unit with a +-1 sign")
            if abs(dot(t[:3], n)) > 1e-3:
                # Only where the UV gradients of a vertex's triangles cancel (a wrap seam: both
                # orientations meet) is the normalized residue rounding noise, in the C as here.
                skew += 1
                ok(len(signs[i]) == 2 or given is not None and given[i] is not None,
                   f"{name}: tangent {t} of vertex {i} is not orthogonal to its normal {n}")
        else:
            ok(t[:3] == (0.0, 0.0, 0.0), f"{name}: a vertex without a tangent is zero")
    parent = list(range(len(pos)))

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    for t in tris:
        r = min(find(i) for i in t)
        for i in t:
            parent[find(i)] = r
    for t, key in zip(tris, d["triKey"]):
        h = (find(t[0]) * 0x9E3779B1) & 0xFFFFFFFF
        h ^= h >> 15
        h = (h * 0x85EBCA77) & 0xFFFFFFFF
        h ^= h >> 13
        ok(key == h >> 16, f"{name}: component key of triangle {t}")
    return with_tan


def test_obj():
    (WORK / "t.obj").write_text(OBJ_TEXT)
    d = driver("obj", "t.obj", "dump")
    pos, uv, nrm, tris = obj_reference(OBJ_TEXT)
    ok(d["verts"] == len(pos) and d["tris"] == len(tris), f"obj counts {d['verts']}/{d['tris']} != {len(pos)}/{len(tris)}")
    ok(rows(d["idx"], 3) == tris, "obj triangles (fan order, corner dedup)")
    ok(worst(rows(d["pos"], 3), pos) < 1e-6, "obj positions")
    ok(worst(rows(d["uv"], 2), uv) < 1e-6, "obj uvs (v flipped)")
    ok(worst(rows(d["nrm"], 3), nrm) < 1e-5, "obj normals (given, zero-length, generated per position)")
    ok(check_frames("obj", d) > 0, "obj derives tangents where it has UVs")
    import ask
    averts, atris = ask.load_obj(OBJ_TEXT.split("\n"))
    ours = rows(d["pos"], 3)
    ok(soup(ours, tris) == soup(averts, atris), "obj triangle soup equals tools/ask.py load_obj")
    lo, hi = [min(p[k] for p in pos) for k in range(3)], [max(p[k] for p in pos) for k in range(3)]
    ok(dist(d["lo"], lo) < 1e-6 and dist(d["hi"], hi) < 1e-6, "obj bounds")
    # CRLF line ends and no trailing newline
    (WORK / "crlf.obj").write_bytes(OBJ_TEXT.replace("\n", "\r\n").encode().rstrip())
    e = driver("obj", "crlf.obj", "dump")
    ok(e["idx"] == d["idx"] and e["pos"] == d["pos"], "obj with CRLF line ends")


def compare_static(name, part_cases=()):
    import ask
    ref = Ref(WORK / name)
    want = ref.flatten()
    d = driver("glb", name, "-", "dump")
    ok(d["verts"] == len(want["pos"]) and d["tris"] == len(want["tris"]),
       f"{name}: counts {d['verts']}/{d['tris']} != {len(want['pos'])}/{len(want['tris'])}")
    scale = max(1.0, max(abs(c) for p in want["pos"] for c in p))
    e = worst(rows(d["pos"], 3), want["pos"])
    ok(e < 2e-6 * scale, f"{name}: positions differ by {e}")
    ok([canon(t) for t in rows(d["idx"], 3)] == [canon(t) for t in want["tris"]], f"{name}: triangles and winding")
    ok(d["triMaterial"] == want["mats"], f"{name}: per-triangle materials")
    e = worst(rows(d["nrm"], 3), want["nrm"])
    ok(e < 2e-4, f"{name}: normals differ by {e}")
    e = worst(rows(d["uv"], 2), want["uv"])
    ok(e < 1e-6, f"{name}: uvs differ by {e}")
    lo = [min(p[k] for p in want["pos"]) for k in range(3)]
    hi = [max(p[k] for p in want["pos"]) for k in range(3)]
    ok(dist(d["lo"], lo) < 2e-6 * scale and dist(d["hi"], hi) < 2e-6 * scale, f"{name}: bounds")
    check_frames(name, d)
    # a tangent the file provides survives, transformed and re-orthogonalized
    got_tan, got_nrm = rows(d["tan"], 4), rows(d["nrm"], 3)
    for t, n, g in zip(want["tan"], got_nrm, got_tan):
        if t is not None:
            o = unit(sub(t[:3], tuple(c * dot(t[:3], n) for c in n)))
            ok(dist(o, g[:3]) < 1e-4 and g[3] == t[3], f"{name}: provided tangent {g} != {o} {t[3]}")
    # tools/ask.py reads triangle lists only: compare when that is the whole file
    modes = {p.get("mode", 4) for m in ref.doc["meshes"] for p in m["primitives"]}
    if modes == {4} and "scenes" in ref.doc and all("sparse" not in a for a in ref.doc["accessors"]):
        averts, atris = ask.load_glb(WORK / name)
        ok(len(atris) == d["tris"] and len(averts) == d["verts"], f"{name}: counts equal tools/ask.py load_glb")
        if d["tris"] < 20000:
            ok(soup(rows(d["pos"], 3), rows(d["idx"], 3)) == soup(averts, atris), f"{name}: triangle soup equals tools/ask.py")
        else:
            e = worst(rows(d["pos"], 3), averts)
            ok(e < 2e-6 * scale, f"{name}: positions equal tools/ask.py ({e})")
    # #part
    names = [m.get("name") for m in ref.doc.get("materials", [])]
    for part in part_cases:
        keep = [ask.part_matches(names[m] if m < len(names) else None, part) for m in want["mats"]]
        mine = [mine_part(names[m] if m < len(names) else None, part) for m in want["mats"]]
        ok(keep == mine, f"{name}#{part}: the two Python selectors agree")
        p = driver("glb", name, part, "dump")
        kept = [t for t, k in zip(want["tris"], keep) if k]
        if kept:
            ok(p["tris"] == len(kept) and p["emptyPart"] == 0, f"{name}#{part}: {p['tris']} triangles, expected {len(kept)}")
            ok([canon(t) for t in rows(p["idx"], 3)] == [canon(t) for t in kept], f"{name}#{part}: which triangles")
            ok(p["triMaterial"] == [m for m, k in zip(want["mats"], keep) if k], f"{name}#{part}: materials")
        else:
            ok(p["tris"] == 1 and p["emptyPart"] == 1 and p["idx"] == [0, 0, 0], f"{name}#{part}: empty part placeholder")
        ok(p["verts"] == d["verts"] and p["pos"] == d["pos"], f"{name}#{part}: vertex streams are unchanged")
        for nm in set(names) | {None}:
            r = driver("part", "-" if nm is None else nm, part)
            ok(bool(r["keep"]) == ask.part_matches(nm, part), f"glbPartMatches({nm!r}, {part!r})")
    return d, ref


def mine_part(name, part):
    """runtime/hwrt_mesh.h mesh_select_part, written from its description."""
    invert = part[:1] == "!"
    rest = part[1:] if invert else part
    suffix = rest[:1] == "*"
    needle = (rest[1:] if suffix else rest).lower()
    assert needle
    hit = False
    if isinstance(name, str):
        hit = name.lower().endswith(needle) if suffix else needle in name.lower()
    return hit != invert


def check_gltf_stats(name):
    p = subprocess.run([sys.executable, str(ROOT / "tools/check_gltf.py"), str(WORK / name), "--json"],
                       capture_output=True, timeout=300)
    try:
        return json.loads(p.stdout)
    except ValueError:
        return None     # the checker itself raised (it does on an animation path it does not know)


def test_static():
    make_twig()
    make_zoo()
    make_noscene()
    d, _ = compare_static("twig.glb", ["leaf", "!leaf", "*-leaf", "flower", "TWIG", "!*bark", "*twig"])
    ok(d["tris"] == 3 and d["verts"] == 10, "twig: 3 triangles")
    for part, tris in (("leaf", 1), ("!leaf", 2), ("*-leaf", 1), ("flower", 1)):
        ok(driver("glb", "twig.glb", part)["tris"] == tris, f"twig#{part}: {tris} (tools/test_foliage.py)")
    d, ref = compare_static("zoo.glb", ["bark", "!bark", "*bark", "!*bark", "LEAF", "*-a", "!leaf-b", "nothing", "!nothing"])
    ok(d["prims"] == 6, "zoo: points are skipped, the node outside the scene is not loaded")
    compare_static("noscene.glb")
    d, _ = compare_static("nonodes.glb")
    ok(d["prims"] == 3, "a file without nodes loads every mesh")
    for part in ("", ):
        ok(driver("glb", "zoo.glb", "-")["tris"] == d0_tris("zoo.glb"), "empty part keeps everything")
    for bad in ("!", "*", "!*"):
        rc, _, err = run("glb", "twig.glb", bad, expect=1)
        ok("empty mesh part" in err, f"part {bad!r} is an error")
    # the accessor and node API the `ask` oracle uses
    doc = ref.doc
    for i, a in enumerate(doc["accessors"]):
        want = ref.read(i)
        if a["type"] == "SCALAR" and a["componentType"] in (UBYTE, USHORT, UINT):
            ok(driver("accessor", "zoo.glb", i, 0)["values"] == want, f"zoo accessor {i} as integers")
        got = driver("accessor", "zoo.glb", i, WIDTH[a["type"]])["values"]
        flat = [x for row in want for x in (row if isinstance(row, tuple) else (row,))]
        ok(len(got) == len(flat) and max(abs(x - y) for x, y in zip(got, flat)) < 1e-6, f"zoo accessor {i} as floats")
    run("accessor", "zoo.glb", len(doc["accessors"]), 3, expect=1)
    run("accessor", "zoo.glb", 0, 2, expect=1)
    nd = json.loads(run("nodes", "zoo.glb")[1])["nodes"]
    for i, n in enumerate(doc["nodes"]):
        unit_m = ref.local(i)
        got = from_cols(doubles(nd[i]["unit"]))
        ok(max(abs(got[r][c] - unit_m[r][c]) for r in range(4) for c in range(4)) < 1e-12, f"glbNodeMatrix {i} (normalized)")
        import ask
        if "matrix" in n:
            raw = from_cols(n["matrix"])
        else:
            r3 = ask.quat_mat(n.get("rotation", (0, 0, 0, 1)))
            s, t = n.get("scale", (1, 1, 1)), n.get("translation", (0, 0, 0))
            raw = [[r3[c][r] * s[c] for c in range(3)] + [t[r]] for r in range(3)] + [[0, 0, 0, 1]]
        got = from_cols(doubles(nd[i]["raw"]))
        ok(max(abs(got[r][c] - raw[r][c]) for r in range(4) for c in range(4)) < 1e-12, f"glbNodeMatrix {i} (as tools/ask.py)")


def d0_tris(name):
    return len(Ref(WORK / name).flatten()["tris"])


def compare_rig(name, cases, curves=None, pos_tol=TOLERANCE, strict_checker=True):
    ref = Ref(WORK / name)
    r = driver("rig", name)
    doc = ref.doc
    stats = check_gltf_stats(name)
    mesh_nodes = []
    for n, _, _ in ref.mesh_nodes():
        if n not in mesh_nodes:
            mesh_nodes.append(n)
    if stats is None and strict_checker:
        raise AssertionError(f"{name}: tools/check_gltf.py failed")
    if stats is None:
        skipped.append(f"tools/check_gltf.py on {name} (the checker raises on its deliberately unknown animation path)")
        anims = doc.get("animations", [])
        ok(r["verts"] == len(ref.flatten(True)["pos"]) and len(r["clips"]) == len(anims), f"{name}: counts")
        ok(r["palette"] == sum(len(s["joints"]) for s in doc["skins"]) + len(mesh_nodes), f"{name}: palette size")
        for i, dur in enumerate(r["durations"]):
            ok(abs(dur - ref.duration(i)) < 1e-6, f"{name}: clip duration")
    else:
        ok(stats["ok"], f"{name}: tools/check_gltf.py accepts it: {stats['errors'][:3]}")
        st = stats["stats"]
        ok(r["verts"] == st["vertices"] and r["tris"] == st["triangles"], f"{name}: counts equal tools/check_gltf.py")
        ok(r["palette"] == st["joints"] + len(mesh_nodes), f"{name}: palette = {st['joints']} joints + one slot a mesh node")
        ok([a["name"] for a in st["animations"]] == r["clips"], f"{name}: clip names")
        for dur, a in zip(r["durations"], st["animations"]):
            ok(abs(dur - a["duration"]) < 1e-6, f"{name}: clip duration {dur} != {a['duration']}")
        ok(len(r["clipFirst"]) == len(r["clips"]) + 1 and
           [b - a for a, b in zip(r["clipFirst"], r["clipFirst"][1:])] == [a["channels"] for a in st["animations"]],
           f"{name}: channels a clip")
    want_targets = [t for n in mesh_nodes if ref.targets_of(n) for t in ref.target_names(n)]
    ok(r["targets"] == want_targets, f"{name}: morph target names {r['targets']} != {want_targets}")
    names = [n.get("name", f"node{i}") for i, n in enumerate(doc["nodes"])]
    ok(r["nodeNames"] == names, f"{name}: node names")
    # influences: normalized, in range, and the file's own (slot by slot)
    joints, weights = rows(r["joints"], 4), rows(r["weights"], 4)
    ok(all(abs(sum(w) - 1) < 1e-5 for w in weights), f"{name}: weights sum to 1")
    ok(all(0 <= j < r["palette"] for row in joints for j in row), f"{name}: joint indices inside the palette")
    v = 0
    for n, mesh, prim in ref.mesh_nodes():
        attr = prim["attributes"]
        count = doc["accessors"][attr["POSITION"]]["count"]
        if "skin" in doc["nodes"][n] and "JOINTS_0" in attr and "WEIGHTS_0" in attr:
            skin_joints = doc["skins"][doc["nodes"][n]["skin"]]["joints"]
            fj, fw = ref.read(attr["JOINTS_0"]), ref.read(attr["WEIGHTS_0"])
            step = max(1, count // 2000)
            for i in range(0, count, step):
                total = sum(w for w in fw[i] if w > 0)
                if total > 0:
                    for c in range(4):
                        if fw[i][c] > 0:
                            ok(r["paletteNode"][joints[v + i][c]] == skin_joints[int(fj[i][c])]
                               and abs(weights[v + i][c] - fw[i][c] / total) < 1e-5, f"{name}: influence {c} of vertex {v + i}")
                        else:
                            ok(weights[v + i][c] == 0.0, f"{name}: unused influence {c} of vertex {v + i}")
                else:
                    ok(r["paletteNode"][joints[v + i][0]] == n and weights[v + i] == (1.0, 0.0, 0.0, 0.0),
                       f"{name}: vertex {v + i} without influences is rigid")
        else:
            ok(all(r["paletteNode"][joints[v + i][0]] == n and weights[v + i] == (1.0, 0.0, 0.0, 0.0) for i in range(count)),
               f"{name}: unskinned node {n} is rigid")
        v += count
    rest = ref.globals()
    ax = [[1, 0, 0, 0], [0, 0, -1, 0], [0, 1, 0, 0], [0, 0, 0, 1]]
    bind = {}
    for n in mesh_nodes:
        node = doc["nodes"][n]
        if "skin" in node:
            skin = doc["skins"][node["skin"]]
            ibm = [from_cols(m) for m in ref.read(skin["inverseBindMatrices"])] if "inverseBindMatrices" in skin else None
            for k, j in enumerate(skin["joints"]):
                bind.setdefault(("skin", node["skin"], k), (j, ibm[k] if ibm else ident()))
    worst_all = 0.0
    for clip_name, t, start, speed, loop in cases:
        args = ["pose", name, clip_name, t, start, speed, 1 if loop else 0]
        use_curves = curves is not None and clip_name != "-rest"
        if use_curves:
            args.append("curves.json")
        d = driver(*args)
        clip = d["clip"] if doc.get("animations") else None
        ct = ref.clip_time(clip, t, start, speed, loop) if clip is not None else t * speed + start
        ok(abs(d["clipTime"] - ct) < 2e-5, f"{name} {clip_name} t={t}: clip time {d['clipTime']} != {ct}")
        pos, nrm, g, w = ref.deform(clip, ct, curves if use_curves else None, t)
        e = worst(rows(d["pos"], 3), pos)
        worst_all = max(worst_all, e)
        ok(e < pos_tol, f"{name} {clip_name} t={t} start={start} speed={speed} loop={loop}: deformed vertices differ by {e:.3e} m")
        en = max((dist(a, b) for a, b in zip(rows(d["nrm"], 3), nrm) if b is not None), default=0.0)
        ok(en < 2e-3, f"{name} {clip_name} t={t}: deformed normals differ by {en:.3e}")
        want_w = [x for n in mesh_nodes if n in w for x in w[n]]
        ok(len(d["weights"]) == len(want_w) and all(abs(a - b) < 1e-5 for a, b in zip(d["weights"], want_w)),
           f"{name} {clip_name} t={t}: morph weights {d['weights']} != {want_w}")
        # the palette: axes * global(node) * bind, column-major
        pal = [from_cols(m) for m in rows(d["palette"], 16)]
        ok(len(pal) == r["palette"], f"{name}: palette size")
        skin_slots = sorted(bind.items())
        slot = 0
        seen_nodes = set()
        for p, node in enumerate(r["paletteNode"]):
            candidates = [mm(ax, mm(g[node], b)) for (_, (j, b)) in skin_slots if j == node]
            candidates.append(mm(ax, mm(g[node], inverse(rest[node]))))
            best = min(max(abs(pal[p][rr][c] - m[rr][c]) for rr in range(4) for c in range(4)) for m in candidates)
            ok(best < 2e-4, f"{name} {clip_name} t={t}: palette entry {p} (node {node}) is off by {best:.3e}")
        for tt, nn in zip(rows(d["tan"], 4), rows(d["nrm"], 3)):
            if tt[3] != 0.0:
                ok(abs(dot(tt[:3], nn)) < 2e-3 and abs(dot(tt[:3], tt[:3]) - 1) < 1e-3, f"{name}: deformed tangent frame")
    return worst_all, r, ref


def blender_compare(name, clip, times):
    if not Path(BLENDER).exists() or "--no-blender" in sys.argv:
        skipped.append(f"Blender oracle for {name}")
        return None
    worst_e = 0.0
    key = lambda p: tuple(round(c * 1e5) for c in p)
    for t in times:
        d = driver("pose", name, clip, t, 0, 1, 1)
        index = {}
        for i, p in enumerate(rows(d["restPos"], 3)):
            index.setdefault(key(p), i)
        out = WORK / "oracle.json"
        subprocess.run([BLENDER, "-b", "--factory-startup", "--python", str(ROOT / "tools/blender_oracle.py"), "--",
                        str(WORK / name), clip, str(t), str(out)], check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL, timeout=600)
        oracle = json.loads(out.read_text())
        ours = rows(d["pos"], 3)
        errs, unmatched = [], 0
        for p, q in zip(oracle["rest"], oracle["verts"]):
            j = index.get(key(p))
            if j is None:
                unmatched += 1
            else:
                errs.append(dist(ours[j], q))
        ok(len(errs) > 0.9 * len(oracle["rest"]), f"{name}: {len(errs)} of {len(oracle['rest'])} Blender vertices matched")
        errs.sort()
        worst_e = max(worst_e, errs[-1])
        v = oracle["validator"]
        print(f"  blender {name} {clip} t={t:g}: {len(errs)} verts matched ({unmatched} unmatched), error max {errs[-1]:.2e} m, "
              f"p99 {errs[int(0.99 * (len(errs) - 1))]:.2e} | import: {v['armatures']} armature, {v['bones']} bones, "
              f"{len(v['shape_keys'])} shape keys")
        ok(errs[-1] <= TOLERANCE, f"{name} {clip} t={t}: {errs[-1]:.3e} m from Blender")
    return worst_e


def test_rigs():
    subprocess.run([sys.executable, str(ROOT / "tools/gen_test_rig.py"), str(WORK / "test_rig.glb")], check=True,
                   stdout=subprocess.DEVNULL)
    compare_static("test_rig.glb")
    e, r, _ = compare_rig("test_rig.glb", [("bend", 0.0, 0, 1, True), ("bend", 0.37, 0, 1, True), ("bend", 0.8, 0, 1, True),
                                           ("0", 1.25, 0, 1, True), ("-", 0.5, 0.25, 2, False), ("bend", -0.3, 0, 1, True),
                                           ("bend", 7.0, 0, 1, False)])
    ok(r["clips"] == ["bend"] and r["targets"] == ["bulge"] and r["palette"] == 3, "test_rig summary")
    print(f"  test_rig.glb vs Python skinning: worst {e:.2e} m")
    rc, _, err = run("pose", "test_rig.glb", "walk", 0, 0, 1, 1, expect=1)
    ok("no animation named walk (have: bend)" in err, "an unknown clip lists the names")
    run("pose", "test_rig.glb", "1", 0, 0, 1, 1, expect=1)

    curves = make_rig2()
    compare_static("rig2.glb")
    wave = [("wave", t, 0, 1, True) for t in (0.0, 0.3, 0.999, 1.0, 1.3, 1.7, 2.6, -0.4)]
    extra = [("wave", 0.6, 0.25, 2, True), ("wave", 5.0, 0, 1, False), ("wave", -1.0, 0, 1, False), ("0", 0.45, 0, 1, True),
             ("1", 0.2, 0, 1, True), ("1", 0.9, 0, 1, False), ("-", 1.1, 0, 0.5, True)]
    e, r, ref = compare_rig("rig2.glb", wave + extra, strict_checker=False)
    ok(r["clips"] == ["wave", "?"] and r["targets"] == ["smile", "target1", "open"], f"rig2 summary {r['clips']} {r['targets']}")
    ok(abs(r["defaultWeights"][0] - 0.25) < 1e-7 and r["defaultWeights"][2] == 0.5, "node.weights override mesh.weights")
    print(f"  rig2.glb vs Python skinning: worst {e:.2e} m over {len(wave + extra)} poses")
    e, _, _ = compare_rig("rig2.glb", [("wave", t, 0, 1, True) for t in (0.0, 0.73, 1.55, 2.3)], curves=curves, strict_checker=False)
    d = driver("pose", "rig2.glb", "wave", 0.73, 0, 1, 1, "curves.json")
    ok(json.loads(run("pose", "rig2.glb", "wave", 0.73, 0, 1, 1, "curves.json")[1])["curves"] == 4, "lipsync: 1 morph + 3 bone curves bind")
    print(f"  rig2.glb with lipsync curves vs Python: worst {e:.2e} m")
    # the rest pose of a rig is the static mesh with skinned nodes in bind space
    rest = driver("pose", "rig2.glb", "1", 0, 0, 0, 0)
    want = ref.flatten(bind_space=True)
    ok(worst(rows(rest["restPos"], 3), want["pos"]) < 1e-5, "rig.mesh is the bind-space flattening")

    blender_compare("test_rig.glb", "bend", [0.0, 0.37, 0.8])


def test_character():
    path = os.environ.get("CFX_CHARACTER_GLB")
    if "--no-character" in sys.argv or not (path or BLENDER_PY):
        skipped.append("tools/gen_rigged_character.py (needs numpy: Blender's Python)")
        return None
    if path:
        shutil.copy(path, WORK / "character.glb")
    else:
        subprocess.run([str(BLENDER_PY), str(ROOT / "tools/gen_rigged_character.py"), str(WORK / "character.glb")], check=True,
                       stdout=subprocess.DEVNULL, stdin=subprocess.DEVNULL, timeout=900)
    compare_static("character.glb", ["skin", "!skin", "*eye"])
    e, r, _ = compare_rig("character.glb", [("idle_talk", 1.3, 0, 1, True), ("idle_talk", 20.5, 0, 1, True)])
    print(f"  character.glb ({r['verts']} verts, {r['palette']} palette entries, {len(r['targets'])} targets) vs Python skinning: "
          f"worst {e:.2e} m")
    blender_compare("character.glb", "idle_talk", [2.5])
    return "character.glb"


# ------------------------------------------------------------------ malformed input

def must_fail(name, data, *cmd):
    (WORK / name).write_bytes(data)
    cmds = [cmd] if cmd else [("glb", name), ("rig", name)]
    for c in cmds:
        p = subprocess.run([str(DRIVER), *map(str, c)], cwd=WORK, stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        ok(p.returncode == 1 and p.stderr.startswith(b"obj_glb_test: ") and not p.stdout,
           f"{name} ({' '.join(map(str, c))}): exit {p.returncode}, stderr {p.stderr.decode()[:200]!r}")


def test_bad():
    good = (WORK / "twig.glb").read_bytes()
    doc, blob = split_glb(good)

    def variant(change, bin_=None):
        d = json.loads(json.dumps(doc))
        change(d)
        return glb_bytes(d, blob if bin_ is None else bin_)

    def setp(path, value):
        def f(d):
            cur = d
            for k in path[:-1]:
                cur = cur[k]
            if value is None:
                del cur[path[-1]]
            else:
                cur[path[-1]] = value
        return f

    must_fail("b_empty.glb", b"")
    must_fail("b_short.glb", good[:10])
    for cut in (12, 19, 20, 24, 200, len(good) - 30, len(good) - 1):
        must_fail(f"b_cut{cut}.glb", good[:cut])
        must_fail(f"b_cutfix{cut}.glb", good[:8] + struct.pack("<I", cut) + good[12:cut])
    must_fail("b_magic.glb", b"glTG" + good[4:])
    must_fail("b_version.glb", good[:4] + struct.pack("<I", 1) + good[8:])
    must_fail("b_length.glb", good[:8] + struct.pack("<I", len(good) + 4) + good[12:])
    must_fail("b_jsonlen.glb", good[:12] + struct.pack("<I", 0xFFFFFFF0) + good[16:])
    must_fail("b_jsonodd.glb", good[:12] + struct.pack("<I", struct.unpack_from("<I", good, 12)[0] + 2) + good[16:])
    must_fail("b_notjson.glb", good[:16] + b"BIN\0" + good[20:])
    must_fail("b_badjson.glb", good[:20] + b"{{{{" + good[24:])
    jl = struct.unpack_from("<I", good, 12)[0]
    must_fail("b_binlen.glb", good[:20 + jl] + struct.pack("<I", 0x7FFFFFF0) + good[24 + jl:])
    must_fail("b_twojson.glb", good + struct.pack("<II", 4, 0x4E4F534A) + b"{}  ")
    must_fail("b_asset.glb", variant(setp(["asset", "version"], "1.0")))
    must_fail("b_root.glb", glb_bytes([1, 2, 3], blob))
    must_fail("b_buflen.glb", variant(setp(["buffers", 0, "byteLength"], len(blob) + 64)))
    must_fail("b_bufuri.glb", variant(setp(["buffers", 0, "uri"], "x.bin")))
    must_fail("b_nobin.glb", glb_bytes(doc))
    must_fail("b_count.glb", variant(setp(["accessors", 0, "count"], 4000000000)))
    must_fail("b_count2.glb", variant(setp(["accessors", 0, "count"], 6)))
    must_fail("b_count0.glb", variant(setp(["accessors", 0, "count"], 0)))
    must_fail("b_countneg.glb", variant(setp(["accessors", 0, "count"], -5)))
    must_fail("b_countfrac.glb", variant(setp(["accessors", 0, "count"], 4.5)))
    must_fail("b_accoff.glb", variant(setp(["accessors", 1, "byteOffset"], 4096)))
    must_fail("b_accoff2.glb", variant(setp(["accessors", 0, "byteOffset"], 4)))
    must_fail("b_acctype.glb", variant(setp(["accessors", 0, "type"], "VEC2")))
    must_fail("b_acccomp.glb", variant(setp(["accessors", 0, "componentType"], 5130)))
    must_fail("b_accview.glb", variant(setp(["accessors", 0, "bufferView"], 17)))
    must_fail("b_viewlen.glb", variant(setp(["bufferViews", 0, "byteLength"], 1 << 30)))
    must_fail("b_viewoff.glb", variant(setp(["bufferViews", 1, "byteOffset"], 0xFFFFFFF0)))
    must_fail("b_viewbuf.glb", variant(setp(["bufferViews", 0, "buffer"], 1)))
    must_fail("b_stride.glb", variant(setp(["bufferViews", 0, "byteStride"], 2)))
    must_fail("b_stride2.glb", variant(setp(["bufferViews", 0, "byteStride"], 16)))
    must_fail("b_index.glb", variant(lambda d: None, blob[:60] + struct.pack("<H", 9) + blob[62:]))
    must_fail("b_mesh.glb", variant(setp(["nodes", 0, "mesh"], 3)))
    must_fail("b_material.glb", variant(setp(["meshes", 0, "primitives", 0, "material"], 2)))
    must_fail("b_mode.glb", variant(setp(["meshes", 0, "primitives", 0, "mode"], 9)))
    must_fail("b_nopos.glb", variant(setp(["meshes", 0, "primitives", 0, "attributes"], {})))
    must_fail("b_noprims.glb", variant(setp(["meshes", 0, "primitives"], [])))
    must_fail("b_tris.glb", variant(setp(["accessors", 1, "count"], 5)))
    must_fail("b_draco.glb", variant(setp(["meshes", 0, "primitives", 0, "extensions"], {"KHR_draco_mesh_compression": {}})))
    must_fail("b_normals.glb", variant(lambda d: (d["accessors"].append(dict(d["accessors"][0], count=4)),
                                                  d["meshes"][0]["primitives"][0]["attributes"].update(NORMAL=3))))
    must_fail("b_scene.glb", variant(setp(["scene"], 4)))
    must_fail("b_root2.glb", variant(setp(["scenes", 0, "nodes"], [0, 0])))
    must_fail("b_root3.glb", variant(setp(["scenes", 0, "nodes"], [7])))
    must_fail("b_quat.glb", variant(setp(["nodes", 0, "rotation"], [0, 0, 0, 0])))
    must_fail("b_matrix.glb", variant(setp(["nodes", 0, "matrix"], [1.0] * 15)))
    must_fail("b_trans.glb", variant(setp(["nodes", 0, "translation"], [1, "x", 3])))
    must_fail("b_inf.glb", variant(setp(["nodes", 0, "scale"], [1e39, 1, 1])))
    # node cycles and broken hierarchies must fail, never hang
    cyc = lambda nodes, scene=True: variant(lambda d: (d.update(nodes=nodes), None if scene else d.pop("scenes"), None if scene else d.pop("scene")))
    must_fail("b_self.glb", cyc([{"mesh": 0, "children": [0]}]))
    must_fail("b_cycle.glb", cyc([{"mesh": 0, "children": [1]}, {"children": [2]}, {"children": [0]}]))
    must_fail("b_cycle2.glb", cyc([{"mesh": 0, "children": [1]}, {"children": [0]}], scene=False))
    must_fail("b_cycle3.glb", cyc([{"mesh": 0}, {"children": [2]}, {"children": [1]}], scene=False))
    must_fail("b_shared.glb", cyc([{"mesh": 0, "children": [1, 2]}, {"children": [3]}, {"children": [3]}, {}]))
    must_fail("b_child.glb", cyc([{"mesh": 0, "children": [5]}]))
    must_fail("b_children.glb", cyc([{"mesh": 0, "children": 3}]))
    deep = [{"children": [i + 1]} for i in range(20000)] + [{"mesh": 0}]
    (WORK / "deep.glb").write_bytes(cyc(deep))
    ok(driver("glb", "deep.glb")["tris"] == 3 and driver("rig", "deep.glb")["nodes"] == 20001, "a 20000-deep node chain loads")

    # sparse accessors
    zdoc, zblob = split_glb((WORK / "zoo.glb").read_bytes())
    sp = next(i for i, a in enumerate(zdoc["accessors"]) if "sparse" in a)

    def zvariant(change):
        d = json.loads(json.dumps(zdoc))
        change(d)
        return glb_bytes(d, zblob)

    must_fail("b_sparse1.glb", zvariant(setp(["accessors", sp, "sparse", "count"], 10)), "glb", "b_sparse1.glb")
    must_fail("b_sparse2.glb", zvariant(setp(["accessors", sp, "count"], 5)), "glb", "b_sparse2.glb")
    must_fail("b_sparse3.glb", zvariant(setp(["accessors", sp, "sparse", "indices", "componentType"], FLOAT)), "glb", "b_sparse3.glb")
    must_fail("b_sparse4.glb", zvariant(setp(["accessors", sp, "sparse", "values", "bufferView"], 999)), "glb", "b_sparse4.glb")
    zeros = next(i for i, a in enumerate(zdoc["accessors"]) if "sparse" in a and "bufferView" not in a)
    for huge in (4294967295, 1 << 23, 5000000):
        must_fail("b_zeros.glb", zvariant(setp(["accessors", zeros, "count"], huge)), "glb", "b_zeros.glb")
        must_fail("b_zeros.glb", zvariant(setp(["accessors", zeros, "count"], huge)), "accessor", "b_zeros.glb", zeros, 3)
    # a legal file can still ask for more than a loader should give: 4M vertices that cost the
    # file nothing, instanced three times
    many = zvariant(lambda d: (d["accessors"][zeros].update(count=4194303), d["nodes"].extend({"mesh": 2} for _ in range(3)),
                               d["scenes"][0].update(nodes=[0, 5, 6, 7])))
    must_fail("b_many.glb", many)
    must_fail("b_sparse5.glb", zvariant(setp(["accessors", sp, "sparse", "indices", "byteOffset"], 4)), "glb", "b_sparse5.glb")

    # rigs
    rdoc, rblob = split_glb((WORK / "rig2.glb").read_bytes())

    def rvariant(change, bin_=None):
        d = json.loads(json.dumps(rdoc))
        change(d)
        return glb_bytes(d, rblob if bin_ is None else bin_)

    body = rdoc["meshes"][0]["primitives"][0]
    jv = rdoc["bufferViews"][rdoc["accessors"][body["attributes"]["JOINTS_0"]]["bufferView"]]["byteOffset"]
    bad_joint = bytearray(rblob)
    struct.pack_into("<H", bad_joint, jv + 2, 3)  # vertex 0's weighted influence on joint 3 of a 3-joint skin
    rig_only = lambda name, data: must_fail(name, data, "rig", name)
    rig_only("r_joint.glb", rvariant(lambda d: None, bytes(bad_joint)))
    rig_only("r_ibm.glb", rvariant(setp(["accessors", rdoc["skins"][0]["inverseBindMatrices"], "count"], 2)))
    rig_only("r_ibmtype.glb", rvariant(setp(["accessors", rdoc["skins"][0]["inverseBindMatrices"], "type"], "VEC4")))
    rig_only("r_skinjoint.glb", rvariant(setp(["skins", 0, "joints"], [0, 1, 99])))
    rig_only("r_nojoints.glb", rvariant(setp(["skins", 0, "joints"], [])))
    rig_only("r_skin.glb", rvariant(setp(["nodes", 3, "skin"], 4)))
    rig_only("r_jcount.glb", rvariant(setp(["accessors", body["attributes"]["JOINTS_0"], "count"], 10)))
    rig_only("r_morph.glb", rvariant(setp(["accessors", body["targets"][0]["POSITION"], "count"], 10)))
    rig_only("r_sampler.glb", rvariant(setp(["animations", 0, "channels", 0, "sampler"], 40)))
    rig_only("r_chnode.glb", rvariant(setp(["animations", 0, "channels", 0, "target", "node"], 40)))
    for what, acc in (("joints", body["attributes"]["JOINTS_0"]), ("weights", body["attributes"]["WEIGHTS_0"]),
                      ("ibm", rdoc["skins"][0]["inverseBindMatrices"]), ("times", rdoc["animations"][0]["samplers"][0]["input"]),
                      ("values", rdoc["animations"][0]["samplers"][0]["output"]), ("morph", body["targets"][0]["POSITION"]),
                      ("sparsemorph", body["targets"][1]["POSITION"]), ("position", body["attributes"]["POSITION"])):
        for huge in (4294967295, 100000000):
            rig_only(f"r_huge_{what}.glb", rvariant(setp(["accessors", acc, "count"], huge)))
    out0 = rdoc["animations"][0]["samplers"][0]["output"]
    rig_only("r_keys.glb", rvariant(setp(["accessors", out0, "count"], 2)))
    rig_only("r_outtype.glb", rvariant(setp(["accessors", out0, "type"], "VEC3")))
    rig_only("r_cubic.glb", rvariant(setp(["animations", 0, "samplers", 0, "interpolation"], "CUBICSPLINE")))
    tin = rdoc["accessors"][rdoc["animations"][0]["samplers"][0]["input"]]
    toff = rdoc["bufferViews"][tin["bufferView"]]["byteOffset"]
    back = bytearray(rblob)
    struct.pack_into("<f", back, toff + 4, -1.0)
    rig_only("r_times.glb", rvariant(lambda d: None, bytes(back)))
    rig_only("r_twoparents.glb", rvariant(setp(["nodes", 1, "children"], [2, 4])))
    rig_only("r_cycle.glb", rvariant(lambda d: (d["nodes"][2].update(children=[4, 5]), d["nodes"].__setitem__(5, {"children": [0]}))))
    (WORK / "bad_curves.json").write_text(json.dumps({"fps": 10, "frames": 21, "morph": {"smile": [0.0] * 5}}))
    must_fail("rig2.glb", (WORK / "rig2.glb").read_bytes(), "pose", "rig2.glb", "wave", 0, 0, 1, 1, "bad_curves.json")
    (WORK / "bad_curves.json").write_text("{\"fps\": 0}")
    must_fail("rig2.glb", (WORK / "rig2.glb").read_bytes(), "pose", "rig2.glb", "wave", 0, 0, 1, 1, "bad_curves.json")
    # a static load ignores what only the rig reads
    ok(driver("glb", "r_joint.glb")["tris"] == driver("glb", "rig2.glb")["tris"], "glbLoad ignores skin data")

    # OBJ
    for i, text in enumerate(["", "v 0 0 0\nv 1 0 0\nv 0 1 0\n", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2\n",
                              "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 4\n", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 0 1 2\n",
                              "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 -4\n", "v 0 0\nf 1 1 1\n", "v 0 0 nan\nf 1 1 1\n",
                              "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1/1 2/1 3/1\n", "v 0 0 0\nv 1 0 0\nv 0 1 0\nvn 0 x 1\nf 1 2 3\n",
                              "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1/ 2 3\n", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1//1 2 3\n",
                              "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 99999999999999999999 2 3\n", "v 1e999 0 0\nf 1 1 1\n",
                              "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1x 2 3\n"]):
        must_fail(f"b{i}.obj", text.encode(), "obj", f"b{i}.obj")
    must_fail("missing.obj", b"", "obj", "does-not-exist.obj")


def fuzz(seed=20261210, rounds=260):
    """Seeded mutations: every run must load or fail cleanly (exit 0 or 1), never trap or hang."""
    rng = random.Random(seed)
    counts = {0: 0, 1: 0}
    ints = [0, 1, 2, 3, 5, 7, 255, 256, 65535, 65536, 4294967295, 4294967296, -1, 1e30, 0.5, 1 << 62]
    for base, cmds in (("twig.glb", [("glb", "-"), ("glb", "leaf")]), ("zoo.glb", [("glb", "-"), ("rig",)]),
                       ("rig2.glb", [("rig",), ("pose", "wave", "0.7", "0", "1", "1"), ("pose", "1", "0.2", "0", "1", "0")]),
                       ("test_rig.glb", [("pose", "bend", "0.4", "0", "1", "1")])):
        good = (WORK / base).read_bytes()
        doc, blob = split_glb(good)
        jl = struct.unpack_from("<I", good, 12)[0]
        text = json.dumps(doc)
        import re
        numbers = [m.span() for m in re.finditer(r"(?<![\w.\"])-?\d+(?:\.\d+)?(?![\w.\"])", text)]
        for i in range(rounds):
            kind = rng.randrange(6)
            if kind == 0:      # one number of the JSON replaced
                a, b = rng.choice(numbers)
                v = rng.choice(ints)
                data = glb_bytes(json.loads("{}"), b"") if False else None
                mutated = text[:a] + (repr(v) if not isinstance(v, float) or v != 1e30 else "1e30") + text[b:]
                js = mutated.encode()
                js += b" " * (-len(js) % 4)
                body = struct.pack("<II", len(js), 0x4E4F534A) + js + struct.pack("<II", len(blob), 0x004E4942) + blob
                data = struct.pack("<III", 0x46546C67, 2, 12 + len(body)) + body
            elif kind == 1:    # a few random bytes of the JSON chunk
                m = bytearray(good)
                for _ in range(rng.randrange(1, 4)):
                    m[20 + rng.randrange(jl)] = rng.choice(b"0123456789[]{},:\"-e. a\\\x00\xff")
                data = bytes(m)
            elif kind == 2:    # random bytes of the BIN chunk (indices, joints, weights, times)
                m = bytearray(good)
                for _ in range(rng.randrange(1, 12)):
                    m[28 + jl + rng.randrange(len(good) - 28 - jl)] = rng.randrange(256)
                data = bytes(m)
            elif kind == 3:    # truncation, with and without a consistent length field
                cut = rng.randrange(len(good))
                data = good[:cut] if rng.random() < 0.5 or cut < 12 else good[:8] + struct.pack("<I", cut) + good[12:cut]
            elif kind == 4:    # header and chunk headers
                m = bytearray(good)
                at = rng.choice(list(range(20)) + list(range(20 + jl, 28 + jl)))
                m[at] = rng.randrange(256)
                data = bytes(m)
            else:              # two numbers and a deleted key
                d = json.loads(text)
                flat = []

                def walk(x):
                    if isinstance(x, dict):
                        flat.append(x)
                        for y in x.values():
                            walk(y)
                    elif isinstance(x, list):
                        for y in x:
                            walk(y)

                walk(d)
                victim = rng.choice([x for x in flat if x])
                k = rng.choice(sorted(victim))
                if rng.random() < 0.5:
                    del victim[k]
                else:
                    victim[k] = rng.choice([None, [], {}, "x", True, -3, [1, 2], 1e308, {"a": [{}]}])
                data = glb_bytes(d, blob)
            (WORK / "fuzz.glb").write_bytes(data)
            for c in cmds:
                p = subprocess.run([str(DRIVER), c[0], "fuzz.glb", *c[1:]], cwd=WORK, stdin=subprocess.DEVNULL,
                                   capture_output=True, timeout=30)
                if p.returncode not in (0, 1):
                    keep = Path(tempfile.gettempdir()) / f"obj_glb_fuzz_{base}_{i}.glb"
                    keep.write_bytes(data)
                    raise AssertionError(f"fuzz {base} round {i} kind {kind} ({' '.join(c)}): exit {p.returncode} "
                                         f"{p.stderr.decode()[:200]!r}; input kept at {keep}")
                counts[p.returncode] += 1
    # OBJ text
    for i in range(rounds):
        m = bytearray(OBJ_TEXT.encode())
        for _ in range(rng.randrange(1, 6)):
            m[rng.randrange(len(m))] = rng.choice(b"0123456789-/. \nvfnt+e#\x00\xff")
        (WORK / "fuzz.obj").write_bytes(bytes(m))
        p = subprocess.run([str(DRIVER), "obj", "fuzz.obj"], cwd=WORK, stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
        if p.returncode not in (0, 1):
            raise AssertionError(f"fuzz obj round {i}: exit {p.returncode} {p.stderr.decode()[:200]!r}: {bytes(m)!r}")
        counts[p.returncode] += 1
    global checks
    checks += counts[0] + counts[1]
    return counts


def bench(name):
    data = (WORK / name).stat().st_size
    d = json.loads(run("bench", name, 5, timeout=600)[1])
    t0 = time.perf_counter()
    run("glb", name)
    wall = (time.perf_counter() - t0) * 1000
    print(f"  timings on {name} ({data / 1e6:.1f} MB, {d['verts']} verts, {d['tris']} tris, {d['palette']} palette entries), "
          f"mean of 5 in-process runs:")
    print(f"    glbOpen (container + JSON)      {d['glbOpen_ms']:>9} ms")
    print(f"    glbLoad (static mesh, tangents) {d['glbLoad_ms']:>9} ms")
    print(f"    glbRigLoad (mesh + skin + clips){d['glbRigLoad_ms']:>9} ms")
    print(f"    rigPose (one frame)             {d['rigPose_ms']:>9} ms")
    print(f"    skinDeform (CPU reference)      {d['skinDeform_ms']:>9} ms")
    print(f"    whole process, `glb` stats      {wall:9.1f} ms")


def main():
    global WORK, DRIVER
    top = Path(tempfile.mkdtemp(prefix="cfx-obj-glb-"))
    try:
        build = subprocess.run([CLEVER, "build", str(ROOT / "tests/host/obj_glb"), "--target", "exe", "--release",
                                "--no-lock", "-o", str(top / "bin")], capture_output=True, stdin=subprocess.DEVNULL, timeout=900)
        if build.returncode:
            print(build.stdout.decode() + build.stderr.decode())
            print("FAIL: the driver does not build")
            return 1
        DRIVER = top / "bin" / "obj_glb_test"
        WORK = top / "work"
        WORK.mkdir()
        steps = [("obj", test_obj), ("static glb + #part + accessor API", test_static), ("rigs", test_rigs),
                 ("character", test_character), ("malformed input", test_bad), ("fuzz", fuzz)]
        largest = "rig2.glb"
        for name, fn in steps:
            before = checks
            t0 = time.perf_counter()
            res = fn()
            if name == "character" and res:
                largest = res
            note = f" (exit 0: {res[0]}, exit 1: {res[1]})" if name == "fuzz" else ""
            print(f"ok   {name}: {checks - before} checks{note} in {time.perf_counter() - t0:.1f} s")
        bench(largest)
        for s in dict.fromkeys(skipped):
            print(f"skip {s}")
        print(f"PASS: {checks} checks")
        return 0
    except AssertionError as e:
        print(f"FAIL: {e}")
        return 1
    finally:
        if "--keep" in sys.argv:
            print(f"kept {top}")
        else:
            shutil.rmtree(top, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
