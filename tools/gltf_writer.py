"""A small, dependency-free glTF 2.0 binary (.glb) writer for rigged, skinned, morphing assets.

Builds the JSON + one embedded BIN buffer with correctly aligned bufferViews and accessor
min/max, which the glTF 2.0 spec requires for POSITION and animation inputs.
"""

import json
import math
import struct

FLOAT, UBYTE, USHORT, UINT = 5126, 5121, 5123, 5125
ARRAY_BUFFER, ELEMENT_ARRAY_BUFFER = 34962, 34963
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}
FORMAT = {FLOAT: "f", UBYTE: "B", USHORT: "H", UINT: "I"}
SIZE = {FLOAT: 4, UBYTE: 1, USHORT: 2, UINT: 4}


class GltfBuilder:
    def __init__(self, generator="CleverFX gen_rigged_character"):
        self.doc = {"asset": {"version": "2.0", "generator": generator}, "scene": 0, "scenes": [{"nodes": []}],
                    "nodes": [], "meshes": [], "materials": [], "accessors": [], "bufferViews": [], "buffers": []}
        self.blob = bytearray()

    # ------------------------------------------------------------------ buffers

    def _view(self, data, target=None, stride=None):
        while len(self.blob) % 4:
            self.blob.append(0)
        view = {"buffer": 0, "byteOffset": len(self.blob), "byteLength": len(data)}
        if target:
            view["target"] = target
        if stride:
            view["byteStride"] = stride
        self.blob.extend(data)
        self.doc["bufferViews"].append(view)
        return len(self.doc["bufferViews"]) - 1

    def accessor(self, rows, kind, component=FLOAT, target=None, bounds=False, normalized=False):
        """rows: list of tuples (or scalars) -> accessor index."""
        width = WIDTH[kind]
        flat = []
        for r in rows:
            if width == 1 and not isinstance(r, (tuple, list)):
                flat.append(r)
            else:
                if len(r) != width:
                    raise ValueError(f"{kind} row has {len(r)} values")
                flat.extend(r)
        fmt = FORMAT[component]
        if component != FLOAT:
            flat = [int(v) for v in flat]
        data = struct.pack(f"<{len(flat)}{fmt}", *flat)
        stride = None
        if target == ARRAY_BUFFER and (SIZE[component] * width) % 4:
            # Vertex attributes must be 4-byte aligned per element: pad each element.
            elem = SIZE[component] * width
            padded = (elem + 3) // 4 * 4
            out = bytearray()
            for i in range(len(rows)):
                out.extend(data[i * elem:(i + 1) * elem])
                out.extend(b"\0" * (padded - elem))
            data, stride = bytes(out), padded
        view = self._view(data, target, stride)
        acc = {"bufferView": view, "componentType": component, "count": len(rows), "type": kind}
        if normalized:
            acc["normalized"] = True
        if bounds:
            cols = [[(r if width == 1 else r[c]) for r in rows] for c in range(width)]
            acc["min"] = [min(c) for c in cols]
            acc["max"] = [max(c) for c in cols]
        self.doc["accessors"].append(acc)
        return len(self.doc["accessors"]) - 1

    # ------------------------------------------------------------------ document

    def material(self, name, color, rough=0.6, metal=0.0, double=False):
        m = {"name": name, "pbrMetallicRoughness": {"baseColorFactor": [*color, 1.0],
                                                     "metallicFactor": metal, "roughnessFactor": rough}}
        if double:
            m["doubleSided"] = True
        self.doc["materials"].append(m)
        return len(self.doc["materials"]) - 1

    def node(self, name, **fields):
        self.doc["nodes"].append({"name": name, **fields})
        return len(self.doc["nodes"]) - 1

    def write(self, path):
        while len(self.blob) % 4:
            self.blob.append(0)
        self.doc["buffers"] = [{"byteLength": len(self.blob)}]
        doc = {k: v for k, v in self.doc.items() if v != []}
        js = json.dumps(doc, separators=(",", ":")).encode()
        js += b" " * (-len(js) % 4)
        body = struct.pack("<II", len(js), 0x4E4F534A) + js + struct.pack("<II", len(self.blob), 0x004E4942) + bytes(self.blob)
        with open(path, "wb") as f:
            f.write(struct.pack("<III", 0x46546C67, 2, 12 + len(body)) + body)
        return len(body) + 12


# ---------------------------------------------------------------------- math helpers

def quat_axis(axis, angle):
    s = math.sin(angle / 2)
    n = math.sqrt(sum(a * a for a in axis)) or 1.0
    return (axis[0] / n * s, axis[1] / n * s, axis[2] / n * s, math.cos(angle / 2))


def quat_mul(a, b):
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return (aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw,
            aw * bw - ax * bx - ay * by - az * bz)


def quat_euler(x=0.0, y=0.0, z=0.0):
    """Rotation about X, then Y, then Z (applied to the vector in that order)."""
    return quat_mul(quat_axis((0, 0, 1), z), quat_mul(quat_axis((0, 1, 0), y), quat_axis((1, 0, 0), x)))


def translation_inverse(t):
    """Column-major MAT4 of a pure translation's inverse (bind matrices for unrotated joints)."""
    return (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -t[0], -t[1], -t[2], 1)
