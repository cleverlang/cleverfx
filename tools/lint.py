"""Inspect CleverFX scene IR and animation streams without using the GPU."""

import argparse
from collections import defaultdict
from dataclasses import dataclass, field
import json
import math
from pathlib import Path
import re
import shlex
import subprocess
import sys

from mesh_assets import split_assets
from plugin_discover import plugin_records, record_summary
from scene_input import asset_directory, read_scene


SCENE_WORDS = 65568
RESERVED_WORDS = 2080  # 2048 blue-noise words + 32 buffer padding words
CLEARANCE = 0.05
WORLD_LIMIT = 10000.0
CONTACT = 0.001
ZERO = (0.0, 0.0, 0.0)
ONE = (1.0, 1.0, 1.0)
MATERIALS = {"lambert", "metal", "glass", "plastic", "emit", "brand", "clay", "water", "leaf", "hair"}
PRIMITIVES = {"box", "rbox", "sphere", "cyl", "torus", "rect", "arealight", "mesh"}
OVERLAY_KINDS = {"text", "badge", "bar", "panel"}
TAKE_KEYS = {"path", "geometry", "fallback", "fallbackgeometry", "prim", "prims", "start", "speed", "up"}
# Renderer-owned volume statements (runtime/volume.h): KEY -> value count; strings are paths or words.
VOLUME_KEYS = {
    "volume": {"path": "s", "fallback": "s", "up": "s", "density": 1, "albedo": 3, "g": 1, "ms": 1, "pos": 3,
               "start": 1, "speed": 1},
    "dustpuffs": {"path": "s", "density": 1, "albedo": 3, "g": 1, "ms": 1, "res": 1, "freq": 1},
    "dustpuff": {"pos": 3, "time": 1, "radius": 1, "density": 1, "rise": 1, "drift": 2, "growth": 1, "life": 1},
}
PROCEDURAL_GEOMETRY = {"domino_box", "box"}  # take bodies built by the renderer, not files
ASSET_ARGS = {"path", "tex", "norm", "albedomap", "normalmap", "roughmap"}
OPTIONS = {
    **dict.fromkeys("pos target focus zenith nadir col emit absorb sss_col transtint c lo hi half a b u v loc aim rad "
                    "scale sundir suncolor color patcol2 anisoaxis sheencol sssradius".split(), 3),
    **dict.fromkeys("lens fstop bokeh roll clipstart clipend diffuse glossy transmission total clamp direct reach smooth rr rough ior coat coatrough coatfacing "
                    "waveamp wavescale flowspeed sss bump bumpscale r rib major minor power mat axis "
                    "shutter path tex norm strength sunradius turbidity clouds exposure density heightfalloff "
                    "sunscatter pattern patscale wetness filmnm abbe filmior filmvar trans leafvar clear edge radial tilt vary cone blend "
                    "albedomap normalmap roughmap texscale triplanar aniso anisorot anisomode sheen sheenrough subsurface sssscale sssaniso".split(), 1),
    "shift": 2,
    **dict.fromkeys("light flip norefl noshadow caustics nocam oneside nosmooth soft unshadowed beckmann".split(), 0),
}
ALLOWED = {
    "camera": "pos target lens fstop focus shift bokeh roll shutter clipstart clipend",
    "animate": "pos target lens focus roll shutter",
    "sky": "zenith nadir",
    "sunsky": "sundir suncolor sunradius turbidity clouds exposure",
    "hdri": "path rot strength",
    "haze": "density color heightfalloff sunscatter",
    "bounces": "diffuse glossy transmission total clamp direct rr",
    "material": "col rough emit oneside beckmann ior coat coatrough coatfacing absorb waveamp wavescale flowspeed sss sss_col bump bumpscale "
                "pattern patscale patcol2 wetness filmnm abbe filmior filmvar trans transtint leafvar clear edge radial tilt vary cone blend "
                "albedomap normalmap roughmap texscale triplanar aniso anisorot anisomode sheen sheenrough subsurface sssscale sssaniso anisoaxis sheencol sssradius",
    "group": "lo hi",
    "end": "",
    "arealight": "loc target size power col",
    "box": "c size lo hi",
    "rbox": "c size half r flip",
    "sphere": "c r light rad power col nocam soft unshadowed reach smooth aim cone blend",
    "cyl": "a b r",
    "torus": "c axis major minor",
    "rect": "c u v light rad oneside nocam unshadowed reach smooth",
    "mesh": "path pos rot scale mat tex norm rough nosmooth nocam noshadow",
}


def compact(value):
    return json.dumps(value, separators=(",", ":"), allow_nan=False)


def number(value, *, json_number=False):
    if json_number and type(value) not in (int, float):
        raise ValueError("expected a JSON number")
    n = float(value)
    if not math.isfinite(n) or abs(n) > 3.4028234663852886e38:
        raise ValueError("number outside finite F32 range")
    return n


def vector(values, length=3, *, json_number=False):
    if not isinstance(values, (list, tuple)) or len(values) != length:
        raise ValueError(f"expected {length} numbers")
    return tuple(number(v, json_number=json_number) for v in values)


def fields(kind, tokens):
    allowed = ALLOWED[kind].split()
    if kind in PRIMITIVES - {"arealight", "mesh"}:
        allowed += ["mat", "rib", "norefl", "noshadow", "caustics"]
    result = {}
    index = 0
    while index < len(tokens):
        key = tokens[index]
        if kind == "camera" and key == "ortho":
            raise ValueError("orthographic cameras are not rendered yet; use a long lens from far away")
        if key not in allowed:
            raise ValueError(f"unknown {kind} key '{key}'")
        if key == "size":
            count = 2 if kind == "arealight" else 3
        elif key == "rot":
            count = 3 if kind == "mesh" else 1
        else:
            count = OPTIONS[key]
        values = tokens[index + 1:index + 1 + count]
        if len(values) != count:
            raise ValueError(f"'{key}' needs {count} value(s)")
        if count == 0:
            value = True
        elif key in ASSET_ARGS | {"mat", "axis", "anisomode"} or (kind == "mesh" and key == "rough"):
            value = values[0]
        elif count == 1:
            value = number(values[0])
        else:
            value = vector(values, count)
        result.setdefault(key, value)
        index += count + 1
    return result


def add(a, b):
    return tuple(x + y for x, y in zip(a, b))


def sub(a, b):
    return tuple(x - y for x, y in zip(a, b))


def mul(a, factor):
    return tuple(x * factor for x in a)


def dot(a, b):
    x, y, z = a
    return x * b[0] + y * b[1] + z * b[2]


def cross(a, b):
    x, y, z = a
    u, v, w = b
    return (y * w - z * v, z * u - x * w, x * v - y * u)


def box_distance(delta):
    x, y, z = delta
    return math.hypot(max(0, x), max(0, y), max(0, z)) + min(0, max(delta))


@dataclass
class Primitive:
    kind: str
    line: int
    mat: str
    center: tuple
    half: tuple
    shape: tuple = ()
    light: bool = False
    radiates: bool = False
    solid: bool = True
    flipped: bool = False
    allow_overlap: bool = False
    valid: bool = True

    def distance(self, p):
        """Signed distance in object space, also used to narrow overlap candidates."""
        if self.kind in {"box", "rbox"}:
            radius = self.shape[0] if self.shape else 0.0
            return box_distance(tuple(abs(x) - h + radius for x, h in zip(p, self.half))) - radius
        if self.kind == "sphere":
            return math.hypot(*p) - self.half[0]
        if self.kind == "cyl":
            axis, length, radius = self.shape
            axial = dot(p, axis)
            radial = math.hypot(*sub(p, mul(axis, axial)))
            r, z = radial - radius, abs(axial) - length
            return math.hypot(max(0, r), max(0, z)) + min(0, max(r, z))
        axis, major, minor = self.shape
        radial = math.hypot(*(v for i, v in enumerate(p) if i != axis))
        return math.hypot(radial - major, p[axis]) - minor


def primitive(kind, f, line, comment):
    if kind == "arealight":
        center = f["loc"]
        sx, sy = f["size"]
        axis = sub(f["target"], center)
        span = math.hypot(*cross(axis, (0.0, 0.0, 1.0)))
        rad = f["power"] > 0 and max(f.get("col", ONE)) > 0
        return Primitive(kind, line, f"@area{line}", center, (max(sx, sy) / 2,) * 3,
                         light=True, radiates=rad, solid=False, valid=min(sx, sy, span) > 0)

    shape = ()
    valid = True
    if kind == "mesh":
        valid = all(abs(value) >= 1.0 / 3.4028234663852886e38 for value in f.get("scale", ONE))
        return Primitive(kind, line, f.get("mat", f"@mesh{line}"), f.get("pos", ZERO), ZERO,
                         solid=False, valid=valid)
    if kind in {"box", "rbox"}:
        if kind == "box" and "lo" in f:
            center = mul(add(f["lo"], f["hi"]), 0.5)
            half = mul(sub(f["hi"], f["lo"]), 0.5)
        else:
            center = f["c"]
            half = f["half"] if "half" in f else mul(f["size"], 0.5)
        if kind == "rbox":
            shape = (f["r"],)
            valid = 0 < f["r"] <= min(half)
    elif kind == "cyl":
        center = mul(add(f["a"], f["b"]), 0.5)
        direction = sub(f["b"], center)
        length, radius = math.hypot(*direction), f["r"]
        valid = length > 0 and radius > 0
        axis = mul(direction, 1.0 / length) if length else ZERO
        half = tuple(abs(q) + radius * math.sqrt(max(0.0, 1.0 - n * n)) for q, n in zip(direction, axis))
        shape = (axis, length, radius)
    else:
        center = f["c"]
        if kind == "sphere":
            half = (f["r"],) * 3
        elif kind == "torus":
            axis = {"x": 0, "y": 1, "z": 2}.get(f.get("axis"), 2)
            major, minor = f["major"], f["minor"]
            shape = (axis, major, minor)
            half = tuple(minor if i == axis else major + minor for i in range(3))
            valid = major > 0 and minor > 0
        else:
            u, v = f["u"], f["v"]
            half = tuple(abs(x) + abs(y) for x, y in zip(u, v))
            valid = math.hypot(*cross(u, v)) > 0
    solid = kind != "rect"
    light = "light" in f
    radiates = False
    if light:
        if kind == "sphere" and "power" in f:
            radiates = f["power"] > 0 and max(f.get("col", ONE)) > 0
        else:
            radiates = max(f["rad"]) > 0
    return Primitive(kind, line, f["mat"], center, half, shape, light, radiates, solid,
                     f.get("flip", False), comment.strip() == "lint: allow-overlap",
                     valid and (not solid or min(half) > 0))


@dataclass
class Scene:
    primitives: list = field(default_factory=list)
    materials: dict = field(default_factory=dict)
    sky: bool = False
    sun: bool = False
    hdri: bool = False
    camera: dict = field(default_factory=lambda: {
        "pos": (0.0, -5.0, 1.0), "target": (0.0, 0.0, 1.0), "lens": 50.0, "fstop": 0.0,
    })
    end_camera: dict = field(default_factory=dict)


def parse_scene(ir, assets, asset_root):
    scene = Scene()
    groups = []
    for line, text in enumerate(ir.splitlines(), 1):
        try:
            tokens = shlex.split(text, comments=True)
            if not tokens:
                continue
            kind, *args = tokens
            if kind == "overlay":
                if not args or args[0] not in OVERLAY_KINDS:
                    raise ValueError("overlay needs text, badge, bar or panel")
                continue
            if kind == "take":
                if len(args) % 2:
                    raise ValueError("take expects KEY VALUE pairs")
                f = dict(zip(args[::2], args[1::2]))
                unknown = set(f) - TAKE_KEYS
                if unknown:
                    raise ValueError(f"unknown take option {sorted(unknown)[0]!r}")
                if not {"path", "geometry", "prim"} <= set(f) or float(f.get("speed", 1)) <= 0:
                    raise ValueError("take needs path, geometry, prim and speed > 0")
                if not any((asset_root / f[k]).is_file() for k in ("path", "fallback") if k in f):
                    raise ValueError(f"take file does not exist: {f['path']!r}")
                continue
            if kind in VOLUME_KEYS:
                keys, index = VOLUME_KEYS[kind], 0
                while index < len(args):
                    key = args[index]
                    if key not in keys:
                        raise ValueError(f"unknown {kind} key '{key}'")
                    count = 1 if keys[key] == "s" else keys[key]
                    values = args[index + 1:index + 1 + count]
                    if len(values) != count:
                        raise ValueError(f"'{key}' needs {count} value(s)")
                    if keys[key] != "s":
                        [number(v) for v in values]
                    elif key in ("path", "fallback") and not (asset_root / values[0]).is_file():
                        if key == "path" and "fallback" not in args:
                            raise ValueError(f"{kind} file does not exist: {values[0]!r}")
                    index += count + 1
                if kind == "volume" and "path" not in args:
                    raise ValueError("volume needs a path")
                if kind == "dustpuff" and "pos" not in args:
                    raise ValueError("dustpuff needs pos")
                continue
            if kind not in ALLOWED:
                raise ValueError(f"unknown statement '{kind}'")
            if kind == "material":
                if len(args) < 2 or args[1] not in MATERIALS:
                    raise ValueError("expected material NAME and a valid TYPE")
                name, material, *args = args
                f = fields(kind, args)
                emission = material not in {"glass", "water", "clay"} and max(f.get("emit", ZERO)) > 0
                scene.materials.setdefault(name, []).append((line, material, emission))
                continue
            f = fields(kind, args)
            if "shutter" in f and not 0 <= f["shutter"] <= 1:
                raise ValueError("shutter must be between 0 and 1")
            if kind == "camera":
                scene.camera = {"pos": f["pos"], "target": f["target"], "lens": f.get("lens", 50.0),
                                "fstop": f.get("fstop", 0.0)}
            elif kind == "animate":
                scene.end_camera = {**scene.camera, **f}
            elif kind == "sky":
                scene.sky = max(f.get("zenith", ZERO) + f.get("nadir", ZERO)) > 0
            elif kind == "sunsky":
                scene.sun = f.get("exposure", 1) > 0
            elif kind == "hdri":
                scene.hdri = f.get("strength", 1) > 0
                if scene.hdri and not (asset_root / f["path"]).is_file():
                    raise ValueError(f"HDRI asset does not exist: {f['path']!r}")
            elif kind == "group":
                for key in ("lo", "hi"):
                    if key not in f:
                        raise KeyError(key)
                groups.append(line)
            elif kind == "end":
                if not groups:
                    raise ValueError("end without group")
                groups.pop()
            elif kind in PRIMITIVES:
                comment = "lint: allow-overlap" if re.search(r"#\s*lint: allow-overlap\s*$", text) else ""
                item = primitive(kind, f, line, comment)
                if item.kind == "arealight":
                    scene.materials[item.mat] = [(line, "emit", item.radiates)]
                elif item.kind == "mesh":
                    for name in ("path", "tex", "norm", "rough"):
                        if name != "path" and name not in f:
                            continue
                        path = f[name]
                        if name == "path" and "?" in path:  # a rigged character: settings ride as a query
                            path, query = path.split("?", 1)
                            deform = path.lower().endswith(".cfxdeform")  # a baked simulation (deform cache)
                            if not deform and not path.lower().endswith((".glb", ".gltf")):
                                raise ValueError(f"a rigged character must be glTF (.glb): {path!r}")
                            allowed = ("deform", "t", "loop", "rebuild") if deform else (
                                "rig", "clip", "audio", "lipsync", "t", "speed", "loop", "rebuild")
                            for kv in query.split("&"):
                                key, _, value = kv.partition("=")
                                if key not in allowed:
                                    raise ValueError(f"unknown character setting {key!r} in {f[name]!r}")
                                if key == "audio" and not (asset_root / value).is_file():
                                    raise ValueError(f"character audio does not exist: {value!r}")
                        inline = re.fullmatch(r"@cleverfx-obj/([0-9]+)\.obj", path) if name == "path" else None
                        if name == "path" and path in PROCEDURAL_GEOMETRY:
                            continue
                        if name == "path" and path.startswith("@cleverfx-sim/"):
                            continue  # baked by the scene's simulation plugin when it renders
                        if name == "path" and "#" in path:  # `file.glb#part` selects triangles by material name
                            path = path.rsplit("#", 1)[0]
                        if not (inline[1] in assets if inline else (asset_root / path).is_file()):
                            raise ValueError(f"mesh asset does not exist: {path!r}")
                    if "mat" not in f:
                        scene.materials[item.mat] = [(line, "plastic", False)]
                if item.mat not in scene.materials:
                    raise ValueError(f"declare material '{item.mat}' before use")
                scene.primitives.append(item)
        except KeyError as error:
            raise ValueError(f"IR line {line}: {kind} requires '{error.args[0]}'") from error
        except ValueError as error:
            raise ValueError(f"IR line {line}: {error}") from error
    if groups:
        raise ValueError(f"IR line {groups[-1]}: close group with 'end'")
    return scene


def rotation(angles):
    x, y, z = angles
    a, b = math.cos(x), math.sin(x)
    c, d = math.cos(y), math.sin(y)
    e, f = math.cos(z), math.sin(z)
    # Columns of Rz * Ry * Rx, matching runtime pose rotation.
    return ((e * c, f * c, -d), (e * d * b - f * a, f * d * b + e * a, c * b),
            (e * d * a + f * b, f * d * a - e * b, c * a))


IDENTITY = rotation(ZERO)


class Instance:
    def __init__(self, primitive):
        self.primitive = primitive
        self.pos, self.rot, self.scale = ZERO, ZERO, ONE
        self.visible = True
        self.emission = None
        self.update_bounds()

    def update_bounds(self):
        self.basis = rotation(self.rot) if self.rot != ZERO else IDENTITY
        self.center = add(self.primitive.center, self.pos)
        self.min_scale = min(map(abs, self.scale))
        half = tuple(abs(s * h) for s, h in zip(self.scale, self.primitive.half))
        x, y, z = self.basis
        self.half = tuple(abs(a) * half[0] + abs(b) * half[1] + abs(c) * half[2] for a, b, c in zip(x, y, z))
        self.lo, self.hi = sub(self.center, self.half), add(self.center, self.half)
        self.out_of_bounds = max(map(abs, self.lo + self.hi)) > WORLD_LIMIT

    def apply(self, obj):
        old = (self.pos, self.rot, self.scale)
        for key in ("pos", "rot", "scale"):
            if key in obj:
                setattr(self, key, vector(obj[key], json_number=True))
        if "scale" in obj and min(map(abs, self.scale)) < 1.0 / 3.4028234663852886e38:
            raise ValueError(f"object {obj['i']} scale must be invertible")
        if "vis" in obj:
            vis = obj["vis"]
            if type(vis) not in (int, float, bool) or vis not in (0, 1):
                raise ValueError("vis must be 0 or 1")
            self.visible = bool(vis)
        if "em" in obj or "aux" in obj:
            self.emission = max(vector(obj.get("em", obj.get("aux")), json_number=True)) > 0
        if "col" in obj:
            vector(obj["col"], json_number=True)
        if "rough" in obj:
            number(obj["rough"], json_number=True)
        if old != (self.pos, self.rot, self.scale):
            self.update_bounds()

    def distance(self, world):
        p = sub(world, self.center)
        local = p if self.basis is IDENTITY else tuple(dot(p, axis) for axis in self.basis)
        if self.primitive.kind == "box":
            return box_distance(tuple(abs(v) - abs(s) * h for v, s, h in zip(local, self.scale, self.primitive.half)))
        scaled = local if self.scale == ONE else tuple(x / s for x, s in zip(local, self.scale))
        return self.primitive.distance(scaled) * self.min_scale


def stream_frames(stream, instances, camera):
    camera = dict(camera)
    for line, text in enumerate(stream, 1):
        if not text.strip():
            continue
        try:
            frame = json.loads(text)
            if not isinstance(frame, dict):
                raise ValueError("expected a frame object")
            if "cam" in frame:
                cam = frame["cam"]
                if not isinstance(cam, dict):
                    raise ValueError("cam must be an object")
                for key in ("pos", "target", "focus", "shift"):
                    if key in cam:
                        camera[key] = vector(cam[key], 2 if key == "shift" else 3, json_number=True)
                for key in ("lens", "fstop", "bokeh", "roll", "shutter"):
                    if key in cam:
                        camera[key] = number(cam[key], json_number=True)
                if not 0 <= camera.get("shutter", 0) <= 1:
                    raise ValueError("cam.shutter must be between 0 and 1")
            if "time" in frame:
                number(frame["time"], json_number=True)
            if "exposure" in frame and number(frame["exposure"], json_number=True) <= 0:
                raise ValueError("exposure must be positive")
            objects = frame.get("objs", [])
            if not isinstance(objects, list):
                raise ValueError("objs must be an array")
            for obj in objects:
                if not isinstance(obj, dict):
                    raise ValueError("each objs entry must be an object")
                index = obj.get("i")
                if type(index) not in (int, float) or not 0 <= index < len(instances) or index != int(index):
                    raise ValueError("objs.i must be a valid primitive index")
                instances[int(index)].apply(obj)
        except (ValueError, OverflowError) as error:
            raise ValueError(f"stream line {line}: {error}") from error
        yield camera


def camera_frames(scene, instances, stream, frame_count):
    if stream is not None:
        yield from stream_frames(stream, instances, scene.camera)
        return
    count = frame_count or (72 if scene.end_camera else 1)
    camera = scene.camera
    end = scene.end_camera or camera
    for frame in range(count):
        t = frame / max(1, count - 1)
        yield {
            "pos": add(camera["pos"], mul(sub(end["pos"], camera["pos"]), t)),
            "target": add(camera["target"], mul(sub(end["target"], camera["target"]), t)),
            "lens": (1 - t) * camera["lens"] + t * end["lens"],
            "fstop": camera["fstop"],
        }


def contains(outer, inner):
    return all(lo <= x and y <= hi for lo, x, y, hi in zip(outer.lo, inner.lo, inner.hi, outer.hi))


def cavity_pairs(instances):
    """Match inward rounded boxes to the smallest concentric outer shell."""
    shells = defaultdict(list)
    for i, inst in enumerate(instances):
        p = inst.primitive
        if p.kind == "rbox" and p.valid and not p.flipped:
            shells[(p.center, p.mat)].append(i)
    pairs = {}
    for i, inst in enumerate(instances):
        p = inst.primitive
        if p.kind == "rbox" and p.valid and p.flipped:
            enclosing = [j for j in shells[(p.center, p.mat)]
                         if all(a < b for a, b in zip(p.half, instances[j].primitive.half))]
            if enclosing:
                pairs[min(enclosing, key=lambda j: math.prod(instances[j].primitive.half))] = i
    return pairs


def cavity(instances, pairs, index):
    if index in pairs:
        shell, inner = instances[index], instances[pairs[index]]
        if inner.visible and (shell.pos, shell.rot, shell.scale) == (inner.pos, inner.rot, inner.scale):
            return inner
    return None


def camera_hit(pos, instances, pairs):
    x, y, z = pos
    nearest = None
    for index, inst in enumerate(instances):
        p = inst.primitive
        if not (p.solid and p.valid and inst.visible):
            continue
        a, b, c = inst.lo
        d, e, f = inst.hi
        if not (a - CLEARANCE < x < d + CLEARANCE and b - CLEARANCE < y < e + CLEARANCE
                and c - CLEARANCE < z < f + CLEARANCE):
            continue
        distance = inst.distance(pos)
        if p.flipped:
            distance = abs(distance)
        if distance >= CLEARANCE:
            continue
        inner = cavity(instances, pairs, index)
        if inner:
            distance = max(distance, -inner.distance(pos))
        if distance < CLEARANCE and (nearest is None or distance < nearest[1]):
            nearest = (p.line, distance)
    return nearest


def assembly(instances, pairs, warn):
    """Sweep first-frame solid bounds, confirming substantial shared interior."""
    solids = sorted(
        (i for i, inst in enumerate(instances)
         if inst.visible and inst.primitive.solid and inst.primitive.valid and not inst.primitive.flipped),
        key=lambda i: instances[i].lo[0],
    )
    active = []
    contacts = overlaps = 0
    for i in solids:
        inst = instances[i]
        active = [j for j in active if instances[j].hi[0] >= inst.lo[0] - CONTACT]
        for j in active:
            other = instances[j]
            low = tuple(map(max, inst.lo, other.lo))
            high = tuple(map(min, inst.hi, other.hi))
            depth = sub(high, low)
            if min(depth) < -CONTACT:
                continue
            if min(depth) <= CONTACT:
                contacts += 1
                continue
            if inst.primitive.allow_overlap or other.primitive.allow_overlap:
                continue
            inner_i, inner_j = cavity(instances, pairs, i), cavity(instances, pairs, j)
            if (inner_i and contains(inner_i, other)) or (inner_j and contains(inner_j, inst)):
                continue
            if any(d < max(0.01, 0.15 * 2 * min(a, b)) for d, a, b in zip(depth, inst.half, other.half)):
                continue
            point = mul(add(low, high), 0.5)
            if inst.distance(point) < -CONTACT and other.distance(point) < -CONTACT:
                overlaps += 1
                first, second = sorted((inst.primitive.line, other.primitive.line))
                warn("overlap", f"IR lines {first} and {second}: reposition one solid or mark an intentional "
                     "join with '# lint: allow-overlap'.")
        active.append(i)
    return contacts, overlaps


def inspect(ir, stream=None, frame_count=None, asset_root=Path(".")):
    plugins = record_summary(plugin_records(ir))
    ir, assets = split_assets(ir)
    scene = parse_scene(ir, assets, asset_root)
    instances = [Instance(p) for p in scene.primitives]
    issues = {}

    def warn(code, fix):
        if code in issues:
            issues[code]["count"] += 1
        else:
            issues[code] = {"code": code, "count": 1, "fix": fix}

    lights = sum(p.light for p in scene.primitives)
    materials = sum(len(entries) for entries in scene.materials.values())
    count = len(instances)
    # The binary SAH BVH can have at most 2N-1 nodes; use safe headroom even before build.
    words = RESERVED_WORDS + 64 + 20 * (count + lights) + 12 * materials + 8 * max(0, 2 * count - 1)
    if words > SCENE_WORDS:
        warn("budget", f"Estimated GPU budget is {words} words. Simplify geometry or reuse materials "
             f"to fit {SCENE_WORDS}. The estimate includes worst-case BVH nodes.")
    if lights > 16:
        warn("lights", f"{lights} sampled lights. Use at most 16 or remove 'light' from decorative emitters.")
    used = {p.mat for p in scene.primitives}
    for name, entries in scene.materials.items():
        for line, _, _ in entries[(1 if name in used else 0):]:
            warn("unused", f"IR line {line}: remove or use material '{name}'.")
    for p in scene.primitives:
        if not p.valid:
            warn("degenerate", f"IR line {p.line}: fix {p.kind} dimensions, radius or axis.")
    if not instances:
        warn("empty", "Add geometry to the scene.")

    pairs = cavity_pairs(instances)
    bad_frames = frames = dark_frames = contacts = overlaps = 0
    out_of_bounds = set()
    for frame, cam in enumerate(camera_frames(scene, instances, stream, frame_count)):
        frames += 1
        if cam["pos"] == cam["target"] or cam["lens"] <= 0 or cam["fstop"] < 0:
            warn("camera_view", f"Frame {frame}: separate camera pos and target, with lens > 0 and fstop >= 0.")
        hit = camera_hit(cam["pos"], instances, pairs)
        if hit:
            bad_frames += 1
            line, distance = hit
            warn("camera", f"Frame {frame}, IR line {line}: camera clearance {distance:.3f}m. "
                 "Move camera or solid to leave 0.05m.")
        if frame == 0:
            contacts, overlaps = assembly(instances, pairs, warn)
        lit = scene.sky or scene.sun or scene.hdri
        for inst in instances:
            if not inst.visible:
                continue
            p = inst.primitive
            if p.valid and p.line not in out_of_bounds and inst.out_of_bounds:
                out_of_bounds.add(p.line)
                warn("bounds", f"Frame {frame}, IR line {p.line}: move or rescale {p.kind} within ±{WORLD_LIMIT:g}m.")
            if not lit and p.valid:
                _, kind, emission = scene.materials[p.mat][0]
                if inst.emission is not None and kind not in {"glass", "water", "clay"}:
                    emission = inst.emission
                lit = p.radiates or emission
        if not lit:
            dark_frames += 1
    if not frames:
        raise ValueError("stream contains no frames")
    if dark_frames:
        warn("dark", f"{dark_frames}/{frames} frames have no light. Add a sky, softbox or emissive object.")

    # OraclePlugin lint: errors are issues (they fail --strict), warnings are notes.
    notes = []
    for finding in plugins["findings"]:
        code = f"plugin:{finding.get('code', 'finding')}"
        if finding.get("level") == "error":
            warn(code, f"[{finding['plugin']}] {finding.get('fix', '')}")
        else:
            notes.append({"code": code, "fix": f"[{finding['plugin']}] {finding.get('fix', '')}"})

    result = {"primitives": count, "meshes": sum(p.kind == "mesh" for p in scene.primitives),
              "materials": materials, "lights": lights, "gpu_words_est": words,
              "headroom": SCENE_WORDS - words, "frames": frames, "camera_unsafe": bad_frames,
              "contacts": contacts, "overlaps": overlaps, "issues": list(issues.values())}
    if plugins["plugins"]:
        result["plugins"] = plugins["plugins"]
    if notes:
        result["notes"] = notes
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", type=Path)
    parser.add_argument("--stream", help="NDJSON path, or - for stdin")
    parser.add_argument("--frames", type=int, help="frame count for non-streamed IR")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--strict", action="store_true")
    args = parser.parse_args()
    if args.frames is not None and args.frames < 1:
        parser.error("--frames must be positive")
    try:
        ir, embedded = read_scene(args.scene)
        asset_root = asset_directory(args.scene)
        if args.stream == "-":
            result = inspect(ir, sys.stdin, asset_root=asset_root)
        elif args.stream is not None:
            with Path(args.stream).open(encoding="utf-8") as stream:
                result = inspect(ir, stream, asset_root=asset_root)
        else:
            result = inspect(ir, embedded.splitlines() if embedded.strip() else None, args.frames, asset_root)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"cleverfx: {error}", file=sys.stderr)
        return 2

    if args.json:
        print(compact(result))
    else:
        print(f"{result['primitives']} primitives, {result['materials']} materials, {result['lights']} sampled lights, "
              f"{result['gpu_words_est']} GPU words est. ({result['headroom']} free), {result['frames']} frames, "
              f"{result['camera_unsafe']} camera frames at risk, {result['contacts']} contacts, {result['overlaps']} overlaps")
        for item in result["issues"]:
            print(f"{item['code']} ({item['count']}): {item['fix']}")
        for item in result.get("notes", []):
            print(f"note {item['code']}: {item['fix']}")
        for item in result.get("plugins", []):
            print(f"plugin {item['name']} {item['version']}: {', '.join(item['kinds'])}")
    return int(args.strict and bool(result["issues"]))


if __name__ == "__main__":
    sys.exit(main())
