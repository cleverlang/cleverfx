#!/usr/bin/env python3
"""Live renderer: glTF cutouts, blending, emission, smoke, dust, caustics, cloth, 2D layers
and simulation takes, against values known in advance.

Four cards stand in a uniform sky of radiance 1, so a hole shows exactly 1, a black card of
opacity 0.4 shows 0.6 plus a little gloss, and an emitter shows its own radiance. A 2 m cube of
smoke in the same sky passes exp(-2 s) of it when it only absorbs, and hides when it only scatters.
A slab of index 1 between a lamp and the floor bends nothing, so the photons through it must light the
floor exactly as the lamp alone does: albedo / pi * radiance * area / height^2.
Usage: python3 tools/test_live.py   (needs out/ from tools/build.sh)
"""
import json, math, os, struct, subprocess, sys, tempfile, zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def png(w, h, pixel):
    raw = b"".join(b"\0" + bytes(v for x in range(w) for v in pixel(x, y)) for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


def cards():
    blob, views = b"", []

    def add(data):
        nonlocal blob
        blob += b"\0" * (-len(blob) % 4)
        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data)})
        blob += data
        return len(views) - 1

    add(struct.pack("<12f", -.5, 0, 0, .5, 0, 0, .5, 1, 0, -.5, 1, 0))
    add(struct.pack("<12f", *[0, 0, 1] * 4))
    add(struct.pack("<8f", 0, 1, 1, 1, 1, 0, 0, 0))
    add(struct.pack("<6H", 0, 1, 2, 0, 2, 3))
    images = [add(png(64, 64, lambda x, y: (0, 0, 0, 255 if x < 32 else 0))),   # left half covered
              add(png(64, 64, lambda x, y: (0, 0, 0, x * 255 // 63))),            # fades in to the right
              add(png(64, 64, lambda x, y: (255, 0, 0, 255) if y < 32 else (0, 0, 255, 255)))]
    black = {"metallicFactor": 0, "roughnessFactor": 1, "baseColorFactor": [0, 0, 0, 1]}
    tex = lambda i: {"metallicFactor": 0, "roughnessFactor": 1, "baseColorTexture": {"index": i}}
    materials = [{"name": "mask", "alphaMode": "MASK", "pbrMetallicRoughness": tex(0)},
                 {"name": "fade", "alphaMode": "BLEND", "pbrMetallicRoughness": tex(1)},
                 {"name": "half", "alphaMode": "BLEND", "pbrMetallicRoughness": black | {"baseColorFactor": [0, 0, 0, .4]}},
                 {"name": "glow", "emissiveFactor": [1, 1, 1], "emissiveTexture": {"index": 2}, "pbrMetallicRoughness": black,
                  "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 3}}}]
    doc = {"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1, 2, 3]}],
           "nodes": [{"mesh": i, "translation": [1.2 * i - 1.8, 0, 0]} for i in range(4)],
           "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3, "material": i}]} for i in range(4)],
           "materials": materials, "textures": [{"source": i} for i in range(3)],
           "images": [{"bufferView": v, "mimeType": "image/png"} for v in images],
           "accessors": [{"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3"}, {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC3"},
                         {"bufferView": 2, "componentType": 5126, "count": 4, "type": "VEC2"}, {"bufferView": 3, "componentType": 5123, "count": 6, "type": "SCALAR"}],
           "bufferViews": views, "buffers": [{"byteLength": len(blob) + -len(blob) % 4}]}
    text = json.dumps(doc).encode()
    text += b" " * (-len(text) % 4)
    blob += b"\0" * (-len(blob) % 4)
    return struct.pack("<4sIIII", b"glTF", 2, 28 + len(text) + len(blob), len(text), 0x4E4F534A) + text + struct.pack("<II", len(blob), 0x004E4942) + blob


SCENE = """sky zenith 1 1 1 nadir 1 1 1
bounces diffuse 2 glossy 2 transmission 2 total 4 clamp 0 rr 0
camera pos 0 -20 0.5 target 0 0 0.5 lens 142.857 fstop 0 focus 0 0 0.5
material m plastic col 1 1 1 rough 1 ior 1.5
mesh path "cards.glb" pos 0 0 0 rot 0 0 0 scale 1 1 1 mat m
"""
SMOKE = """sky zenith 1 1 1 nadir 1 1 1
bounces diffuse 4 glossy 4 transmission 31 total 31 clamp 0 rr 31
camera pos 0 -20 0 target 0 0 0 lens 180 fstop 0 focus 0 0 0
material m plastic col 1 1 1 rough 1 ior 1.5
sphere c 0 60 0 r 0.01 mat m
volume path "cube.cfxvol" density 1 albedo {0} {0} {0} g 0.6 ms 0 pos 0 0 0 start 0 speed 1
"""


def smoke_cube(n=64):  # two frames, one second apart, of extinction 0.8 and 1.6 per metre
    frame = lambda s: struct.pack("<e", s) * n ** 3
    return struct.pack("<8s8I6f", b"CFXV0001", 1, 5, n, n, n, 2, 1, 1, -1, -1, -1, 1, 1, 1) + frame(.8) + frame(1.6)


BODIES = """sky zenith 1 1 1 nadir 1 1 1
bounces diffuse 4 glossy 4 transmission 4 total 8 clamp 0 rr 8
camera pos 1 -23 2 target 1 -3 2 lens 180 fstop 0 focus 1 -3 2
material m lambert col 1 1 1
mesh path "box" pos 0 0 0 rot 0 0 0 scale 1 1 1 mat m nosmooth
take path "two.cfxtake" geometry "box" prim 0 start 1 speed 0.5 up y
"""


DUST = """sky zenith 1 1 1 nadir 1 1 1
bounces diffuse 4 glossy 4 transmission 31 total 31 clamp 0 rr 31
camera pos 0 -20 1 target 0 0 1 lens 180 fstop 0 focus 0 0 1
material m plastic col 1 1 1 rough 1 ior 1.5
sphere c 0 60 0 r 0.01 mat m
dustpuffs density 1 albedo {0} {0} {0} g 0.6 res 64
dustpuff pos 0 0 0 time 1 radius 1 density 2
overlay panel x 0 y 0 w 0.25 h 0.25 color 1 0 0 alpha 1 radius 0
"""
CLOTH = """sky zenith 1 1 1 nadir 1 1 1
bounces diffuse 2 glossy 2 transmission 2 total 4 clamp 0 rr 8
camera pos 0 -20 0 target 0 0 0 lens 180 fstop 0 focus 0 0 0
material m lambert col 0 0 0
mesh path "flag.cfxdeform?deform=1" pos 0 0 0 rot 0 0 0 scale 1 1 1 mat m
#@canvas2d {}
#@picture quad.png
#@canvas2d {}
overlay text text "I" x 0.5 y 0.02 size 540 weight bold color 1 0 1 align center shadow 0
"""


def flag():  # a 4 m square that rises 4 m in the second between its two frames, from below the centre to above it
    square = [(-2, 0, -4), (2, 0, -4), (2, 0, 0), (-2, 0, 0)]
    frame = lambda up: b"".join(struct.pack("<3f", x, y, z - 2 + up) for x, y, z in square)
    return struct.pack("<8s8I6f", b"CFXD0001", 1, 1, 4, 2, 2, 1, 1, 0, -2, 0, -6, 2, 0, 2) + struct.pack("<6I", 0, 1, 2, 0, 2, 3) + struct.pack("<8f", 0, 0, 1, 0, 1, 1, 0, 1) + frame(0) + frame(4)


def canvas_rect():  # a green rectangle over the left 100 units of the artboard, whose left edge is 420 units outside a square picture
    return struct.pack(">I12fI2f", 1, 0, 0, 520, 1080, 470, 540, 50, 540, 0, 0, 0, 0, 0xff00ff00, 0, 0).hex()


def canvas_picture():  # a file 100 units wide at the artboard's right, as high as its shape says
    return struct.pack(">I12fI2f", 6, 1300, 900, 1500, 900, 1300, 900, 200, 0, 0, 0, 0, 0, 0xffffffff, 0, 0).hex()


def quad():  # 2 x 1 texels: opaque red, and white that is not there
    chunk = lambda tag, body: struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 1, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes([0, 255, 0, 0, 255, 255, 255, 255, 0]))) + chunk(b"IEND", b"")


PANEL = """sky zenith 1 1 1 nadir 1 1 1
bounces diffuse 2 glossy 2 transmission 2 total 4 clamp 0 rr 8
camera pos 0 -20 0 target 0 0 0 lens 180 fstop 0 focus 0 0 0
material mirror metal col 1 1 1 rough 0
material lamp lambert col 0 0 0
sphere c 9 40 0 r 1 mat mirror
sphere c -9 40 0 r 1 mat mirror
box lo -4 0 -4 hi 4 1 4 mat mirror
sphere c 3 40 5 r 1 mat mirror
rect c 0 -30 0 u 20 0 0 v 0 0 20 mat lamp light rad 5 5 5 oneside nocam
"""


LAMP = """sky zenith 0 0 0 nadir 0 0 0
bounces diffuse 2 glossy 8 transmission 8 total 12 clamp 0 rr 31
camera pos 0 -0.5 0.8 target 0 0 0 lens 60 fstop 0 focus 0 0 0
material floor lambert col 0.5 0.5 0.5
material glass glass col 1 1 1 rough 0 ior 1 absorb 0 0 0 abbe 20
material lamp emit emit 2500 2500 2500
box lo -3 -3 -0.1 hi 3 3 0 mat floor
rect c 0 0 2 u 0 0.02 0 v 0.02 0 0 mat lamp light rad 2500 2500 2500 nocam oneside caustics
"""


# A lamp ten times over the clamp, seen through red glass with and without dispersion.
STAINED = """sky zenith 0 0 0 nadir 0 0 0
bounces diffuse 2 glossy 8 transmission 8 total 12 clamp 10 rr 31
camera pos 0 -20 0 target 0 0 0 lens 180 fstop 0 focus 0 0 0
material glass glass col 1 1 1 rough 0 ior 1.5 absorb 0.1 2 3 abbe {0}
material lamp emit emit 100 100 100
box lo -4 0 -4 hi 4 1 4 mat glass
box lo -4 4 -4 hi 4 5 4 mat lamp
"""


HAIR = """{sky}
bounces diffuse 8 glossy 8 transmission 8 total 8 clamp 0 rr 31
camera pos 0 -20 0 target 0 0 0 lens 180 fstop 0 focus 0 0 0
material hair hair col {col} rough 0.3 radial 0.4
mesh path "{d}/strand.obj" mat hair
"""
BUMP = """sky zenith 1 1 1 nadir 0 0 0
camera pos 0 -20 0 target 0 0 0 lens 180 fstop 0 focus 0 0 0
material bent metal col 1 1 1 rough 0 normalmap "{d}/up.png"
mesh path "{d}/wall.obj" mat bent
"""
WALL = "v -3 0 -3\nv 3 0 -3\nv 3 0 3\nv -3 0 3\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\nvn 0 -1 0\nf 1/1/1 2/2/1 3/3/1 4/4/1\n"


def two_bodies():
    """Y up, 1 frame a second. Body 0 goes from the origin to (2, 4, 6) and turns 90 degrees about Y; body 1 is hidden."""
    pose = lambda p, q, show: struct.pack("<11fI", *p, *q, 0, 0, 0, 1, show)
    half = (.5, .25, .125)
    body = lambda i: struct.pack("<4I3fI", i, 0, 0, 0, *half, 0x808080ff)
    still, turned = (0, 0, 0, 1), (0, math.sqrt(.5), 0, math.sqrt(.5))
    return (struct.pack("<8s8IQ16x", b"CFXT0001", 1, 1, 2, 2, 1, 1, 48, 0, 0) + body(0) + body(1)
            + pose((0, 0, 0), still, 1) + pose((1, -.9, 3), still, 0) + pose((2, 4, 6), turned, 1) + pose((1, -.9, 3), still, 0))


W, H = 504, 120  # 5 m across at the cards: 100 pixels a metre


def main(setter):
    with tempfile.TemporaryDirectory(dir=ROOT / "out") as tmp:
        d = Path(tmp).resolve()
        (d / "cards.glb").write_bytes(cards())
        (d / "scene.cfx").write_text(SCENE)
        ask = [{"op": "load", "scene": str(d / "scene.cfx")},
               {"op": "render", "out": str(d / "a.png"), "linear": str(d / "a.pfm"), "w": W, "h": H, "spp": 256, "denoise": False}]
        (d / "cube.cfxvol").write_bytes(smoke_cube())
        for name, albedo in ("absorb", 0), ("scatter", 1):
            (d / f"{name}.cfx").write_text(SMOKE.format(albedo))
            ask.append({"op": "load", "scene": str(d / f"{name}.cfx")})
            ask += [{"op": "render", "out": str(d / "a.png"), "linear": str(d / f"{name}{t}.pfm"), "w": 64, "h": 64, "spp": 1024, "denoise": False, "time": t} for t in (0, .5)]
        (d / "two.cfxtake").write_bytes(two_bodies())
        (d / "bodies.cfx").write_text(BODIES)
        ask += [{"op": "load", "scene": str(d / "bodies.cfx")},  # halfway: 1 s of delay, then half speed
                {"op": "render", "out": str(d / "a.png"), "linear": str(d / "bodies.pfm"), "w": 64, "h": 64, "spp": 256, "denoise": False, "time": 2},
                {"op": "objects"}]
        for name, text, spp, times in (("dark", DUST.format(0), 256, (.5, 2)), ("white", DUST.format(1), 256, (2,)), ("lamp", LAMP, 1024, (0,)),
                                       ("slab", LAMP + "box lo -2 -2 0.9 hi 2 2 1.1 mat glass\n", 1024, (0,)),
                                       ("clear", (LAMP + "box lo -2 -2 0.9 hi 2 2 1.1 mat glass\n").replace(" abbe 20", ""), 1024, (0,))):
            (d / f"{name}.cfx").write_text(text)
            ask.append({"op": "load", "scene": str(d / f"{name}.cfx")})
            ask += [{"op": "render", "out": str(d / f"{name}{t}.png"), "linear": str(d / f"{name}{t}.pfm"), "w": 64, "h": 64, "spp": spp, "denoise": False, "time": t} for t in times]
        for name, abbe in ("red", 0), ("reddisp", 20):
            (d / f"{name}.cfx").write_text(STAINED.format(abbe))
            ask += [{"op": "load", "scene": str(d / f"{name}.cfx")}, {"op": "render", "out": str(d / "a.png"), "linear": str(d / f"{name}.pfm"), "w": 64, "h": 64, "spp": 1024, "denoise": False}]
        ask += [{"op": "load", "scene": str(d / "slab.cfx")}, {"op": "render", "out": str(d / "a.png"), "linear": str(d / "many.pfm"), "w": 64, "h": 64, "spp": 256, "photons": 4, "denoise": False}]
        (d / "flag.cfxdeform").write_bytes(flag())
        (d / "quad.png").write_bytes(quad())
        (d / "cloth.cfx").write_text(CLOTH.format(canvas_rect(), canvas_picture()))
        ask.append({"op": "load", "scene": str(d / "cloth.cfx")})
        ask += [{"op": "render", "out": str(d / f"cloth{t}.png"), "linear": str(d / f"cloth{t}.pfm"), "w": 64, "h": 64, "spp": 64, "denoise": False, "time": t} for t in (.25, .75)]
        (d / "panel.cfx").write_text(PANEL)
        ask += [{"op": "load", "scene": str(d / "panel.cfx")}, {"op": "objects"}, {"op": "render", "out": str(d / "panel.png"), "linear": str(d / "panel.pfm"), "w": 64, "h": 64, "spp": 16, "denoise": False},
                {"op": "animate", "to": 0, "w": 64, "h": 64, "spp": 4, "grade": "film", "temporal": 0.5, "stills": [{"frame": 0, "out": str(d / "still.ppm"), "linear": str(d / "still.pfm")}]}]
        # One thick strand in a sky of 1: clear hair vanishes, and tinted hair looks the same whether its
        # light is found by scattering (a plain sky) or also by sampling the sky (a picture of it).
        (d / "strand.obj").write_text("".join(f"v {x} 0 0 0.6\n" for x in range(-6, 7)) + "l " + " ".join(map(str, range(1, 14))) + "\n")
        (d / "one.hdr").write_bytes(b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 4\n" + bytes((128, 128, 128, 129)) * 8)
        (d / "wall.obj").write_text(WALL)
        (d / "up.png").write_bytes(png(2, 2, lambda x, y: (128, 191, 238, 255)))
        plain = "sky zenith 1 1 1 nadir 1 1 1"
        for name, text in (("hairclear", HAIR.format(d=d, sky=plain, col="1 1 1")), ("hairplain", HAIR.format(d=d, sky=plain, col="0.3 0.3 0.3")),
                           ("hairpicture", HAIR.format(d=d, sky=f'hdri path "{d}/one.hdr" strength 1', col="0.3 0.3 0.3")), ("bump", BUMP.format(d=d))):
            (d / f"{name}.cfx").write_text(text)
            ask += [{"op": "load", "scene": str(d / f"{name}.cfx")}, {"op": "render", "out": str(d / "a.png"), "linear": str(d / f"{name}.pfm"), "w": 64, "h": 64, "spp": 1024, "denoise": False}]
        # The middle of a 64 x 64 picture, as a picture whose sides are not whole tiles.
        for name, w, h, lens in ("whole", 64, 64, 64), ("part", 60, 62, 68.26667):
            (d / f"{name}.cfx").write_text(LAMP.replace("lens 60", f"lens {lens}") + "sphere c 0.05 0.02 0.05 r 0.05 mat floor\n")
            ask += [{"op": "load", "scene": str(d / f"{name}.cfx")}, {"op": "render", "out": str(d / f"{name}.png"), "linear": str(d / f"{name}.pfm"), "w": w, "h": h, "spp": 1024, "denoise": True}]
        run = subprocess.run([ROOT / "cleverfx", "live"], input="\n".join(map(json.dumps, ask)) + "\n", capture_output=True, text=True, cwd=ROOT, timeout=120, env=dict(os.environ, CLEVERFX_TEXT=setter))
        replies = [json.loads(x) for x in run.stdout.splitlines() if x.strip()]
        assert len(replies) == len(ask) and all(r["ok"] for r in replies), (replies, run.stderr[-800:])
        assert "not_rendered" not in json.dumps(replies), replies
        head, size, _, data = (d / "a.pfm").read_bytes().split(b"\n", 3)
        px = struct.unpack(f"<{W * H * 3}f", data)

        def centre(name, r=10, k=0):
            v = struct.unpack("<12288f", (d / name).read_bytes().split(b"\n", 3)[3])
            return [sum(v[(j * 64 + i) * 3 + k] for j in range(32 - r, 32 + r) for i in range(32 - r, 32 + r)) / (4 * r * r)]
        cubes = {k: centre(k + ".pfm") for k in ("absorb0", "absorb0.5", "scatter0", "scatter0.5")}
        bodies = centre("bodies.pfm", 3)
        dust = {k: centre(k + ".pfm") for k in ("dark0.5", "dark2", "white2")}
        floor = {k: centre(k + ".pfm", 16) for k in ("lamp0", "slab0", "clear0")} | {"many": centre("many.pfm", 16)}
        red = {k: [centre(k + ".pfm", 16, c)[0] for c in range(3)] for k in ("red", "reddisp")}
        cloth = {k: centre(k + ".pfm", 4) for k in ("cloth0.25", "cloth0.75")}
        shown = zlib.decompressobj().decompress((d / "cloth0.25.png").read_bytes().split(b"IDAT", 1)[1])
        undo = lambda y: [[sum(shown[y * 193 + 1 + k: y * 193 + 1 + k + 3 * (x + 1): 3]) & 255 for k in range(3)] for x in range(64)]  # each pixel is stored less its left neighbour
        left, picture, letter = undo(30)[0], undo(7), undo(48)
        panel, still = centre("panel.pfm", 4), (d / "still.ppm").read_bytes()
        hair = {k: centre(k + ".pfm", 3) for k in ("hairclear", "hairplain", "hairpicture", "bump")}
        whole, part = (struct.unpack(f"<{n * 3}f", (d / f"{k}.pfm").read_bytes().split(b"\n", 3)[3])[::3] for k, n in (("whole", 64 * 64), ("part", 60 * 62)))
        apart = sum(abs(part[y * 60 + x] - whole[(y + 1) * 64 + x + 2]) for y in range(62) for x in range(60)) / sum(part)
        idat = (d / "white2.png").read_bytes().split(b"IDAT", 1)[1]
        rows = zlib.decompressobj().decompress(idat)
        corner = list(rows[60 * (1 + 64 * 3) + 1:][:3])  # the first pixel of a row near the bottom

    def at(x, z, r=3):  # metres along the row of cards and up from their feet
        cx, cy = round(W / 2 + x * 100), round(H / 2 + (z - .5) * 100)
        s = [px[(j * W + i) * 3 + k] for j in range(cy - r, cy + r + 1) for i in range(cx - r, cx + r + 1) for k in range(3)]
        return [sum(s[k::3]) / len(s[k::3]) for k in range(3)]

    failed = []

    def check(name, got, lo, hi):
        ok = all(a <= v <= b for v, a, b in zip(got, lo, hi))
        print("PASS" if ok else "FAIL", name, [round(v, 4) for v in got])
        if not ok:
            failed.append(name)

    grey = lambda v: [v] * 3
    check("sky", at(-1.2, .5), grey(.999), grey(1.001))
    check("cutout: hole", at(-1.55, .5), grey(.999), grey(1.001))
    check("cutout: covered", at(-2.05, .5), grey(0), grey(.08))
    check("blend: a quarter covered", at(-.85, .5), grey(.72), grey(.80))
    check("blend: three quarters covered", at(-.35, .5), grey(.22), grey(.32))
    check("blend: factor 0.4", at(.6, .5), grey(.58), grey(.65))
    check("emission: top row red", at(1.8, .75), [2.95, 0, 0], [3.1, .1, .1])
    check("emission: bottom row blue", at(1.8, .25), [0, 0, 2.95], [.1, .1, 3.1])
    check("smoke: absorbs exp(-1.6)", cubes["absorb0"], [.200], [.207])
    check("smoke: halfway to the next frame, exp(-2.4)", cubes["absorb0.5"], [.0895], [.094])
    check("smoke: white smoke in a white sky is invisible", cubes["scatter0"], [.9999], [1.0001])
    check("smoke: the same, denser", cubes["scatter0.5"], [.9999], [1.0001])
    body, c = next(r for r in replies if "objects" in r and isinstance(r["objects"], list))["objects"][0], (.5 + .125) * math.sqrt(.5)
    check("take: a body halfway through its move", body["lo"] + body["hi"], [.999 - c, -3.001 - c, 1.749] + [.999 + c, -3.001 + c, 2.249], [1.001 - c, -2.999 - c, 1.751] + [1.001 + c, -2.999 + c, 2.251])
    check("take: its colour, and the hidden body in front is not drawn", bodies, [.2150], [.2168])
    check("dust: nothing before the impact", dust["dark0.5"], [.9999], [1.0001])
    check("dust: black dust darkens the sky a second after it", dust["dark2"], [.02], [.6])
    check("dust: white dust in a white sky is invisible", dust["white2"], [.9999], [1.0001])
    known = .5 / math.pi * 2500 * .04 ** 2 / 4
    check("caustics: a lamp on the floor", floor["lamp0"], [known * .985], [known * 1.005])
    near = lambda v, by: ([v[0] * (1 - by)], [v[0] * (1 + by)])
    check("caustics: the same light, carried by photons through glass", floor["clear0"], *near(floor["lamp0"], .01))
    check("caustics: the same, one wavelength a photon", floor["slab0"], *near(floor["lamp0"], .02))
    check("caustics: the same, four photons a sample", floor["many"], *near(floor["lamp0"], .02))
    check("dispersion keeps the colour of a clamped lamp", red["reddisp"], [v * .97 for v in red["red"]], [v * 1.03 for v in red["red"]])
    check("cloth: a quarter of the way up, below the centre", cloth["cloth0.25"], [.9999], [1.0001])
    check("cloth: three quarters, in front of it", cloth["cloth0.75"], [0], [.0001])
    check("hair: a clear strand in a white sky is invisible", hair["hairclear"], [.9995], [1.0005])
    check("hair: a tinted one is not", hair["hairplain"], [.02], [.95])
    check("hair: the same light from a sampled sky", hair["hairpicture"], *near(hair["hairplain"], .01))
    check("a normal map's green looks up", hair["bump"], [.9], [1.001])
    check("a picture of any size: 60 x 62 is the middle of 64 x 64", [apart], [0], [.01])
    check("canvas2d: a green bar on the left", left, [0, 250, 0], [5, 255, 5])
    check("canvas2d: a picture file, its opaque half", picture[53], [250, 0, 0], [255, 5, 5])
    check("canvas2d: its transparent half shows the sky", picture[61], picture[45], picture[45])
    check(f"overlay: a letter ({setter})", letter[32], [240, 0, 240], [255, 10, 255])
    check("overlay: only the black cloth beside it", letter[44], [0, 0, 0], [2, 2, 2])
    listed = [r["objects"] for r in replies if isinstance(r.get("objects"), list)][-1]
    check("objects keep the order of the text, meshes or not", [(o["lo"][0] + o["hi"][0]) / 2 for o in listed], [8.99, -9.01, -.01, 2.99, -.01], [9.01, -8.99, .01, 3.01, .01])
    check("a hidden panel has no back in a mirror", panel, [.999], [1.001])
    check("stills beside a film", [len(still)], [64 * 64 * 3 + 13], [64 * 64 * 3 + 13])
    check("overlay: a red panel in the corner", corner, [250, 0, 0], [255, 5, 5])
    return 1 if failed else 0


def strands():
    """An export keeps hair in a compact file. It must draw what the text draws, and a broken file must be refused."""
    cli = ROOT / "out/cleverfx-cli"
    if not cli.exists():
        print("skipped: the strand file, which needs out/cleverfx-cli")
        return 0
    text = "# CleverFX strands\n"
    rows, last = [], 0
    for i in range(400):  # uneven strands, some left of zero
        n = 2 + i % 5
        text += "".join(f"v {(i % 20 - 9.7) * .3:.7f} {i % 7 * .05:.7f} {(i // 20 - 10 + k * .7) * .3:.7f} 0.0{4 - k % 3}00000\n" for k in range(n))
        rows.append("l " + " ".join(str(last + k + 1) for k in range(n)) + "\n")
        last += n
    text += "".join(rows)
    with tempfile.TemporaryDirectory() as t:
        d = Path(t).resolve()
        scene = HAIR.format(d=d, sky="sky zenith 1 1 1 nadir 0.2 0.3 0.4", col="0.6 0.4 0.3")
        (d / "strand.obj").write_text(text)
        (d / "text.cfx").write_text(scene)
        (d / "raw.cfx").write_text(scene.replace(f"{d}/strand.obj", "@cleverfx-obj/1.obj") + "#@cleverfx-obj 1\n" + "".join(f"#|{x}\n" for x in text.splitlines()) + "#@cleverfx-end\n")
        subprocess.run([cli, "prepare", d / "raw.cfx", d / "out", "--asset-dir", d], check=True, env=dict(os.environ, CLEVER_ROOT="/"))
        whole = (d / "out/geometry/1.strands").read_bytes()
        broken = {"cut": whole[:-5], "head": whole[:20], "bit": whole[:900] + bytes([whole[900] ^ 4]) + whole[901:], "version": whole[:8] + b"\2" + whole[9:]}
        shot = {"op": "render", "out": str(d / "a.png"), "w": 64, "h": 64, "spp": 16, "denoise": False}
        ask = [{"op": "load", "scene": str(d / "text.cfx")}, shot | {"linear": str(d / "text.pfm")}, {"op": "load", "scene": str(d / "out/scene.cfx")}, shot | {"linear": str(d / "file.pfm")}]
        for name, data in broken.items():
            (d / f"{name}.strands").write_bytes(data)
            (d / f"{name}.cfx").write_text(scene.replace("strand.obj", f"{name}.strands"))
            ask.append({"op": "load", "scene": str(d / f"{name}.cfx")})
        ask.append(shot | {"linear": str(d / "after.pfm")})
        run = subprocess.run([ROOT / "cleverfx", "live"], input="\n".join(map(json.dumps, ask)) + "\n", capture_output=True, text=True, cwd=ROOT, timeout=120)
        replies = [json.loads(x) for x in run.stdout.splitlines() if x.strip()]
        assert len(replies) == len(ask), (replies, run.stderr[-800:])
        pixels = [(d / f"{n}.pfm").read_bytes() for n in ("text", "file", "after")]
    refused = [r.get("error", "") for r in replies[4:-1]]
    checks = {"strands: the file draws exactly what the text draws": all(r["ok"] for r in replies[:4]) and pixels[0] == pixels[1] and len(set(pixels[0])) > 50,
              "strands: a cut-off, damaged or newer file is refused": all("strand file" in e for e in refused),
              "strands: the scene before it stays open": replies[-1]["ok"] and pixels[2] == pixels[1]}
    for name, ok in checks.items():
        print("PASS" if ok else "FAIL", name, "" if ok else refused)
    return 0 if all(checks.values()) else 1


sys.exit(max([strands()] + [main(text) for text in (["platform", "portable"] if sys.platform == "darwin" else ["portable"])]))
