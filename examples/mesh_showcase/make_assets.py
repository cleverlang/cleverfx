#!/usr/bin/env python3
"""Generate the mesh showcase and a repeatable indexed-BLAS throughput scene."""
from pathlib import Path
import json
import math
import struct
import zlib

ASSETS = Path(__file__).resolve().parent / "assets"


def unit(v):
    length = math.sqrt(sum(x * x for x in v))
    return tuple(x / length for x in v)


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def trefoil(path, rings=384, sides=128):
    vertices = []
    for i in range(rings + 1):
        t = math.tau * (i % rings) / rings
        center = (0.4 * (math.sin(t) + 2 * math.sin(2*t)), -0.35 * math.sin(3*t),
                  0.4 * (math.cos(t) - 2 * math.cos(2*t)))
        direction = unit((0.4 * (math.cos(t) + 4 * math.cos(2*t)), -1.05 * math.cos(3*t),
                          0.4 * (-math.sin(t) + 4 * math.sin(2*t))))
        u = unit(cross(direction, (0, 1, 0)))
        v = cross(direction, u)
        for j in range(sides + 1):
            a = math.tau * (j % sides) / sides
            normal = tuple(math.cos(a) * x + math.sin(a) * y for x, y in zip(u, v))
            vertices.append((tuple(x + 0.16 * n for x, n in zip(center, normal)), (i/rings, j/sides), normal))

    with path.open("w") as out:
        for column, kind in enumerate(("v", "vt", "vn")):
            for v in vertices:
                out.write(kind + " " + " ".join(f"{f:.7f}" for f in v[column]) + "\n")
        for i in range(rings):
            for j in range(sides):
                a = i * (sides + 1) + j + 1
                b = a + sides + 1
                out.write("f " + " ".join(f"{k}/{k}/{k}" for k in (a, a + 1, b + 1, b)) + "\n")


def png(width, height, pixels):
    def chunk(kind, payload):
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload))

    stride = 3 * width
    scanlines = b"".join(b"\0" + pixels[row:row + stride] for row in range(0, len(pixels), stride))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(scanlines)) + chunk(b"IEND", b""))


def tile_textures(size=768):
    base, normals, metal_rough = bytearray(), bytearray(), bytearray()
    for y in range(size):
        for x in range(size):
            gx, gy = (x + 0.5) * 8 / size, (y + 0.5) * 8 / size
            ix, iy = int(gx), int(gy)
            u, v = gx % 1, gy % 1
            edge_x, edge_y = min(u, 1-u), min(v, 1-v)
            edge = min(edge_x, edge_y)
            gold = (ix + iy) % 2 == 0
            if edge < 0.024:
                rgb = (24, 36, 39)
                rough, metal = 210, 0
            else:
                grain = math.sin(46 * u + 1.8 * math.sin(18 * v)) * math.sin(18 * v)
                tone = 8 * grain + ((ix * 11 + iy * 7) % 13) - 6
                rgb = tuple(round(c + tone) for c in ((223, 147, 78) if gold else (34, 135, 148)))
                rough, metal = (90, 202) if gold else (78, 18)
            slope = 0.85 * math.exp(-((edge - 0.032) / 0.020) ** 2)
            dx = slope * (1 if u > 0.5 else -1) if edge_x < edge_y else 0.0
            dy = slope * (1 if v > 0.5 else -1) if edge_y <= edge_x else 0.0
            micro = 0.026 * math.sin(36 * u) * math.sin(36 * v)
            normal = unit((dx + micro, dy - micro, 1))
            base.extend(rgb)
            normals.extend(round((n + 1) * 127.5) for n in normal)
            metal_rough.extend((255, rough, metal))
    return [png(size, size, map_) for map_ in (base, normals, metal_rough)]


def plaque(path, images):
    data = bytearray()
    views, accessors = [], []

    def view(blob, stride=None):
        while len(data) % 4:
            data.append(0)
        item = dict(buffer=0, byteOffset=len(data), byteLength=len(blob))
        if stride:
            item["byteStride"] = stride
        views.append(item)
        data.extend(blob)
        return len(views) - 1

    def accessor(view_id, offset, count, component, kind):
        accessors.append(dict(bufferView=view_id, byteOffset=offset, componentType=component, count=count, type=kind))
        return len(accessors) - 1

    # Circular relief plaque. The broad slightly convex face shows the grout,
    # and a separately shaded rolled edge tests multiple materials in one BLAS.
    profile = [(0.001, -0.15, 0, -1), (0.82, -0.15, 0, -1)]
    for step in range(33):
        a = math.pi * (step / 32 - 0.5)
        profile.append((0.84 + 0.16 * math.cos(a), 0.02 + 0.17 * math.sin(a), math.cos(a), math.sin(a)))
    top = len(profile) - 1
    for step in range(1, 34):
        r = 0.84 * (1 - step / 33) + 0.0001
        profile.append((r, 0.19 + 0.065 * (1 - (r/0.84) ** 2), 2 * 0.065 * r / 0.84**2, 1))
    verts, faces = bytearray(), [bytearray(), bytearray()]
    sides = 256
    for i, (r, z, radial, nz) in enumerate(profile):
        for j in range(sides):
            a = math.tau * j / sides
            x, y = r * math.cos(a), r * math.sin(a)
            local = unit((radial * math.cos(a), radial * math.sin(a), nz))
            tangent = (unit((1 - local[0]**2, -local[0]*local[1], -local[0]*local[2]))
                       if abs(local[0]) < 0.999999 else (0, 1, 0))
            # Convert to glTF Y-up so the engine reconstructs these local Z-up coordinates.
            verts.extend(struct.pack("<12f", x, z, -y, local[0], local[2], -local[1],
                                     x / 1.88 + 0.5, y / 1.88 + 0.5,
                                     tangent[0], tangent[2], -tangent[1], 1))
            if i + 1 < len(profile):
                a0, a1 = i*sides + j, i*sides + (j+1) % sides
                faces[int(i >= top)].extend(struct.pack("<6H", a0, a1, a1+sides, a0, a1+sides, a0+sides))
    v = view(verts, 48)
    count = len(verts) // 48
    attributes = {name: accessor(v, offset, count, 5126, kind) for name, offset, kind in
                  (("POSITION", 0, "VEC3"), ("NORMAL", 12, "VEC3"), ("TEXCOORD_0", 24, "VEC2"), ("TANGENT", 32, "VEC4"))}
    accessors[attributes["POSITION"]].update(min=[-1, -0.15, -1], max=[1, 0.255, 1])
    primitives = [dict(attributes=attributes, indices=accessor(view(f), 0, len(f)//2, 5123, "SCALAR"), material=i)
                  for i, f in enumerate(faces)]
    embedded = [dict(bufferView=view(blob), mimeType="image/png") for blob in images]
    gltf = dict(asset=dict(version="2.0"), scene=0, scenes=[dict(nodes=[0])], nodes=[dict(mesh=0)],
                meshes=[dict(primitives=primitives)], images=embedded, textures=[dict(source=i) for i in range(3)],
                materials=[
                    dict(pbrMetallicRoughness=dict(baseColorFactor=[0.39, 0.22, 0.087, 1], metallicFactor=0.91, roughnessFactor=0.24)),
                    dict(pbrMetallicRoughness=dict(baseColorTexture=dict(index=0), metallicRoughnessTexture=dict(index=2)),
                         normalTexture=dict(index=1, scale=0.74)),
                ], bufferViews=views, accessors=accessors, buffers=[dict(byteLength=len(data))])
    meta = json.dumps(gltf, separators=(",", ":")).encode()
    meta += b" " * (-len(meta) % 4)
    data += b"\0" * (-len(data) % 4)
    path.write_bytes(struct.pack("<4sII", b"glTF", 2, 28 + len(meta) + len(data))
                     + struct.pack("<I4s", len(meta), b"JSON") + meta
                     + struct.pack("<I4s", len(data), b"BIN\0") + data)


def benchmark(count, stem):
    scene = [
        "camera pos 0 -20 11 target 0 0 0.9 lens 43",
        "sky zenith 0.32 0.39 0.53 nadir 0.12 0.13 0.15",
        "bounces diffuse 2 glossy 3 total 3",
        "material floor plastic col 0.14 0.15 0.18 rough 0.38",
        "material knot metal col 0.72 0.53 0.31 rough 0.23",
        "material key emit emit 12 10 8",
        "box lo -30 -30 -0.3 hi 30 30 0 mat floor",
        "rect c -4 -5 8 u 2 0 0 v 0 2 0 mat key light rad 12 10 8 nocam",
    ]
    for i in range(count):
        scene.append(f"mesh path trefoil.obj pos {(i%5 - 2) * 2.85} {(i//5) * 3.2} 1.3 mat knot")
    (ASSETS / f"{stem}.cfx").write_text("\n".join(scene) + "\n")
    with (ASSETS / f"{stem}.jsonl").open("w") as stream:
        for frame in range(12):
            objs = [dict(i=i+2, rot=[0, (i-5)*0.05, 0.1 * frame + (i%3)*0.11]) for i in range(count)]
            stream.write(json.dumps(dict(frame=frame, time=frame/30, objs=objs)) + "\n")


if __name__ == "__main__":
    ASSETS.mkdir(exist_ok=True)
    trefoil(ASSETS / "trefoil.obj")
    images = tile_textures()
    plaque(ASSETS / "tile plaque.glb", images)
    for name, image in zip(("checker", "normal", "metal_rough"), images):
        (ASSETS / f"{name}.png").write_bytes(image)
    (ASSETS / "flat-normal.png").write_bytes(png(1, 1, bytes((128, 128, 255))))
    (ASSETS / "roughness.png").write_bytes(png(1, 1, bytes((60, 60, 60))))
    trefoil(ASSETS / "low.obj", rings=36, sides=8)
    benchmark(10, "instanced")
    benchmark(12, "million")
