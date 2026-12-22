"""Turns a .blend file into a CleverFX project, with the user's own Blender.

  blender -b FILE.blend --disable-autoexec -P tools/blend_import.py -- OUTDIR CLEVERFX [--frame N] [--bake PIXELS] [--animate 1]

Writes OUTDIR/src/main.clvr (camera, lights, materials and objects as source to edit), one
assets/NAME.glb for each distinct mesh with its modifiers applied, assets/NAME.obj for hair, and
assets/world.hdr. Node networks that are not plain image textures are baked to images. What has no
counterpart is listed at the top of the source and on stdout as `not carried over: ...`.
"""
import json
import math
import re
import struct
import sys
from pathlib import Path

import bmesh
import bpy
import numpy as np
from mathutils import Matrix, Vector

args = sys.argv[sys.argv.index("--") + 1:]
OUT, DEP = Path(args[0]), args[1]
opt = dict(zip(args[2::2], args[3::2]))
BAKE = int(opt.get("--bake", 1024))
scene, layer = bpy.context.scene, bpy.context.view_layer
FILM = opt.get("--animate") == "1"
if FILM:
    scene.frame_set(scene.frame_start)
elif "--frame" in opt:
    scene.frame_set(int(opt["--frame"]))
(OUT / "src").mkdir(parents=True, exist_ok=True)
(OUT / "assets").mkdir(exist_ok=True)
lost, taken = {}, set()


def lose(what, where):
    lost.setdefault(what, [])
    if where not in lost[what]:
        lost[what].append(where)


KEYWORDS = set("as break class continue data decreases else false for fun if impl import in is match null object package private pub return "
               "this trait true type val var when while box rbox sphere cyl torus rect mesh hair sky camera hdri glass metal plastic "
               "clay emit water foliage poly floor bounces animate set out sout io main place mats exposure at repeat character take".split())


def name(text, prefix="o"):
    words = [w for w in re.split(r"[^A-Za-z0-9]+", text) if w] or [prefix]
    s = words[0][:1].lower() + words[0][1:] + "".join(w[:1].upper() + w[1:] for w in words[1:])
    s = s if s[0].isalpha() else prefix + s
    s = s[:40]
    k, n = s, 2
    while k.lower() in taken or k in KEYWORDS:
        k, n = f"{s}{n}" if not s[-1].isdigit() else f"{s}n{n}", n + 1
    taken.add(k.lower())
    return k


def num(x):
    x = 0 if abs(x) < 1e-6 else x
    s = f"{x:.5f}" if abs(x) >= 0.01 or x == 0 else f"{x:.8f}"
    s = s.rstrip("0")
    return ("0.0" if s in ("0.", "-0.") else s + "0" if s.endswith(".") else s) + "f32"


def v3(v):
    return "v3(" + ", ".join(num(x) for x in v) + ")"


def rgb(v):
    return "rgb(" + ", ".join(num(x) for x in v[:3]) + ")"


def record(kind, fields, plain):
    """`Kind(a = 1, ...)` without the fields that keep their default."""
    keep = [f"{k} = {f(v)}" for k, (v, f) in fields.items() if k not in plain or abs(v - plain[k]) > 1e-6]
    return f"{kind}(" + ", ".join(keep) + ")"


# ---------------------------------------------------------------- materials
class Src:
    """An output socket, and the groups that lead to it."""
    def __init__(self, socket, path=()):
        self.socket, self.path, self.node, self.name = socket, path, socket.node, socket.name


def linear(socket):
    v = socket.default_value
    return tuple(v)[:3] if hasattr(v, "__len__") else float(v)


def source(socket, path=()):
    """What feeds `socket`: None (its own value), a value, or a Src. Reroutes, muted nodes and groups are seen through."""
    while True:
        if not socket.is_linked:
            return None if not path or socket.node.type != "GROUP" or not hasattr(socket, "default_value") else linear(socket)
        link = socket.links[0]
        if link.is_muted:
            return None
        node, out = link.from_node, link.from_socket
        if node.type == "REROUTE":
            socket = node.inputs[0]
        elif node.mute:
            inner = [k.from_socket for k in node.internal_links if k.to_socket == out]
            if not inner:
                return None
            socket = inner[0]
        elif node.type == "GROUP" and node.node_tree:
            end = next((n for n in node.node_tree.nodes if n.type == "GROUP_OUTPUT" and n.is_active_output), None)
            inner = end and next((i for i in end.inputs if i.identifier == out.identifier), None)
            if not inner:
                return None
            socket, path = inner, path + (node,)
            if not socket.is_linked:
                return linear(socket) if hasattr(socket, "default_value") else None
        elif node.type == "GROUP_INPUT" and path:
            outer = next((i for i in path[-1].inputs if i.identifier == out.identifier), None)
            if not outer:
                return None
            socket, path = outer, path[:-1]
            if not socket.is_linked:
                return linear(socket) if hasattr(socket, "default_value") else None
        elif node.type in ("RGB", "VALUE"):
            return linear(out)
        elif node.type == "BLACKBODY" and source(node.inputs[0], path) is None:
            return blackbody(node.inputs[0].default_value)
        else:
            return Src(out, path)


def blackbody(t):
    """Rec.709 colour of a black body, luminance 1."""
    nm = np.arange(380., 781., 5.)
    glow = nm ** -5. / (np.exp(1.4387769e7 / (nm * t)) - 1)
    g = lambda m, a, b: np.exp(-.5 * ((nm - m) / np.where(nm < m, a, b)) ** 2)
    x = (glow * (1.056 * g(599.8, 37.9, 31.) + .362 * g(442., 16., 26.7) - .065 * g(501.1, 20.4, 26.2))).sum()
    y = (glow * (.821 * g(568.8, 46.9, 40.5) + .286 * g(530.9, 16.3, 31.1))).sum()
    z = (glow * (1.217 * g(437., 11.8, 36.) + .681 * g(459., 26., 13.8))).sum()
    return tuple(max(float(c / y), 0.) for c in (3.2404542 * x - 1.5371385 * y - .4985314 * z, -.969266 * x + 1.8760108 * y + .041556 * z, .0556434 * x - .2040259 * y + 1.0572252 * z))


lum = lambda c: .2126 * c[0] + .7152 * c[1] + .0722 * c[2]
ior_of = lambda f0: (1 + math.sqrt(min(f0, .9))) / (1 - math.sqrt(min(f0, .9)))
f0_of = lambda ior: ((ior - 1) / (ior + 1)) ** 2


class Look:
    """A Blender surface as numbers, and the sockets behind those that vary over it."""
    def __init__(self, **v):
        self.kind, self.whole, self.normal, self.bumpy, self.side, self.link = "surface", False, None, False, 0, {}
        self.v = dict(col=(.8, .8, .8), rough=.5, metallic=0., ior=1.5, alpha=1., through=0., coat=0., coatRough=.03, sheen=0., sheenRough=.5,
                      sheenCol=(1, 1, 1), sss=0., sssRadius=(1, .2, .1), sssScale=.05, aniso=0., anisoRot=0., glow=(0, 0, 0), glowStrength=1., edge=1., clear=0., beckmann=False, coatFacing=0.)
        self.v.update(v)

    def take(self, key, socket, path):
        if socket is None:
            return
        s = source(socket, path)
        self.link.pop(key, None)
        if s is None:
            self.v[key] = linear(socket)
        elif isinstance(s, Src):
            self.link[key] = s
        elif isinstance(self.v[key], tuple):
            self.v[key] = tuple(s)[:3] if hasattr(s, "__len__") else (float(s),) * 3
        else:
            self.v[key] = lum(s) if hasattr(s, "__len__") else float(s)

    def borrow(self, other, *keys):
        for k in keys:
            self.v[k] = other.v[k]
            self.link.pop(k, None)
            if k in other.link:
                self.link[k] = other.link[k]

    def like(self):
        if self.v["alpha"] == 0 and "alpha" not in self.link:
            return "clear"
        if self.v["through"] > .5:
            return "glass"
        if "glow" in self.link or max(self.v["glow"]) * self.v["glowStrength"] > 0:
            return "glow"
        return "metal" if self.v["metallic"] > .5 else "body"


def front(fac, path):
    """For a mix by which side is seen: the input that the front gets."""
    s = source(fac, path)
    return 0 if isinstance(s, Src) and s.node.type == "NEW_GEOMETRY" and s.name == "Backfacing" else None


def edge(s):
    """The refractive index whose Fresnel curve a factor follows."""
    if isinstance(s, Src) and s.node.type == "FRESNEL" and source(s.node.inputs["IOR"], s.path) is None:
        return max(s.node.inputs["IOR"].default_value, 1.0001)
    if isinstance(s, Src) and s.node.type == "LAYER_WEIGHT" and source(s.node.inputs["Blend"], s.path) is None:
        b = min(s.node.inputs["Blend"].default_value, .99)
        return 1 / max(1 - b, 1e-3) if s.name == "Fresnel" else -(2 * b if b < .5 else .5 / (1 - b))  # a power of the cosine
    return None


def mix(a, b, f, ior, title):
    """(1 - f) a + f b, or b over a by the Fresnel curve of `ior`, as one surface."""
    if ior is None and f > .5 and not (a.like() in ("body", "metal") and b.like() == "clear"):
        a, b, f = b, a, 1 - f
    kinds = a.like(), b.like()
    if ior is not None and ior < 0:
        if kinds[0] in ("body", "metal") and kinds[1] == "metal" and not a.v["coat"]:
            a.v.update(coat=lum(b.v["col"]) if "col" not in b.link else .8, coatRough=b.v["rough"], coatFacing=-ior)
            return a
        ior = 1.5
    share = f if ior is None else f0_of(ior)
    if ior is None and f < .004:
        return a
    if "glass" in kinds and "clear" in kinds:
        k, c, w = (a, b, 1 - f) if kinds[1] == "clear" else (b, a, f)
        k.v["clear"] = 1 - (1 - k.v["clear"]) * w
        if "col" not in k.link:
            k.v["col"] = tuple(x * w + y * (1 - w) for x, y in zip(k.v["col"], c.v["col"]))
        return k
    if "clear" in kinds:
        k = a if kinds[1] == "clear" else b
        k.v["alpha"] *= 1 - f if kinds[1] == "clear" else f
        return k
    if "glass" in kinds:  # clear with a tint, or a shine that glass has anyway
        return a if kinds[0] == "glass" else b
    if "glow" in kinds:
        k, g = (a, b) if kinds[1] == "glow" else (b, a)
        w = f if kinds[1] == "glow" else 1 - f
        k.borrow(g, "glow", "glowStrength")
        k.v["glowStrength"] *= w
        return k
    if set(kinds) == {"body", "metal"}:
        k, g, w = (a, b, share) if kinds[0] == "body" else (b, a, 1 - share)
        light = lambda x: lum(x.v["col"]) if "col" not in x.link else .4
        shine = w * light(g)
        k.borrow(g, "rough", "aniso", "anisoRot", "edge", "beckmann")
        k.normal = k.normal or g.normal
        k.v["sheen"] *= 1 - w
        if ior is not None and kinds[0] == "body":  # a varnish
            k.v["ior"], k.v["edge"] = ior, 1.
        elif shine < .2 and light(k) > shine:
            k.v["ior"] = ior_of(shine)
        else:  # as much light from each as in the mix
            k.v["metallic"] = shine / max(shine + (1 - w) * light(k), 1e-6)
            if "col" in g.link and "col" not in k.link:
                k.borrow(g, "col")
            elif "col" not in k.link:
                k.v["col"] = tuple(x * (1 - w) + y * w for x, y in zip(k.v["col"], g.v["col"]))
        return k
    if kinds == ("metal", "metal"):
        if ior is not None or b.v["rough"] < .5 * a.v["rough"]:
            a.v["coat"], a.v["coatRough"] = min(share / .04, 1.), b.v["rough"]
        elif "col" not in a.link:
            a.v["col"] = tuple(x * (1 - f) + y * f for x, y in zip(a.v["col"], b.v["col"]))
        return a
    if "col" not in a.link and "col" not in b.link:
        a.v["col"] = tuple(x * (1 - f) + y * f for x, y in zip(a.v["col"], b.v["col"]))
    elif "col" not in a.link:
        a.borrow(b, "col")
    lose("the weaker half of some shader mixes", title)
    return a


def shader(s, title, depth=0):
    """The Look of a shader output."""
    if not isinstance(s, Src):
        return Look(col=(0, 0, 0), rough=1., ior=1.)
    node, path, I, T = s.node, s.path, s.node.inputs, s.node.type
    k = Look()
    if T == "BSDF_PRINCIPLED":
        for key, socket in dict(col="Base Color", rough="Roughness", metallic="Metallic", ior="IOR", through="Transmission Weight", coat="Coat Weight",
                                coatRough="Coat Roughness", sheen="Sheen Weight", sheenRough="Sheen Roughness", sheenCol="Sheen Tint", sss="Subsurface Weight",
                                sssRadius="Subsurface Radius", sssScale="Subsurface Scale", aniso="Anisotropic", anisoRot="Anisotropic Rotation",
                                glow="Emission Color", glowStrength="Emission Strength", alpha="Alpha").items():
            k.take(key, I.get(socket), path)
        level = source(I["Specular IOR Level"], path)
        level = I["Specular IOR Level"].default_value if level is None else level if isinstance(level, float) else .5
        if abs(level - .5) > .01:
            k.v["ior"] = ior_of(f0_of(k.v["ior"]) * 2 * level)
        if k.v["glowStrength"] == 0 and "glowStrength" not in k.link:
            k.link.pop("glow", None)
            k.v["glow"] = (0, 0, 0)
    elif T in ("BSDF_DIFFUSE", "BSDF_TRANSLUCENT", "SUBSURFACE_SCATTERING", "BSDF_TOON"):
        k.take("col", I["Color"], path)
        k.v["rough"], k.v["ior"] = 1., 1.
        if T == "SUBSURFACE_SCATTERING":
            k.v["sss"] = 1.
            k.take("sssRadius", I["Radius"], path)
            k.take("sssScale", I["Scale"], path)
        elif T != "BSDF_DIFFUSE":
            lose("translucent and toon shader nodes (drawn as diffuse)", title)
    elif T == "BSDF_SHEEN":
        k.v.update(col=(0, 0, 0), rough=1., ior=1., sheen=1.)
        k.take("sheenCol", I["Color"], path)
        k.take("sheenRough", I["Roughness"], path)
    elif T in ("BSDF_GLOSSY", "BSDF_ANISOTROPIC", "BSDF_METALLIC"):
        if node.distribution == "BECKMANN" and I["Roughness"].default_value > .05:
            k.v["beckmann"] = True
        k.v["edge"] = 1. if T == "BSDF_METALLIC" else 0.
        k.take("col", I.get("Color") or I["Base Color"], path)
        k.take("rough", I["Roughness"], path)
        k.take("aniso", I.get("Anisotropy"), path)
        k.v["metallic"] = 1.
    elif T in ("BSDF_GLASS", "BSDF_REFRACTION"):
        k.v["through"] = 1.
        k.take("col", I["Color"], path)
        k.take("rough", I["Roughness"], path)
        k.take("ior", I["IOR"], path)
    elif T == "EMISSION":
        k.v["col"], k.v["ior"] = (0, 0, 0), 1.
        k.take("glow", I["Color"], path)
        k.take("glowStrength", I["Strength"], path)
        if k.v["glowStrength"] == 0 and "glowStrength" not in k.link:
            k.v["glow"] = (0, 0, 0)
            k.link.pop("glow", None)
    elif T == "BSDF_TRANSPARENT":
        k.v["alpha"] = 0.
        k.take("col", I["Color"], path)
    elif T in ("BSDF_HAIR_PRINCIPLED", "BSDF_HAIR"):
        k.kind = "hair"
        k.v.update(HAIR)
        k.take("col", I.get("Color"), path)
        k.take("rough", I.get("Roughness") or I.get("RoughnessU"), path)
        if T == "BSDF_HAIR_PRINCIPLED":
            k.take("radial", I.get("Radial Roughness"), path)
            k.take("ior", I.get("IOR"), path)
            k.take("tilt", I.get("Offset"), path)
            if node.parametrization == "MELANIN":
                k.v["melanin"] = .8
                k.take("melanin", I.get("Melanin"), path)
                k.take("redness", I.get("Melanin Redness"), path)
        if k.link:
            lose("hair whose colour or roughness varies", title)
    elif T == "ADD_SHADER" and depth < 12:
        a, b = (shader(source(i, path), title, depth + 1) for i in I[-2:])
        ka, kb = a.like(), b.like()
        if "glow" in (ka, kb) and ka != kb:
            k, g = (a, b) if kb == "glow" else (b, a)
            k.borrow(g, "glow", "glowStrength")
        else:
            k = mix(a, b, .5, None, title)
            if "glass" not in (ka, kb) and "col" not in k.link:
                k.v["col"] = tuple(min(x + y, 1) for x, y in zip(a.v["col"], b.v["col"]))
    elif T == "MIX_SHADER" and depth < 12:
        f = source(I[0], path)
        seen = front(I[0], path)
        if seen is not None:
            ab = [shader(source(i, path), title, depth + 1) for i in I[-2:]]
            k, other = (ab[seen], ab[1 - seen]) if ab[seen].like() != "clear" else (ab[1 - seen], ab[seen])
            if k.like() == "glow" and other.like() == "clear":
                k.side = 1 if k is ab[seen] else -1
        else:
            a, b = (shader(source(i, path), title, depth + 1) for i in I[-2:])
            kinds = a.like(), b.like()
            if "clear" in kinds and kinds != ("clear", "clear") and isinstance(f, Src) and edge(f) is None and "alpha" not in a.link and "alpha" not in b.link:
                k = a if kinds[1] == "clear" else b
                k.link["alpha"], k.link["alphaFlip"] = f, kinds[1] == "clear"
            else:
                if isinstance(f, Src) and edge(f) is None:
                    lose("shader mixes that vary over the surface", title)
                    k = mix(a, b, .5, None, title)
                else:
                    k = mix(a, b, I[0].default_value if f is None else f if isinstance(f, float) else .5, edge(f), title)
    else:
        k.whole = True
        lose("shaders with no counterpart, baked to a plain surface: " + T.replace("BSDF_", "").lower(), title)
    if k.normal is None and "Normal" in I:
        n = source(I["Normal"], path)
        k.normal = n if isinstance(n, Src) else None
    return k


HAIR = dict(radial=.3, tilt=.0349, vary=0., melanin=None, redness=1., ior=1.55)


def look_at(mat):
    if mat is None:
        return Look()
    if not mat.node_tree:
        return Look(col=tuple(mat.diffuse_color)[:3], rough=mat.roughness, metallic=mat.metallic)
    out = mat.node_tree.get_output_node("CYCLES") or mat.node_tree.get_output_node("ALL")
    if out is None:
        return Look()
    if isinstance(source(out.inputs["Volume"]), Src):
        lose("a volume inside a surface", mat.name)
    k = shader(source(out.inputs["Surface"]), mat.name)
    if k.like() == "clear" and min(k.v["col"]) < .99:  # tinted, and otherwise not there
        k.v.update(alpha=1., through=1., rough=0., ior=1.0001)
    k.bumpy = isinstance(source(out.inputs["Displacement"]), Src)
    if k.bumpy and mat.displacement_method != "BUMP":
        lose("true displacement (its bump is kept)", mat.name)
    return k


def plain_image(s, uv):
    """An image used as it is, through the mesh's own texture coordinates."""
    n = s.node
    if n.type != "TEX_IMAGE" or not n.image or n.projection != "FLAT" or n.extension != "REPEAT" or s.name != "Color" or n.image.source not in ("FILE", "GENERATED"):
        return False
    if not n.image.size[0]:
        lose("missing image files", n.image.name)
        return False
    v = source(n.inputs["Vector"], s.path)
    if v is None:
        return True
    return isinstance(v, Src) and ((v.node.type == "UVMAP" and v.node.uv_map in ("", uv)) or (v.node.type == "TEX_COORD" and v.name == "UV"))


def as_is(k, uv):
    if k.whole or k.bumpy or not uv:
        return False
    for key, s in k.link.items():
        if key == "alphaFlip":
            if s:
                return False
        elif key == "alpha":
            if not (s.node.type == "TEX_IMAGE" and s.name == "Alpha" and "col" in k.link and k.link["col"].node == s.node):
                return False
        elif key not in ("col", "glow") or not plain_image(s, uv):
            return False
    if k.normal is not None:
        n = k.normal.node
        c = source(n.inputs["Color"], k.normal.path) if n.type == "NORMAL_MAP" else None
        if n.type != "NORMAL_MAP" or n.space != "TANGENT" or n.uv_map not in ("", uv) or source(n.inputs["Strength"], k.normal.path) is not None or not isinstance(c, Src) or not plain_image(c, uv):
            return False
    return True


VARIES = ("col", "rough", "metallic", "alpha", "glow")


def average(image, channels=3):
    px = np.empty(len(image.pixels), "f4")
    image.pixels.foreach_get(px)
    px = px.reshape(-1, 4)
    px = px[px[:, :3].max(1) > 0] if (px[:, :3].max(1) > 0).any() else px
    return [float(x) for x in px[:, :channels].mean(0)]


def expose(tree, s):
    """The socket of `tree` that carries `s`, brought out of its groups through outputs made for it."""
    if not s.path:
        return next(o for o in tree.nodes[s.node.name].outputs if o.identifier == s.socket.identifier)
    outer = tree.nodes[s.path[0].name]
    outer.node_tree = outer.node_tree.copy()
    inner = expose(outer.node_tree, type("Inner", (), dict(path=s.path[1:], node=s.node, socket=s.socket)))
    made = outer.node_tree.interface.new_socket("cfx", in_out="OUTPUT", socket_type="NodeSocketColor")
    end = next(n for n in outer.node_tree.nodes if n.type == "GROUP_OUTPUT" and n.is_active_output)
    outer.node_tree.links.new(inner, next(i for i in end.inputs if i.identifier == made.identifier))
    return next(o for o in outer.outputs if o.identifier == made.identifier)


def around(tree, side):
    """What depends on the eye is seen from everywhere on one side at once: each sample looks from a direction of its own."""
    made, L = None, tree.links.new

    def node(kind, *inputs, **settings):
        n = tree.nodes.new("ShaderNode" + kind)
        for key, v in settings.items():
            setattr(n, key, v)
        for i, v in enumerate(inputs):
            if hasattr(v, "is_output"):
                L(v, n.inputs[i])
            elif v is not None:
                n.inputs[i].default_value = v
        return n
    for n in list(tree.nodes):
        for o in n.outputs:
            if not o.is_linked or (n.type, o.name) not in (("TEX_COORD", "Reflection"), ("NEW_GEOMETRY", "Incoming")):
                continue
            if made is None:  # a point on the unit sphere about the tip of the normal: the cosine law
                geo = node("NewGeometry")
                dice = node("SeparateXYZ", node("TexWhiteNoise", geo.outputs["Position"]).outputs["Color"])
                math_ = lambda op, a, b=None, c=None: node("Math", a, b, c, operation=op).outputs[0]
                z = math_("MULTIPLY_ADD", dice.outputs[0], 2., -1.)
                r = math_("SQRT", math_("MAXIMUM", math_("SUBTRACT", 1., math_("MULTIPLY", z, z)), 0.))
                a = math_("MULTIPLY", dice.outputs[1], 2 * math.pi)
                ball = node("CombineXYZ", math_("MULTIPLY", r, math_("COSINE", a)), math_("MULTIPLY", r, math_("SINE", a)), z)
                up = node("VectorMath", geo.outputs["Normal"], (side,) * 3, operation="MULTIPLY")
                sum_ = node("VectorMath", up.outputs[0], ball.outputs[0], operation="ADD")
                made = node("VectorMath", sum_.outputs[0], operation="NORMALIZE").outputs[0]
            for to in [l.to_socket for l in o.links]:
                L(made, to)
    return made is not None


def bake(ob, slot, mat, k, key, kind="EMIT"):
    """What `key` is over the mesh, as an image in its active texture coordinates."""
    data = key not in ("col", "glow")
    size = 64 if key not in VARIES and key != "normal" else PIXELS
    img = bpy.data.images.new(f"{mat.name}-{key}", size, size, alpha=False, is_data=data, float_buffer=key == "glow")
    many = False
    if key == "normal":
        img.generated_color = (.5, .5, 1, 1)
    others = []
    for i, s in enumerate(ob.material_slots):
        m = s.material.copy() if s.material else bpy.data.materials.new("none")
        t = m.node_tree
        if i == slot and key != "normal" and kind == "EMIT" and not (k.whole and key == "glow"):
            em = t.nodes.new("ShaderNodeEmission")
            t.links.new(expose(t, k.link[key]), em.inputs["Color"])
            end = t.get_output_node("CYCLES") or t.nodes.new("ShaderNodeOutputMaterial")
            t.links.new(em.outputs[0], end.inputs["Surface"])
            many = key == "glow" and around(t, k.side or 1)
            for l in list(end.inputs["Displacement"].links):
                t.links.remove(l)
        n = t.nodes.new("ShaderNodeTexImage")
        n.image = img if i == slot else SPARE
        t.nodes.active = n
        others.append((s, s.material, m))
        s.material = m
    scene.cycles.samples = 64 if many else 1
    kw = {"pass_filter": {"COLOR"}} if kind in ("DIFFUSE", "GLOSSY", "TRANSMISSION") else {}
    try:
        bpy.ops.object.bake(type="NORMAL" if key == "normal" else kind, use_clear=False, margin=8, **kw)
    except RuntimeError as e:
        lose("a texture that did not bake", f"{mat.name}: {str(e).strip().splitlines()[-1]}")
    for s, was, m in others:
        s.material = was
        bpy.data.materials.remove(m)
    if key == "glow":  # to eight bits, its peak in the strength
        px = np.empty(len(img.pixels), "f4")
        img.pixels.foreach_get(px)
        bpy.data.images.remove(img)
        c = np.maximum(px.reshape(-1, 4)[:, :3], 0)
        lit = c[c.max(1) > 0]
        k.mean = tuple(float(x) for x in lit.mean(0)) if len(lit) else (0., 0., 0.)
        k.even = not len(lit) or float(lit.std(0).max()) < .25 * max(k.mean)
        top = max(float(c.max()), 1e-6)
        c /= top
        k.v["glowStrength"] *= top
        px.reshape(-1, 4)[:, :3] = np.where(c <= .0031308, 12.92 * c, 1.055 * np.maximum(c, 1e-9) ** (1 / 2.4) - .055)
        px[3::4] = 1
        img = bpy.data.images.new(f"{mat.name}-glow", size, size, alpha=False)
        img.pixels.foreach_set(px)
        k.top = top
    img.pack()
    return img


SPARE = bpy.data.images.new("spare", 8, 8)
PIXELS = BAKE


def lamp_only(k):
    """Whether a look does nothing but shine."""
    v = k.v
    return k.kind == "surface" and k.like() == "glow" and not k.whole and not (k.link.keys() - {"glow", "glowStrength"}) and max(v["col"]) == 0 and v["ior"] <= 1.0001 and v["metallic"] == v["coat"] == v["sheen"] == 0 and v["alpha"] == 1


def dress(ob, looks, uv, hidden):
    """Clean glTF materials for the mesh. Returns, for each slot, the part's name and its Look."""
    result, clean = [], []
    keep = all(as_is(k, uv) for _, k in looks)
    if not keep:
        me = ob.data
        for u in list(me.uv_layers):
            if u.name == "cfx":
                me.uv_layers.remove(u)
        fresh = me.uv_layers.new(name="cfx")
        me.uv_layers.active = fresh
        bpy.ops.object.mode_set(mode="EDIT")
        bpy.ops.mesh.select_all(action="SELECT")
        bpy.ops.uv.smart_project(angle_limit=1.15, island_margin=.002)
        bpy.ops.object.mode_set(mode="OBJECT")
    for i, (mat, k) in enumerate(looks):
        m = bpy.data.materials.new("m")
        m.use_nodes = True
        t = m.node_tree
        p = next(n for n in t.nodes if n.type == "BSDF_PRINCIPLED")
        k.maps = set()

        k.images = {}

        def picture(img, data):
            n = t.nodes.new("ShaderNodeTexImage")
            n.image = img
            if data:
                img.colorspace_settings.name = "Non-Color"
            return n
        color = None
        if keep:
            if "col" in k.link:
                color = picture(k.link["col"].node.image, False)
                k.maps.add("col")
            if "glow" in k.link:
                t.links.new(picture(k.link["glow"].node.image, False).outputs[0], p.inputs["Emission Color"])
                k.maps.add("glow")
            if "alpha" in k.link:
                t.links.new(color.outputs["Alpha"], p.inputs["Alpha"])
                k.maps.add("alpha")
            if k.normal is not None:
                src = k.normal.node
                n = t.nodes.new("ShaderNodeNormalMap")
                n.inputs["Strength"].default_value = src.inputs["Strength"].default_value
                t.links.new(picture(source(src.inputs["Color"], k.normal.path).node.image, True).outputs[0], n.inputs["Color"])
                t.links.new(n.outputs[0], p.inputs["Normal"])
                k.maps.add("normal")
        else:
            made = {}
            if k.whole:
                made["col"] = bake(ob, i, mat, k, "col", "DIFFUSE")
                shiny = bake(ob, i, mat, k, "col", "GLOSSY")
                if sum(average(made["col"])) < .3 * sum(average(shiny)) and sum(average(shiny)) > .1:
                    made["col"], k.v["metallic"] = shiny, 1.
                made["rough"] = bake(ob, i, mat, k, "rough", "ROUGHNESS")
                made["glow"] = bake(ob, i, mat, k, "glow")
                if max(k.mean) < .002:
                    del made["glow"]
            else:
                for key in VARIES:
                    if key in k.link:
                        made[key] = bake(ob, i, mat, k, key)
                if "glow" in made and lamp_only(k) and (k.even or hidden):  # as even as a lamp: one it is
                    del made["glow"], k.link["glow"]
                    k.v["glow"], k.v["glowStrength"] = k.mean, k.v["glowStrength"] / k.top
                for key, s in list(k.link.items()):
                    if key not in VARIES and key != "alphaFlip":
                        img = bake(ob, i, mat, k, key)
                        a = average(img)
                        k.v[key] = tuple(a) if isinstance(k.v[key], tuple) else a[0]
                        lose("a texture on " + key + " (its average is used)", mat.name)
            if k.normal is not None or k.whole or k.bumpy:
                img = bake(ob, i, mat, k, "normal")
                px = np.empty(len(img.pixels), "f4")
                img.pixels.foreach_get(px)
                if np.abs(px.reshape(-1, 4)[:, :2] - .5).max() > .012:
                    n = t.nodes.new("ShaderNodeNormalMap")
                    t.links.new(picture(img, True).outputs[0], n.inputs["Color"])
                    t.links.new(n.outputs[0], p.inputs["Normal"])
                    k.maps.add("normal")
            if "alpha" in made and k.link.get("alphaFlip"):
                px = np.empty(len(made["alpha"].pixels), "f4")
                made["alpha"].pixels.foreach_get(px)
                made["alpha"].pixels.foreach_set(1 - px)
            if "alpha" in made:  # one picture: colour, coverage
                a = np.empty(PIXELS * PIXELS * 4, "f4")
                made["alpha"].pixels.foreach_get(a)
                c = np.empty_like(a)
                both = bpy.data.images.new(mat.name + "-cover", PIXELS, PIXELS, alpha=True)
                both.alpha_mode = "CHANNEL_PACKED"
                if "col" in made:
                    made["col"].pixels.foreach_get(c)
                else:
                    c.reshape(-1, 4)[:, :3] = [12.92 * x if x <= .0031308 else 1.055 * x ** (1 / 2.4) - .055 for x in k.v["col"]]
                c[3::4] = a[0::4]
                both.pixels.foreach_set(c)
                both.pack()
                made["col"] = both
            if "col" in made:
                color = picture(made["col"], False)
                k.maps.add("col")
            if "alpha" in made:
                t.links.new(color.outputs["Alpha"], p.inputs["Alpha"])
                k.maps.add("alpha")
            if "glow" in made:
                t.links.new(picture(made["glow"], False).outputs[0], p.inputs["Emission Color"])
                k.maps.add("glow")
            if "rough" in made or "metallic" in made:  # glTF: green is roughness, blue is metalness
                px = np.ones(PIXELS * PIXELS * 4, "f4")
                for c, key in ((1, "rough"), (2, "metallic")):
                    if key in made:
                        b = np.empty_like(px)
                        made[key].pixels.foreach_get(b)
                        px[c::4] = b[0::4]
                        k.maps.add(key)
                both = bpy.data.images.new(mat.name + "-surface", PIXELS, PIXELS, is_data=True)
                both.pixels.foreach_set(px)
                both.pack()
                n = picture(both, True)
                split = t.nodes.new("ShaderNodeSeparateColor")
                t.links.new(n.outputs[0], split.inputs[0])
                if "rough" in made:
                    t.links.new(split.outputs[1], p.inputs["Roughness"])
                if "metallic" in made:
                    t.links.new(split.outputs[2], p.inputs["Metallic"])
        if color:
            k.images["col"] = color.image
        if "normal" in k.maps:
            k.images["normal"] = next(n for n in t.nodes if n.type == "NORMAL_MAP").inputs["Color"].links[0].from_node.image
        if not keep and "rough" in made:
            k.images["rough"] = made["rough"]
        if color:
            t.links.new(color.outputs[0], p.inputs["Base Color"])
        else:
            p.inputs["Base Color"].default_value = (1, 1, 1, 1)
        # The source holds the plain numbers, where they can be edited; the file holds what the source cannot say.
        if "rough" not in k.maps:
            p.inputs["Roughness"].default_value = 1
        if "metallic" not in k.maps:
            p.inputs["Metallic"].default_value = k.v["metallic"]
        if "alpha" not in k.maps:
            p.inputs["Alpha"].default_value = k.v["alpha"]
        if "glow" not in k.maps:
            p.inputs["Emission Color"].default_value = (*k.v["glow"], 1)
        p.inputs["Emission Strength"].default_value = k.v["glowStrength"] if k.maps & {"glow"} or (max(k.v["glow"]) > 0 and not lamp_only(k)) else 0
        clean.append(m)
        result.append(k)
    while len(ob.data.materials) < len(clean):
        ob.data.materials.append(None)
    for i, m in enumerate(clean):
        m.name = f"/{looks[i][1].id}/"
        ob.material_slots[i].material = m
    return result


mat_lines, mat_known = [], {}


def material(k, title, bare=False):
    """A `val` in the source for this look; equal looks share one."""
    v = dict(k.v)
    if "col" in k.maps:
        v["col"] = (1, 1, 1)
    if "rough" in k.maps:
        v["rough"] = 1.
    base = dict(col=(v["col"], rgb), rough=(v["rough"], num))
    if k.kind == "hair":
        f = dict(base, radial=(v["radial"], num), ior=(v["ior"], num), tilt=(v["tilt"], num), vary=(v["vary"], num))
        if v["melanin"] is not None:
            del f["col"]
            f = dict(melanin=(v["melanin"], num), redness=(v["redness"], num), **f)
        text = "hairMat(" + record("HairMat", f, dict(ior=1.55)) + ")"
    elif lamp_only(k) and "glow" not in k.maps:
        text = f"emit(Emit(rad = {rgb(tuple(x * v['glowStrength'] for x in v['glow']))}{', oneside = true' if k.side else ''}))"
    elif v["through"] > .5:
        text = "glass(" + record("Glass", dict(base, ior=(v["ior"], num), clear=(v["clear"], num)), dict(clear=0)) + ")"
    else:
        if v["through"] > .02:
            lose("partly transmissive surfaces (drawn opaque)", title)
        aniso = v["aniso"] * (1 if v["metallic"] > .02 or "metallic" in k.maps or v["aniso"] > .02 else 0)
        f = dict(base, ior=(max(v["ior"], 1.0001), num), edge=(v["edge"], num), beckmann=(v["beckmann"], lambda b: str(bool(b)).lower()), coat=(v["coat"], num), coatRough=(v["coatRough"], num), coatFacing=(v["coatFacing"], num), sheen=(v["sheen"], num),
                 aniso=(aniso, num), subsurface=(v["sss"], num))
        if v["coat"] < 1e-4:
            del f["coatRough"]
        if v["sheen"] > 1e-4:
            f.update(sheenCol=(v["sheenCol"], rgb), sheenRough=(v["sheenRough"], num))
        if v["sss"] > 1e-4:
            f.update(sssRadius=(v["sssRadius"], rgb), sssScale=(v["sssScale"], num))
        if aniso > 1e-4:
            f.update(anisoRot=(v["anisoRot"] * 2 * math.pi, num))
        if bare and v["metallic"] > .5:  # no mesh file to say that it is metal
            text = "metal(" + record("Metal", {k_: f[k_] for k_ in ("col", "rough", "edge", "beckmann", "aniso")}, dict(edge=1, beckmann=False, aniso=0)) + ")"
        else:
            text = "plastic(" + record("Plastic", f, dict(ior=1.5, edge=1, beckmann=False, coat=0, coatFacing=0, sheen=0, aniso=0, subsurface=0)) + ")"
    if text not in mat_known or not mat_known[text].startswith(name_stem(title)):
        key = (text, name_stem(title))
        if key not in mat_known:
            mat_known[key] = name(title, "m")
            mat_lines.append(f"    val {mat_known[key]} = {text}" + (f" // on {', '.join(sorted(k.maps))}: images in the mesh file" if k.maps else ""))
        return mat_known[key]
    return mat_known[text]


def name_stem(title):
    return re.sub(r"\.\d+$", "", title)


# ---------------------------------------------------------------- objects
def curves_of(data):
    """The animation curves of a data block, in old files and in ones with layered actions."""
    act = data.animation_data.action if data.animation_data else None
    if not act:
        return []
    if getattr(act, "fcurves", None):
        return list(act.fcurves)
    slot = data.animation_data.action_slot
    return [c for l in getattr(act, "layers", []) for st in l.strips for b in st.channelbags if slot and b.slot_handle == slot.handle for c in b.fcurves]


blink = {}  # objects that come and go: whether each is hidden at each frame
if FILM:
    for o in scene.objects:
        for c in curves_of(o):
            if c.data_path in ("hide_render", "hide_viewport"):
                if c.data_path == "hide_render":
                    blink[o.name] = [c.evaluate(f) > .5 for f in range(scene.frame_start, scene.frame_end + 1)]
                c.mute = True
                setattr(o, c.data_path, False)
for o in scene.objects:  # the depsgraph below is the viewport's: show what a render would
    try:
        o.hide_viewport = o.hide_render
        o.hide_set(False)
    except RuntimeError:
        pass
    for m in getattr(o, "modifiers", []):
        m.show_viewport = m.show_render
        if m.type == "SUBSURF":
            m.levels = m.render_levels
        if m.type == "MULTIRES":
            m.levels = m.render_levels


def layers(c):
    yield c
    for x in c.children:
        yield from layers(x)


for c in layers(layer.layer_collection):
    c.hide_viewport = False
    c.collection.hide_viewport = c.collection.hide_render
layer.update()
graph = bpy.context.evaluated_depsgraph_get()

shapes, order, uses, lamps = {}, [], {}, []
furry = []
for o in scene.objects:  # the strands of a render, not those of the viewport
    for ps in getattr(o, "particle_systems", []):
        if ps.settings.type == "HAIR":
            ps.settings.display_step, ps.settings.display_percentage = ps.settings.render_step, 100
            if ps.settings.child_type != "NONE":
                ps.settings.child_percent = ps.settings.rendered_child_count
graph = bpy.context.evaluated_depsgraph_get()
who, sample_of = {}, {}  # a place in the scene, by the identity of what stands there; the shape of each


def ident(inst):
    return (inst.object.original.name, inst.parent.original.name if inst.parent else "", tuple(inst.persistent_id) if inst.is_instance else ())


TEXTLIKE = ("CURVE", "SURFACE", "FONT", "META")
# Text and curves come with their surface as an instance of a mesh; that one is used.
meshed = {i.parent.original.name for i in graph.object_instances if i.is_instance and i.parent and i.object.type == "MESH" and i.parent.type in TEXTLIKE}
for inst in graph.object_instances:
    o = inst.object
    real = o.original
    if (not inst.is_instance and not inst.show_self) or real.hide_render or real.is_holdout:
        continue
    where = inst.matrix_world.copy()
    if o.type == "LIGHT":
        lamps.append((real.name, o.data, where))
        who[id(where)] = ident(inst)
    elif o.type in TEXTLIKE and not inst.is_instance and real.name in meshed:
        continue
    elif o.type in ("MESH", "CURVES", *TEXTLIKE):
        # Instances of one mesh share a file, unless the object's own modifiers or materials set it apart.
        inner = inst.is_instance and o.data.name != getattr(real.data, "name", None) or o.type == "MESH" and real.type != "MESH"  # made by nodes
        worn = [m.original if m else None for m in (o.data.materials if inner else [s.material for s in o.material_slots])]
        key = (real.name if real.modifiers or o.type != "MESH" or inner else "data:" + real.data.name, o.data.name, tuple(m.name if m else "" for m in worn),
               o.data.as_pointer() if inner else 0, real.visible_camera, real.visible_shadow)
        if key not in shapes:
            shapes[key] = dict(title=real.name, kind=o.type, mats=worn, me=None, hidden=not real.visible_camera, words=", nocam = true" * (not real.visible_camera) + ", noshadow = true" * (not real.visible_shadow))
            order.append(key)
            if o.type != "CURVES":
                shapes[key]["me"] = o.data.copy() if inner else bpy.data.meshes.new_from_object(o, preserve_all_data_layers=True, depsgraph=graph)
            else:
                shapes[key]["curves"] = [np.array([p.position for p in o.data.points], "f4").reshape(-1, 3), [len(c.points) for c in o.data.curves],
                                         np.array([p.radius for p in o.data.points], "f4")]
        uses.setdefault(key, []).append((real.name, where))
        who[id(where)] = ident(inst)
        sample_of.setdefault(ident(inst), key)
    elif o.type in ("VOLUME", "POINTCLOUD", "GREASEPENCIL", "GPENCIL"):
        lose(o.type.lower() + " objects", real.name)
    for ps in getattr(real, "particle_systems", []):
        if not inst.is_instance and ps.settings.type == "HAIR" and ps.settings.render_type == "PATH":
            furry.append((o.original.name, ps.name))

def straight(rows, tol):
    """Rows of a track without those that lie on the line between their neighbours: (row numbers, rows)."""
    rows = np.asarray(rows, "f8")
    keep, a = [0], 0
    while a < len(rows) - 1:
        b, step = a + 1, 1
        while a + step < len(rows):  # doubling, then halving: the farthest row the line still serves
            c = a + step
            w = ((np.arange(a, c + 1) - a) / (c - a))[:, None]
            if (np.abs(rows[a] + (rows[c] - rows[a]) * w - rows[a:c + 1]) > tol).any():
                break
            b, step = c, step * 2
        lo, hi = b, min(a + step, len(rows))
        while hi - lo > 1:
            c = (lo + hi) // 2
            w = ((np.arange(a, c + 1) - a) / (c - a))[:, None]
            if (np.abs(rows[a] + (rows[c] - rows[a]) * w - rows[a:c + 1]) > tol).any():
                hi = c
            else:
                lo = c
        keep.append(lo)
        a = lo
    return keep, rows[keep]


# Watch the whole film: where everything stands, and the shape of what bends.
moves, bends, views = {}, {}, []
fps = max(round(scene.render.fps / scene.render.fps_base), 1)
frames = scene.frame_end - scene.frame_start + 1
if FILM:
    for f in range(frames):
        scene.frame_set(scene.frame_start + f)
        graph = bpy.context.evaluated_depsgraph_get()
        seen = set()
        for inst in graph.object_instances:
            o = inst.object
            real = o.original
            if (not inst.is_instance and not inst.show_self) or real.hide_render:
                continue
            i = ident(inst)
            if i not in sample_of and o.type != "LIGHT":
                continue
            gone = (blink.get(real.name) or blink.get(i[1]) or [False] * frames)[f]
            moves.setdefault(i, [None] * frames)[f] = None if gone else inst.matrix_world.copy()
            key = sample_of.get(i)
            if key and key not in seen and o.type == "MESH" and shapes[key]["me"] and (inst.is_instance or real.modifiers or getattr(real.data, "shape_keys", None) or real.type != "MESH"):
                seen.add(key)
                base = shapes[key]["me"]
                if len(o.data.vertices) != len(base.vertices):
                    lose("meshes whose number of points changes (their first shape is used)", real.name)
                    bends[key] = None
                elif bends.get(key, 0) is not None:
                    co = np.empty(len(base.vertices) * 3, "f4")
                    o.data.vertices.foreach_get("co", co)
                    film = bends.setdefault(key, [])
                    film.append(film[-1] if film and np.array_equal(film[-1], co) else co)
            if o.type == "CURVES" and real.modifiers:
                lose("hair that moves by itself (it follows its object)", real.name)
        if scene.camera and scene.camera.type == "CAMERA":
            c = scene.camera.evaluated_get(graph)
            views.append((c.matrix_world.copy(), c.data.lens, c.data.dof.focus_distance if not c.data.dof.focus_object else
                          (c.data.dof.focus_object.evaluated_get(graph).matrix_world.to_translation() - c.matrix_world.to_translation()).dot(-c.matrix_world.col[2].xyz.normalized())))
    for key, film in list(bends.items()):
        size_ = max(shapes[key]["me"].vertices[i].co.length for i in range(len(shapes[key]["me"].vertices))) if film else 0
        if not film or len(film) < frames or max(float(np.abs(x - film[0]).max()) for x in film) <= 1e-5 * size_:
            del bends[key]
    for m in bpy.data.materials:
        if (m.animation_data and m.animation_data.action) or (m.node_tree and m.node_tree.animation_data and m.node_tree.animation_data.action):
            lose("materials that change over time", m.name)
    for l in bpy.data.lights:
        if l.animation_data and l.animation_data.action:
            lose("lamps whose light changes over time", l.name)
    scene.frame_set(scene.frame_start)
play_keys, play_lines, known_tracks = [], [], {}


def track(title, rows, tol, stride):
    """A `val` with the rows as text; None if nothing happens in them. Equal tracks share one."""
    if np.abs(np.asarray(rows) - np.asarray(rows)[0]).max() < 1e-6 or (np.abs(np.asarray(rows) - np.asarray(rows)[0]) <= tol).all():
        return None
    at, kept = straight(rows, tol)
    show = lambda x: ("%.5f" % x).rstrip("0").rstrip(".").replace("-0", "0") if abs(x) < 5e-6 else ("%.5f" % x).rstrip("0").rstrip(".")
    text = "\\n".join(" ".join([show(i / fps)] + [show(x) for x in r]) for i, r in zip(at, kept))
    if text not in known_tracks:
        known_tracks[text] = name(title + " keys")
        play_keys.append(f'    val {known_tracks[text]} = keys("{text}"' + (f", {stride}u32" if stride != 10 else "") + ")")
    return known_tracks[text]


def near_enough(rows):
    """A quarter of a pixel of a full HD picture, where the track comes nearest to the camera."""
    if not views:
        return 0
    return min((Vector(r[:3]) - v[0].to_translation()).length * 36 / v[1] for r, v in zip(rows, views)) / 1920 / 4


def play(titles, title, where, turn=None):
    """The motion of what stood at `where`. For a lamp, `turn` is its first pose: it is turned from there."""
    film = moves.get(who.get(id(where)))
    if not FILM or not film:
        return
    rows, last, euler = [], None, None
    for m in film:
        if m is None:
            rows.append([*rows[-1][:6], 0, 0, 0] if rows else [*where.to_translation(), 0, 0, 0, 0, 0, 0])
            continue
        p, q, s = m.decompose()
        if turn is not None:
            q, s = q @ turn.to_quaternion().inverted(), Vector((1, 1, 1))
        elif pose(m) is None:
            lose("motion that shears", title)
            return
        euler = q.to_euler("XYZ", euler) if euler else q.to_euler("XYZ")
        rows.append([*p, *euler, *s])
    far = max(max(abs(x) for x in r[:3]) for r in rows)
    keys_ = track(title, rows, np.array([max(2e-4, 1e-5 * far, near_enough(rows))] * 3 + [1.5e-3] * 3 + [1e-3] * 3), 10)
    if keys_:
        play_lines.extend(f"      play({t}, {keys_}, t)" for t in titles)


# Particle hair: every strand as a render would grow it, in world space.
for title, system in furry:
    o = bpy.data.objects[title].evaluated_get(graph)
    ps = o.particle_systems[system]
    cfg = ps.settings
    total, steps = len(ps.particles) + len(ps.child_particles), 2 ** cfg.display_step + 1
    first = len(ps.particles) if len(ps.child_particles) and not cfg.use_parent_particles else 0
    cut = []
    for i in range(first, total):
        p = np.array([ps.co_hair(o, particle_no=i, step=s) for s in range(steps)], "f4")
        n = steps
        while n > 1 and not p[n - 1].any():  # strands cut short end in zeros
            n -= 1
        if n > 1 and np.abs(p[:n] - p[0]).max() > 1e-7:
            cut.append(p[:n])
    if not cut:
        continue
    u = np.concatenate([np.linspace(0, 1, len(p)) for p in cut])
    bend = u ** (1 + cfg.shape) if cfg.shape < 0 else 1 - (1 - u) ** (1 / max(1 - cfg.shape, 1e-3)) if cfg.shape > 0 else u
    rad = (cfg.root_radius + (cfg.tip_radius - cfg.root_radius) * bend) * cfg.radius_scale / 2  # Cycles reads these as diameters
    slot = min(cfg.material, max(len(o.material_slots), 1)) - 1
    key = ("fur", title, system)
    shapes[key] = dict(title=title + " " + system, kind="CURVES", mats=[o.material_slots[slot].material.original if o.material_slots and o.material_slots[slot].material else None], me=None,
                       hidden=not o.original.visible_camera, words="", curves=[np.concatenate(cut), [len(p) for p in cut], rad.astype("f4")])
    order.append(key)
    uses[key] = [(title + " " + system, Matrix())]
    if FILM and (title, "", ()) in moves and any(m and m != moves[(title, "", ())][0] for m in moves[(title, "", ())]):
        lose("particle hair on something that moves (it stands still)", title)

# Work in a scene of our own, so that bakes see one object and no lights.
source_world, source_cam = scene.world, scene.camera
render, view = scene.render, scene.view_settings
size = (render.resolution_x * render.resolution_percentage // 100, render.resolution_y * render.resolution_percentage // 100)
settings = getattr(scene, "cycles", None)
old = scene
scene = bpy.data.scenes.new("import")
bpy.context.window.scene = scene
scene.render.engine = "CYCLES"
scene.cycles.samples, scene.cycles.device = 1, "CPU"
scene.view_settings.view_transform = "Standard" if "Standard" in {i.identifier for i in scene.view_settings.bl_rna.properties["view_transform"].enum_items} else "Raw"


def neutral(path):
    """Blender's exporter turns numbers into factors; the ones the source sets must be 1 here."""
    b = path.read_bytes()
    n = struct.unpack("<I", b[12:16])[0]
    j = json.loads(b[20:20 + n])
    for m in j.get("materials", []):
        p = m.setdefault("pbrMetallicRoughness", {})
        p["baseColorFactor"] = [1, 1, 1, p.get("baseColorFactor", [1, 1, 1, 1])[3]]
        p["roughnessFactor"] = 1
        m.pop("extras", None)
    j.get("asset", {}).pop("extras", None)
    for kind in ("nodes", "meshes", "images"):
        for i, x in enumerate(j.get(kind, [])):
            x["name"] = str(i)
    t = json.dumps(j, separators=(",", ":")).encode()
    t += b" " * (-len(t) % 4)
    path.write_bytes(b[:8] + struct.pack("<I", len(b) - n + len(t)) + struct.pack("<I", len(t)) + b[16:20] + t + b[20 + n:])


def detail(ob, places):
    """Sides of the images baked for a mesh: twice its size on the screen where it is largest."""
    if not source_cam or source_cam.type != "CAMERA":
        return BAKE
    eye, corners, most = source_cam.matrix_world.to_translation(), [Vector(c) for c in ob.bound_box], 0
    for m in places:
        p = [m @ c for c in corners]
        lo, hi = Vector(map(min, *p)), Vector(map(max, *p))
        near = (Vector(max(a, min(b, e)) for a, b, e in zip(lo, hi, eye)) - eye).length
        most = max(most, (hi - lo).length / max(near, .25 * (hi - lo).length, 1e-6))
    return int(min(max(2 ** math.ceil(math.log2(max(most * source_cam.data.lens / source_cam.data.sensor_width * size[0] * 2, 1))), 64), BAKE))


def pose(m):
    """pos, rot, scale; None where the matrix also shears."""
    p, q, s = m.decompose()
    if max(abs(a - b) for r, t in zip(Matrix.LocRotScale(p, q, s), m) for a, b in zip(r, t)) > 1e-4 * max(1, max(map(abs, s))):
        return None
    return p, q.to_euler("XYZ"), s


body, twins = [], {}


def film_files(ob, file, film, ks, slots, looks):
    """A mesh that bends: for each material, a file of its points at every frame, and its images beside it."""
    me = ob.data
    me.calc_loop_triangles()
    n = len(me.loop_triangles)
    loops, slot_of, corner = np.empty(n * 3, "i4"), np.empty(n, "i4"), np.empty(len(me.loops), "i4")
    me.loop_triangles.foreach_get("loops", loops)
    me.loop_triangles.foreach_get("material_index", slot_of)
    me.loops.foreach_get("vertex_index", corner)
    uv = np.zeros(len(me.loops) * 2, "f4")
    if me.uv_layers.active:
        me.uv_layers.active.data.foreach_get("uv", uv)
    uv = uv.reshape(-1, 2)
    out = []
    for i in slots:
        k = ks[i]
        ls = loops.reshape(-1, 3)[slot_of == i if len(looks) > 1 else slice(None)].ravel()
        if not len(ls):
            continue
        rows = np.empty(len(ls), [("v", "i4"), ("a", "f4"), ("b", "f4")])
        rows["v"], rows["a"], rows["b"] = corner[ls], uv[ls, 0], 1 - uv[ls, 1]
        points, tri = np.unique(rows, return_inverse=True)
        every = 1
        while (frames - 1) // every + 1 > 2 and len(points) * 12 * ((frames - 1) // every + 1) > 512e6:
            every += 1
        if every > 1:
            lose(f"every frame of a large bending mesh (one in {every} is kept)", ob.name)
        picks = [min(f, frames - 1) for f in range(0, frames - 1 + every, every)]
        shots = [film[f].reshape(-1, 3)[points["v"]] for f in picks]
        box = np.concatenate([np.min([s.min(0) for s in shots], 0), np.max([s.max(0) for s in shots], 0)])
        title = f"{file}{i}" if len(slots) > 1 else file
        with open(OUT / "assets" / (title + ".cfxdeform"), "wb") as f:
            f.write(b"CFXD0001" + struct.pack("<8I6f", 1, 1, len(points), len(tri) // 3, len(shots), fps, every, 0, *box))
            f.write(tri.astype("<u4").tobytes() + np.stack([points["a"], points["b"]], 1).astype("<f4").tobytes())
            for s in shots:
                f.write(s.astype("<f4").tobytes())
        tail = ""
        for what, field in (("col", "tex"), ("normal", "normalMap"), ("rough", "roughMap")):
            if what in k.images:
                img = k.images[what].copy()
                img.file_format = "PNG"
                img.save(filepath=str(OUT / "assets" / f"{title}-{what}.png"))
                tail += f', {field} = "assets/{title}-{what}.png"'
        if k.maps & {"glow", "alpha", "metallic"}:
            lose("glow, coverage and metalness images on bending meshes", looks[i][0].name)
        if not all(p.use_smooth for p in me.polygons) and sum(p.use_smooth for p in me.polygons) * 2 < len(me.polygons):
            tail += ", smooth = false"
        out.append((title + ".cfxdeform?deform=1", material(k, looks[i][0].name, True), tail, i))
    return out


def statement(file, places, parts, words_=""):
    """The mesh, at each of its places."""
    for title, m in places:
        at = pose(m)
        words = [f'"assets/{file}"']
        p, r, s = at
        tail = f"pos = {v3(p)}"
        if max(map(abs, r)) > 1e-6:
            tail += f", rot = {v3(r)}"
        if max(abs(x - 1) for x in s) > 1e-6:
            tail += f", scale = {v3(s)}"
        vals = []
        for i, (part, mat) in enumerate(parts):
            extra = f', part = "{part}"' if part else ""
            vals.append(name(title))
            body.append(f"    val {vals[-1]} = mesh(Mesh(path = {words[0]}, {tail}, mat = {mat}{extra}{words_}))")
        play(vals, title, m)


for key in order:
    d = shapes[key]
    places = uses[key]
    if any(pose(m) is None for _, m in places):  # one file for each sheared copy
        lose("sheared copies (each has its own mesh file)", d["title"]) if len(places) > 1 else None
        groups = [[(t, m)] for t, m in places]
    else:
        groups = [places]
    looks = []
    for m in d["mats"] or [None]:
        if m is None:
            m = bpy.data.materials.get("Default") or bpy.data.materials.new("Default")
        k = look_at(m)
        looks.append((m, k))
    if d["kind"] == "CURVES":
        pts, counts, rad = d["curves"]
        file = name(d["title"], "hair") + ".obj"
        with open(OUT / "assets" / file, "w") as f:
            i = 1
            q = 0
            for n in counts:
                for a, r in zip(pts[q:q + n], rad[q:q + n]):
                    f.write("v %.6f %.6f %.6f %.7f\n" % (*a, r if r > 0 else .001))
                f.write("l " + " ".join(str(i + j) for j in range(n)) + "\n")
                i, q = i + n, q + n
        k = looks[0][1]
        if k.kind != "hair" and k.link:
            lose("textures along strands (their average colour is used)", d["title"])
        k.maps = set()
        statement(file, places, [("", material(k, looks[0][0].name))], d["words"])
        continue
    me = d["me"]
    if not me or not len(me.polygons):
        continue
    for places in groups:
        mesh = me if len(groups) == 1 else me.copy()
        shear = pose(places[0][1]) is None
        ob = bpy.data.objects.new("bake", mesh)
        scene.collection.objects.link(ob)
        bpy.context.view_layer.objects.active = ob
        ob.select_set(True)
        if shear:
            mesh.transform(places[0][1])
            places = [(places[0][0], Matrix())]
        else:
            ob.matrix_world = places[0][1]  # world-space textures
        while len(mesh.materials) < len(looks):
            mesh.materials.append(None)
        for i, (m, k) in enumerate(looks):
            ob.material_slots[i].material = m
            k.id = i
        used = set(np.unique(np.fromiter((p.material_index for p in mesh.polygons), "i4", len(mesh.polygons)))) if len(looks) > 1 else {0}
        uv = mesh.uv_layers.active.name if mesh.uv_layers else ""
        render_uv = next((u.name for u in mesh.uv_layers if u.active_render), uv)
        if render_uv:
            for u in [u.name for u in mesh.uv_layers if u.name != render_uv]:
                if not any(s.node.type for _, k in looks for key, s in k.link.items() if key != "alphaFlip"):
                    mesh.uv_layers.remove(mesh.uv_layers[u])
            mesh.uv_layers.active = mesh.uv_layers[render_uv]
        PIXELS = detail(ob, [m for _, m in places] if not shear else [Matrix()])
        hidden = d["hidden"]
        ks = dress(ob, looks, render_uv, hidden)
        first = next(iter(mesh.uv_layers), None)
        if first and mesh.uv_layers.active.name != first.name:  # the renderer reads the first set only
            for u in [u.name for u in mesh.uv_layers if u.name != mesh.uv_layers.active.name]:
                mesh.uv_layers.remove(mesh.uv_layers[u])
        ob.matrix_world = Matrix()
        for i, k in enumerate(ks):
            if k.side < 0:  # it shines from the back: turn it round
                turn = bmesh.new()
                turn.from_mesh(mesh)
                bmesh.ops.reverse_faces(turn, faces=[f for f in turn.faces if f.material_index == i or len(ks) == 1])
                turn.to_mesh(mesh)
                turn.free()
        file = name(places[0][0], "mesh")
        taken.discard(file.lower())
        if key in bends and not shear:
            parts = film_files(ob, file, bends[key], ks, [i for i in range(len(looks)) if i in used], looks)
            for part_file, mat_, tail_, slot in parts:
                statement(part_file, places, [("", mat_)], d["words"] + tail_)
            scene.collection.objects.unlink(ob)
            bpy.data.objects.remove(ob)
            continue
        bpy.ops.export_scene.gltf(filepath=str(OUT / "assets" / file), export_format="GLB", use_selection=True, export_yup=True, export_apply=False, export_animations=False,
                                  export_skins=False, export_morph=False, export_cameras=False, export_lights=False, export_vertex_color="NONE", export_extras=False,
                                  use_active_scene=True)
        neutral(OUT / "assets" / (file + ".glb"))
        same = twins.setdefault((OUT / "assets" / (file + ".glb")).read_bytes(), file)
        if same != file:  # a copy of an earlier mesh
            (OUT / "assets" / (file + ".glb")).unlink()
            file = same
        parts = [(f"/{i}/" if len(used) > 1 else "", material(k, looks[i][0].name)) for i, k in enumerate(ks) if i in used]
        statement(file + ".glb", places, parts, d["words"])
        scene.collection.objects.unlink(ob)
        bpy.data.objects.remove(ob)

# ---------------------------------------------------------------- lamps
light = []
for title, l, m in lamps:
    p = m.to_translation()
    s = m.to_scale()
    c = Vector(l.color) * l.energy * 2 ** getattr(l, "exposure", 0)
    if getattr(l, "use_temperature", False):
        c = Vector(a * b for a, b in zip(c, l.temperature_color))
    near = 0.
    end = l.node_tree.get_output_node("CYCLES") if l.use_nodes and l.node_tree else None
    e = source(end.inputs[0]) if end else None
    if isinstance(e, Src) and e.node.type == "EMISSION":
        tint, power = Look(), source(e.node.inputs["Strength"], e.path)
        tint.take("glow", e.node.inputs["Color"], e.path)
        if isinstance(power, Src) and power.node.type == "LIGHT_FALLOFF" and power.name == "Quadratic" or power is None or isinstance(power, float):
            near = power.node.inputs["Smooth"].default_value if isinstance(power, Src) else 0.
            w = power.node.inputs["Strength"].default_value if isinstance(power, Src) else e.node.inputs["Strength"].default_value if power is None else power
        else:
            w = 1.
            lose("light shader nodes", title)
        if "glow" in tint.link:
            tint.v["glow"] = (1, 1, 1)
            lose("light shader nodes", title)
        c = Vector(a * b * w for a, b in zip(c, tint.v["glow"]))
    reach = l.cycles.max_bounces if hasattr(l, "cycles") else 1024
    x, y, z = (m.to_3x3().normalized().col[i] for i in range(3))
    if l.type in ("POINT", "SPOT"):
        r = max(l.shadow_soft_size, .001)
        soft = ", soft = true" * getattr(l, "use_soft_falloff", False) + ", unshadowed = true" * (not l.use_shadow)
        soft += f", reach = {reach}u32" * (reach < 1024) + (f", smooth = {num(near)}" if near else "")
        rad, cone = c / (4 * math.pi ** 2 * r * r), ""
        if l.type == "SPOT":
            cone = f", aim = {v3(-z)}, cone = {num(l.spot_size / 2)}, blend = {num(l.spot_blend)}"
        val = name(title, "lamp")
        play([val], title, m, m)
        light.append(f"    val {val} = sphere(Sphere(c = {v3(p)}, r = {num(r)}, lightRad = {rgb(rad)}, nocam = true{soft}{cone}))")
    else:
        if l.type == "SUN":
            half = math.tan(max(l.angle, .002) / 2) * math.sqrt(math.pi) / 2
            far = 500.
            u, v, c0 = x * half * far, y * half * far, p * 0 + z * far
            rad = c / (4 * half * half)
        else:
            w, h = l.size * abs(s.x), (l.size_y if l.shape in ("RECTANGLE", "ELLIPSE") else l.size) * abs(s.y)
            area = w * h
            if l.shape in ("DISK", "ELLIPSE"):  # a rectangle as large
                w, h = w * math.sqrt(math.pi) / 2, h * math.sqrt(math.pi) / 2
                area = w * h
            if l.spread < 3.1:
                lose("the spread of an area light", title)
            u, v, c0 = x * w / 2, y * h / 2 * (1 if x.cross(y).dot(z) > 0 else -1), p  # a mirrored lamp still shines along its -z
            rad = c / (math.pi * area)
        val = name(title, "lamp")
        if l.type == "SUN":  # it turns about the middle of the scene, far away
            film = [x for x in moves.get(who.get(id(m)), []) if x]
            spin = [x.to_quaternion() for x in film]
            moves[who.get(id(m))] = [Matrix.LocRotScale(q @ Vector((0, 0, 500)), q, None) for q in spin]
            play([val], title, m, m)
        else:
            play([val], title, m, m)
        light.append(f"    val {val} = rectLight({v3(c0)}, {v3(u)}, {v3(-v)}, {rgb(rad)}, true, true{'' if l.use_shadow and reach > 1023 and not near else f', false, {str(not l.use_shadow).lower()}, {reach}u32, {num(near)}'})")

# ---------------------------------------------------------------- world
sky = "    sky(Sky(zenith = rgb(0.0f32, 0.0f32, 0.0f32), nadir = rgb(0.0f32, 0.0f32, 0.0f32)))"
if source_world:
    steady = None
    if not source_world.node_tree:
        steady = tuple(source_world.color)
    else:
        o = source_world.node_tree.get_output_node("CYCLES") or source_world.node_tree.get_output_node("ALL")
        if o and source(o.inputs["Volume"]) is not None:
            lose("fog of the world", source_world.name)
        s = source(o.inputs["Surface"]) if o else None
        if s is None:
            steady = (0, 0, 0)
        elif s.node.type == "BACKGROUND" and source(s.node.inputs[0]) is None and source(s.node.inputs[1]) is None:
            steady = tuple(x * s.node.inputs[1].default_value for x in linear(s.node.inputs[0]))
    if steady is not None:
        sky = f"    sky(Sky(zenith = {rgb(steady)}, nadir = {rgb(steady)}))"
    else:  # look at it in every direction
        cam = bpy.data.cameras.new("round")
        cam.type = "PANO"
        cam.panorama_type = "EQUIRECTANGULAR"
        eye = bpy.data.objects.new("round", cam)
        eye.matrix_world = Matrix((Vector((0, -1, 0)), Vector((0, 0, 1)), Vector((-1, 0, 0)))).transposed().to_4x4()  # +X in the middle
        scene.collection.objects.link(eye)
        scene.camera, scene.world = eye, source_world
        r = scene.render
        r.resolution_x, r.resolution_y, r.resolution_percentage = 2048, 1024, 100
        r.film_transparent = False
        scene.cycles.samples, scene.cycles.use_denoising, scene.cycles.use_adaptive_sampling = 16, False, False
        r.image_settings.file_format, r.image_settings.color_depth = "OPEN_EXR", "32"
        r.filepath = str(OUT / "assets" / "world.exr")
        bpy.ops.render.render(write_still=True)
        img = bpy.data.images.load(r.filepath)
        px = np.empty(len(img.pixels), "f4")
        img.pixels.foreach_get(px)
        px = np.maximum(px.reshape(1024, 2048, -1)[::-1, ::-1, :3], 0)  # azimuth runs the other way here
        top = px.max(2)
        with np.errstate(divide="ignore", invalid="ignore"):
            f, e = np.frexp(top)
            k = np.where(top > 1e-32, f * 256 / top, 0)
        raw = np.concatenate([np.clip(px * k[..., None], 0, 255), np.where(top > 1e-32, e + 128, 0)[..., None]], 2).astype("u1")
        (OUT / "assets" / "world.hdr").write_bytes(b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1024 +X 2048\n" + raw.tobytes())
        Path(r.filepath).unlink()
        sky = '    hdri(Hdri("assets/world.hdr"))'

# ---------------------------------------------------------------- camera
eye = "    // The file has no camera.\n    camera(Cam(pos = v3(6.0f32, -6.0f32, 4.0f32), target = v3(0.0f32, 0.0f32, 1.0f32)))"
if source_cam and source_cam.type == "CAMERA":
    c, m = source_cam.data, source_cam.matrix_world
    big = max(size)

    def lens_of(mm):
        if c.sensor_fit == "VERTICAL":
            return 18 / (c.sensor_height / 2 / mm * size[0] / size[1])
        return 18 / (c.sensor_width / 2 / mm * (size[0] / big if c.sensor_fit == "AUTO" else 1))

    def look(m, dist):
        """Place, target and roll of a camera."""
        p, f, up, right = m.to_translation(), -m.col[2].xyz.normalized(), m.col[1].xyz.normalized(), m.col[0].xyz.normalized()
        level = f.cross(Vector((0, 0, 1)))
        level = level.normalized() if level.length > 1e-5 else f.cross(Vector((0, 1, 0))).normalized()
        return p, p + f * max(dist, .01), math.atan2(-right.dot(level.cross(f)), right.dot(level))
    if c.type != "PERSP":
        lose("an orthographic or panoramic camera", source_cam.name)
    unit = big if c.sensor_fit == "AUTO" else size[0] if c.sensor_fit == "HORIZONTAL" else size[1]
    dist = c.dof.focus_distance
    if c.dof.focus_object:
        dist = (c.dof.focus_object.matrix_world.to_translation() - m.to_translation()).dot(-m.col[2].xyz.normalized())
    if views:
        m, _, dist = views[0]
    p, target, roll = look(m, dist)
    lens = lens_of(views[0][1] if views else c.lens)
    fields = dict(pos=(p, v3), target=(target, v3), lens=(lens, num))
    if FILM and old.render.use_motion_blur:
        fields["shutter"] = (min(old.render.motion_blur_shutter, 1), num)
    if c.dof.use_dof:
        fields["fstop"] = (c.dof.aperture_fstop * lens / c.lens, num)
    if abs(roll) > 1e-5:
        fields["roll"] = (roll, num)
    if abs(c.shift_x) + abs(c.shift_y) > 1e-6:
        fields.update(shiftX=(2 * c.shift_x * unit / size[0], num), shiftY=(2 * c.shift_y * unit / size[1], num))
    eye = "    camera(" + record("Cam", fields, {}) + ")"
    if views:
        rows, turn = [], 0
        for m, mm, dist in views:
            p, target, roll = look(m, dist)
            turn = roll + 2 * math.pi * round((turn - roll) / (2 * math.pi))
            rows.append([*p, *target, lens_of(mm), turn])
        path = track(source_cam.name + " path", rows, np.array([2e-4] * 6 + [1e-3, 4e-4]), 9)
        if path:
            same = {k: v for k, v in fields.items() if k not in ("pos", "target", "lens", "roll")}
            play_lines.insert(0, f"      val eye = {path}.at(t)\n      camera(Cam(pos = v3(eye[1u64], eye[2u64], eye[3u64]), target = v3(eye[4u64], eye[5u64], eye[6u64]), lens = eye[7u64], roll = eye[8u64]"
                              + "".join(f", {k} = {f(v)}" for k, (v, f) in same.items()) + "))")

b = settings
bounces = ""
if b:
    bounces = (f"    bounces(Bounces(diffuse = {b.diffuse_bounces}u32, glossy = {b.glossy_bounces}u32, trans = {b.transmission_bounces}u32, "
               f"total = {min(b.max_bounces, 30)}u32, clamp = {num(b.sample_clamp_indirect)}{f', direct = {num(b.sample_clamp_direct)}' if b.sample_clamp_direct else ''}))\n")
grade = {"AgX": "agx", "Filmic": "film", "Standard": "none", "Raw": "none"}.get(view.view_transform, "agx")
if view.view_transform not in ("AgX",):
    lose("the colour view " + view.view_transform, "use --grade " + grade)
if not FILM and (any(o.animation_data and o.animation_data.action for o in old.objects) or any(m.type == "ARMATURE" for o in old.objects for m in getattr(o, "modifiers", []))):
    lose("animation (this is one frame; --animate brings the film)", f"frame {old.frame_current}")
flags = f"--w {size[0]} --h {size[1]} --grade {grade}" + (f" --frames {frames} --fps {fps}" if FILM else "") + (f" --exposure {2 ** view.exposure:.4g}" if abs(view.exposure) > 1e-4 else "")
notes = [f"{what}: {', '.join(w[:6])}" + (f" and {len(w) - 6} more" if len(w) > 6 else "") for what, w in lost.items()]
film_text = ""
if FILM:
    film_text = "\n\n    // Motion: time, position, rotation, scale in each row (straight lines between them)\n" + "\n".join(play_keys) + f"\n    animate({frames}u32, {fps}u32) {{ _, t ->\n" + "\n".join(play_lines or ["      // What moves is in the mesh files."]) + "\n    }"
pkg = re.sub(r"[^a-z0-9_]+", "_", OUT.name.lower()).strip("_") or "scene"
pkg = pkg if pkg[0].isalpha() else "scene_" + pkg
text = f"""package {pkg}
import std.*
import cleverfx.*

// Imported from {re.sub(r'[^ -~]', '?', Path(bpy.data.filepath).name)}. Render it as Blender would frame it:
//   cleverfx render . {"" if FILM else "--frames 1 "}--spp {64 if FILM else 256} {flags} --out {"film.mp4" if FILM else "still.png"}
"""
text += "".join(f"// Not carried over: {n}\n" for n in notes)
text += f"""
fun main(io: Io): U8 {{
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {{
{eye}
{bounces}{sky}

    // Lamps
""" + "\n".join(light) + "\n\n    // Materials\n" + "\n".join(mat_lines) + "\n\n    // Objects\n" + "\n".join(body) + film_text + "\n  }\n}\n"
(OUT / "src" / "main.clvr").write_text(text)
(OUT / "clever.toml").write_text(f'[package]\nname = "{pkg}"\n\n[deps]\ncleverfx = {{ path = "{DEP}" }}\n')
print("IMPORT", json.dumps(dict(objects=len(body), meshes=len(order), materials=len(mat_lines), lamps=len(light), flags=flags, lost=notes)))
