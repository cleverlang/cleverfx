#!/usr/bin/env python3
"""Checks src/host/loaders/{image_io,exr,inflate}.clvr against independent decoders.

Builds the CleverLang driver in tests/host/image_io, then:

  EXR   the AOV file (HALF and FLOAT, NONE / ZIPS / ZIP) is parsed by a pure-Python OpenEXR
        reader written here, and read by every EXR reader installed: ffmpeg (RGBA planes),
        ImageIO through sips, and OpenImageIO + the OpenEXR library in Blender's Python
        (every channel). Channel names, order, pixel types and every sample must match the
        test pattern exactly. The CleverLang reader is checked on its own files and on files
        OpenImageIO writes.
  HDR   assets/hdri/*.hdr and synthetic files (flat, legacy runs, all eight orientations)
        against a Python RGBE decoder, bit for bit; the encoder through the same decoder.
  PNG   files built here with Python zlib (every colour type, bit depth, filter, tRNS,
        split IDATs, stored / fixed / dynamic blocks) against the samples they were built
        from; encoder output through a Python decoder, ffmpeg and sips.
  zlib  inflate and deflate against Python's zlib in both directions.
  bad   truncated and corrupted files must fail with exit status 1 and a message: a trap,
        signal or silent success is a failure.

  python3 tests/host/test_image_io.py [--bench] [--keep]
"""

import json
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[2]
CLEVER = os.environ.get("CLEVER_BIN") or "/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever"
FFMPEG = shutil.which("ffmpeg") or "/opt/homebrew/bin/ffmpeg"
SIPS = shutil.which("sips")
BLENDER_PY = next(iter(sorted(Path("/Applications/Blender.app/Contents/Resources").glob("*/python/bin/python3*"))), None)

checks = 0
skipped = []
WORK = None
DRIVER = None


def ok(cond, what):
    global checks
    if not cond:
        raise AssertionError(what)
    checks += 1


def run(*args, expect=0):
    """Run the driver in WORK. Returns (status, stdout, stderr)."""
    p = subprocess.run([str(DRIVER), *map(str, args)], cwd=WORK, stdin=subprocess.DEVNULL,
                       capture_output=True, timeout=120)
    if expect is not None and p.returncode != expect:
        raise AssertionError(f"driver {' '.join(map(str, args))}: exit {p.returncode}, stderr {p.stderr.decode()!r}")
    return p.returncode, p.stdout.decode(), p.stderr.decode()


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


# ------------------------------------------------------------------ the driver's test pattern

def pat(c, x, y):
    return ((x * 3 + y * 5 + c * 7) % 64) / 16.0 - 1.0


def pat_depth(x, y, w):
    return f32(1.0 + f32(float(y * w + x) * f32(0.37)))


def pat_id(x, y, w):
    return ((y * w + x) * 65537 + 7) & 0xFFFFFFFF


AOV_CHANNELS = {  # name -> (pattern ordinal or tag)
    "R": 0, "G": 1, "B": 2, "A": 3, "albedo.R": 4, "albedo.G": 5, "albedo.B": 6,
    "normal.X": 7, "normal.Y": 8, "normal.Z": 9, "depth.Z": "depth", "motion.X": 10, "motion.Y": 11,
    "object_id": "id", "shadow_catcher": 12,
}


def expected_plane(name, w, h):
    tag = AOV_CHANNELS[name]
    if tag == "depth":
        return [pat_depth(x, y, w) for y in range(h) for x in range(w)]
    if tag == "id":
        return [pat_id(x, y, w) for y in range(h) for x in range(w)]
    return [pat(tag, x, y) for y in range(h) for x in range(w)]


# ------------------------------------------------------------------ pure-Python OpenEXR reader

def exr_parse(data):
    """Independent scanline OpenEXR reader (NONE, ZIPS, ZIP). Returns a dict."""
    magic, version = struct.unpack_from("<II", data, 0)
    assert magic == 20000630, "magic"
    at = 8
    attrs = {}
    while data[at] != 0:
        end = data.index(b"\0", at)
        name = data[at:end].decode()
        tend = data.index(b"\0", end + 1)
        kind = data[end + 1:tend].decode()
        size = struct.unpack_from("<i", data, tend + 1)[0]
        attrs[name] = (kind, data[tend + 5:tend + 5 + size])
        at = tend + 5 + size
    at += 1
    kind, raw = attrs["channels"]
    assert kind == "chlist"
    channels, p = [], 0
    while raw[p] != 0:
        end = raw.index(b"\0", p)
        ptype, linear, xs, ys = struct.unpack_from("<iB3xii", raw, end + 1)
        channels.append((raw[p:end].decode(), ptype, xs, ys))
        p = end + 17
    assert p == len(raw) - 1, "chlist ends with one zero byte"
    compression = attrs["compression"][1][0]
    x0, y0, x1, y1 = struct.unpack("<4i", attrs["dataWindow"][1])
    w, h = x1 - x0 + 1, y1 - y0 + 1
    size_of = {0: 4, 1: 2, 2: 4}
    fmt_of = {0: "I", 1: "e", 2: "f"}
    row_bytes = sum(size_of[t] * w for _, t, _, _ in channels)
    rows_per = 16 if compression == 3 else 1
    count = (h + rows_per - 1) // rows_per
    offsets = struct.unpack_from(f"<{count}Q", data, at)
    assert offsets[0] == at + 8 * count, "first chunk follows the offset table"
    planes = {name: [None] * (w * h) for name, *_ in channels}
    end_of_file = 0
    for i, off in enumerate(offsets):
        y, size = struct.unpack_from("<ii", data, off)
        assert y == y0 + i * rows_per, "chunks are in increasing y"
        rows = min(rows_per, h - (y - y0))
        chunk = data[off + 8:off + 8 + size]
        assert len(chunk) == size, "chunk inside file"
        end_of_file = max(end_of_file, off + 8 + size)
        if size != rows * row_bytes:
            assert compression in (2, 3), "only ZIP chunks may be smaller"
            packed = bytearray(zlib.decompress(chunk))
            for k in range(1, len(packed)):
                packed[k] = (packed[k - 1] + packed[k] - 128) & 255
            half = (len(packed) + 1) // 2
            chunk = bytearray(len(packed))
            chunk[0::2] = packed[:half]
            chunk[1::2] = packed[half:]
            chunk = bytes(chunk)
        assert len(chunk) == rows * row_bytes
        p = 0
        for r in range(rows):
            for name, t, _, _ in channels:
                vals = struct.unpack_from(f"<{w}{fmt_of[t]}", chunk, p)
                p += w * size_of[t]
                base = (y - y0 + r) * w
                planes[name][base:base + w] = vals
    assert end_of_file == len(data), "no bytes after the last chunk"
    return {"version": version, "attrs": attrs, "channels": channels, "compression": compression,
            "w": w, "h": h, "planes": planes}


BLENDER_READER = r"""
import json, sys
import numpy
out = {}
path = sys.argv[1]
try:
    import OpenImageIO as oiio
    inp = oiio.ImageInput.open(path)
    spec = inp.spec()
    res = {"w": spec.width, "h": spec.height, "names": list(spec.channelnames),
           "formats": [str(f) for f in spec.channelformats], "planes": {}}
    for i, name in enumerate(spec.channelnames):
        fmt = "uint" if str(spec.channelformats[i]) == "uint" else "float"
        px = inp.read_image(0, 0, i, i + 1, fmt)
        res["planes"][name] = [float(v) if fmt == "float" else int(v) for v in numpy.asarray(px).reshape(-1)]
    inp.close()
    out["oiio"] = res
except Exception as e:
    out["oiio_error"] = repr(e)
try:
    import OpenEXR
    with OpenEXR.File(path) as f:
        chans = f.channels()
        res = {"names": sorted(chans), "planes": {}, "types": {}}
        for name, ch in chans.items():
            arr = numpy.asarray(ch.pixels)
            res["types"][name] = str(arr.dtype)
            flat = arr.reshape(-1) if arr.ndim == 2 else arr.reshape(-1, arr.shape[-1])
            res["planes"][name] = flat.astype("float64").tolist() if arr.dtype != numpy.uint32 else flat.astype("uint64").tolist()
        out["openexr"] = res
except Exception as e:
    out["openexr_error"] = repr(e)
json.dump(out, sys.stdout)
"""

BLENDER_WRITER = r"""
import sys, numpy
import OpenImageIO as oiio
path, comp, kind = sys.argv[1:4]
w, h = 7, 37
names = ["R", "G", "B", "extra.V"]
px = numpy.zeros((h, w, 4), dtype="float32")
for y in range(h):
    for x in range(w):
        for c in range(4):
            px[y, x, c] = ((x * 3 + y * 5 + c * 7) % 64) / 16.0 - 1.0
spec = oiio.ImageSpec(w, h, 4, kind)
spec.channelnames = names
spec.attribute("compression", comp)
out = oiio.ImageOutput.create(path)
assert out.open(path, spec), oiio.geterror()
assert out.write_image(px), out.geterror()
out.close()
"""


def blender_python(script, *args):
    p = subprocess.run([str(BLENDER_PY), "-c", script, *map(str, args)], capture_output=True, timeout=120, cwd=WORK)
    if p.returncode:
        raise AssertionError("Blender python failed: " + p.stderr.decode()[-800:])
    return p.stdout.decode()


def test_exr():
    w, h = 6, 37  # 37 rows: three ZIP chunks, the last one short
    names = sorted(AOV_CHANNELS)
    readers = set()
    for kind in ("half", "float"):
        for comp, code in (("none", 0), ("zips", 2), ("zip", 3)):
            name = f"aov_{kind}_{comp}.exr"
            run("exr-aov", name, w, h, kind, comp)
            data = (WORK / name).read_bytes()
            doc = exr_parse(data)
            readers.add("python-exr-parser")
            ok(doc["version"] == 2, "version 2, no flags")
            ok([c[0] for c in doc["channels"]] == names, f"{name}: channels sorted by name: {[c[0] for c in doc['channels']]}")
            ok(doc["compression"] == code and (doc["w"], doc["h"]) == (w, h), f"{name}: compression and size")
            for required in ("channels", "compression", "dataWindow", "displayWindow", "lineOrder",
                             "pixelAspectRatio", "screenWindowCenter", "screenWindowWidth"):
                ok(required in doc["attrs"], f"{name}: header has {required}")
            for cname, ptype, xs, ys in doc["channels"]:
                want = 0 if cname == "object_id" else 2 if cname == "depth.Z" or kind == "float" else 1
                ok(ptype == want and xs == 1 and ys == 1, f"{name}: {cname} pixel type {ptype}, want {want}")
                ok(list(doc["planes"][cname]) == expected_plane(cname, w, h), f"{name}: {cname} samples (python parser)")
            # the CleverLang reader on its own file
            mine = json.loads(run("exr-dump", name)[1])
            ok((mine["w"], mine["h"], mine["compression"]) == (w, h, code), f"{name}: exrRead header")
            ok([c["name"] for c in mine["channels"]] == names, f"{name}: exrRead names")
            for c in mine["channels"]:
                want = expected_plane(c["name"], w, h)
                if c["name"] == "object_id":
                    want = [f32(float(v)) for v in want]  # the reader answers floats
                ok(c["values"] == want, f"{name}: exrRead {c['name']}")
            # ffmpeg: the beauty channels
            if os.path.exists(FFMPEG):
                # ffmpeg's native format for the file (a conversion would go through swscale,
                # which clamps floats to [0, 1])
                fmt, code_, size_ = ("gbrapf16le", "e", 2) if kind == "half" else ("gbrapf32le", "f", 4)
                raw = subprocess.run([FFMPEG, "-v", "error", "-i", name, "-f", "rawvideo", "-pix_fmt", fmt, "-"],
                                     cwd=WORK, capture_output=True, stdin=subprocess.DEVNULL, timeout=60)
                ok(raw.returncode == 0 and len(raw.stdout) == w * h * 4 * size_, f"{name}: ffmpeg decodes ({raw.stderr.decode()[-200:]})")
                planes = struct.unpack(f"<{w * h * 4}{code_}", raw.stdout)
                for i, cname in enumerate("GBRA"):
                    ok(list(planes[i * w * h:(i + 1) * w * h]) == expected_plane(cname, w, h), f"{name}: ffmpeg {cname}")
                readers.add("ffmpeg")
            # ImageIO (sips)
            if SIPS:
                p = subprocess.run([SIPS, "-g", "pixelWidth", "-g", "pixelHeight", "-g", "hasAlpha", "-g", "format", name],
                                   cwd=WORK, capture_output=True, timeout=60)
                text = p.stdout.decode()
                ok(p.returncode == 0 and f"pixelWidth: {w}" in text and f"pixelHeight: {h}" in text
                   and "hasAlpha: yes" in text and "format: exr" in text, f"{name}: ImageIO reads it: {text}")
                tiff = name + ".tiff"
                p = subprocess.run([SIPS, "-s", "format", "tiff", name, "--out", tiff], cwd=WORK, capture_output=True, timeout=60)
                ok(p.returncode == 0 and (WORK / tiff).stat().st_size > 0, f"{name}: ImageIO converts it")
                readers.add("ImageIO (sips)")
            # OpenImageIO and the OpenEXR library
            if BLENDER_PY:
                res = json.loads(blender_python(BLENDER_READER, name))
                ok("oiio" in res, f"{name}: OpenImageIO opens it: {res.get('oiio_error')}")
                o = res["oiio"]
                ok((o["w"], o["h"]) == (w, h) and sorted(o["names"]) == names, f"{name}: OpenImageIO channels {o['names']}")
                for cname, fmt in zip(o["names"], o["formats"]):
                    want = "uint" if cname == "object_id" else "float" if cname == "depth.Z" or kind == "float" else "half"
                    ok(fmt == want, f"{name}: OpenImageIO sees {cname} as {fmt}, want {want}")
                    ok(o["planes"][cname] == expected_plane(cname, w, h), f"{name}: OpenImageIO {cname}")
                readers.add("OpenImageIO")
                if "openexr" in res:
                    e = res["openexr"]
                    # the OpenEXR bindings group R,G,B,A (and layer.R,G,B / X,Y,Z) into one array
                    got = {}
                    for cname, vals in e["planes"].items():
                        got[cname] = vals
                    flat = {}
                    for cname, vals in got.items():
                        if vals and isinstance(vals[0], list):
                            parts = {"RGBA": "RGBA", "RGB": "RGB", "albedo": ["albedo.R", "albedo.G", "albedo.B"],
                                     "normal": ["normal.X", "normal.Y", "normal.Z"], "motion": ["motion.X", "motion.Y"]}.get(cname)
                            ok(parts is not None and len(parts) == len(vals[0]), f"{name}: OpenEXR grouping {cname}")
                            for k, part in enumerate(parts):
                                flat[part] = [v[k] for v in vals]
                        else:
                            flat[cname] = vals
                    ok(sorted(flat) == names, f"{name}: OpenEXR library channels {sorted(flat)}")
                    for cname in names:
                        ok(flat[cname] == expected_plane(cname, w, h), f"{name}: OpenEXR library {cname}")
                    readers.add("OpenEXR library")
                else:
                    skipped.append("OpenEXR python module: " + res.get("openexr_error", "?"))
    # exrWrite: custom names, mixed sources, a name over 31 bytes
    for comp in ("none", "zip"):
        run("exr-generic", "generic.exr", comp)
        doc = exr_parse((WORK / "generic.exr").read_bytes())
        long_name = "a_channel_name_longer_than_thirty_one_bytes.V"
        ok(doc["version"] == 0x402, "long-name flag is set")
        ok([c[0] for c in doc["channels"]] == sorted(["zeta", "Y", "id", "id_as_float", long_name]), "generic channel order")
        gw, gh = 5, 3
        pix = [(x, y) for y in range(gh) for x in range(gw)]
        ok(list(doc["planes"]["zeta"]) == [pat(0, x, y) for x, y in pix], "generic HALF from fdata")
        ok(list(doc["planes"]["Y"]) == [pat_depth(x, y, gw) for x, y in pix], "generic FLOAT with offset 1")
        ok(list(doc["planes"]["id"]) == [pat_id(x, y, gw) for x, y in pix], "generic UINT from udata")
        ok(list(doc["planes"]["id_as_float"]) == [f32(float(pat_id(x, y, gw))) for x, y in pix], "udata as FLOAT")
        ok(list(doc["planes"][long_name]) == [int(pat_depth(x, y, gw)) for x, y in pix], "float plane truncated to UINT")
        if BLENDER_PY:
            res = json.loads(blender_python(BLENDER_READER, "generic.exr"))
            ok("oiio" in res and sorted(res["oiio"]["names"]) == sorted(c[0] for c in doc["channels"]),
               "OpenImageIO reads the long-name file")
    ok(json.loads(run("exr-bad")[1]) == {"refused": 5, "of": 5}, "writer refuses invalid channel sets")
    # the CleverLang reader on files OpenImageIO wrote
    if BLENDER_PY:
        for comp in ("none", "zips", "zip"):
            for kind in ("half", "float"):
                blender_python(BLENDER_WRITER, "oiio.exr", comp, kind)
                mine = json.loads(run("exr-dump", "oiio.exr")[1])
                ok((mine["w"], mine["h"]) == (7, 37), "exrRead: OIIO file size")
                got = {c["name"]: c["values"] for c in mine["channels"]}
                for c, cname in enumerate(["R", "G", "B", "extra.V"]):
                    ok(got[cname] == [pat(c, x, y) for y in range(37) for x in range(7)], f"exrRead: OIIO {comp} {kind} {cname}")
    else:
        skipped.append("OpenImageIO / OpenEXR library (no Blender Python)")
    return sorted(readers)


# ------------------------------------------------------------------ Radiance RGBE

def hdr_decode(data):
    """Independent RGBE decoder -> (w, h, [f32 r, g, b ...]) top row first."""
    lines = data.split(b"\n")
    assert lines[0].startswith(b"#?RADIANCE") or lines[0].startswith(b"#?RGBE")
    i, pos = 1, len(lines[0]) + 1
    while lines[i].strip(b"\r") != b"":
        pos += len(lines[i]) + 1
        i += 1
    pos += len(lines[i]) + 1
    res = lines[i + 1]
    pos += len(res) + 1
    a, major, b, minor = res.split()
    major, minor = int(major), int(minor)
    a, b = a.decode(), b.decode()
    w, h = (major, minor) if a[1] == "X" else (minor, major)
    out = [0.0] * (w * h * 3)
    for line in range(major):
        row = bytearray(minor * 4)
        if 8 <= minor <= 32767 and data[pos] == 2 and data[pos + 1] == 2 and not data[pos + 2] & 128:
            assert data[pos + 2] * 256 + data[pos + 3] == minor
            pos += 4
            for c in range(4):
                x = 0
                while x < minor:
                    code = data[pos]
                    pos += 1
                    if code > 128:
                        row[x * 4 + c:(x + code - 128) * 4 + c:4] = bytes([data[pos]]) * (code - 128)
                        pos += 1
                        x += code - 128
                    else:
                        row[x * 4 + c:(x + code) * 4 + c:4] = data[pos:pos + code]
                        pos += code
                        x += code
        else:
            x = shift = 0
            while x < minor:
                px = data[pos:pos + 4]
                pos += 4
                if px[0] == 1 and px[1] == 1 and px[2] == 1:
                    for _ in range(px[3] << shift):
                        row[x * 4:x * 4 + 4] = row[x * 4 - 4:x * 4]
                        x += 1
                    shift += 8
                else:
                    row[x * 4:x * 4 + 4] = px
                    x += 1
                    shift = 0
        for j in range(minor):
            ix, iy = (line, j) if a[1] == "X" else (j, line)
            xs = a[0] if a[1] == "X" else b[0]
            ys = a[0] if a[1] == "Y" else b[0]
            x = ix if xs == "+" else w - 1 - ix
            y = iy if ys == "-" else h - 1 - iy
            e = row[j * 4 + 3]
            scale = f32(2.0 ** (e - 136)) if e else 0.0
            for c in range(3):
                out[(y * w + x) * 3 + c] = f32(row[j * 4 + c] * scale)
    return w, h, out


def read_f32(path):
    data = path.read_bytes()
    return list(struct.unpack(f"<{len(data) // 4}f", data))


def test_hdr():
    files = sorted((ROOT / "assets" / "hdri").glob("*.hdr"))
    ok(len(files) >= 1, "repo has HDRIs to decode")
    rng = random.Random(7)
    # synthetic: flat pixels with legacy run packets, and every orientation
    def synthetic(res, w_minor, n_major, legacy):
        body = bytearray()
        for _ in range(n_major):
            x = 0
            while x < w_minor:
                px = bytes([rng.randrange(2, 256), rng.randrange(256), rng.randrange(256), rng.randrange(110, 140)])
                body += px
                x += 1
                if legacy and x < w_minor and rng.random() < 0.3:
                    run_len = min(w_minor - x, rng.randrange(1, 6))
                    body += bytes([1, 1, 1, run_len])
                    x += run_len
        return b"#?RADIANCE\nSOFTWARE=test\nFORMAT=32-bit_rle_rgbe\n\n" + res + b"\n" + bytes(body)
    cases = []
    for f in files:
        shutil.copy(f, WORK / f.name)
        cases.append(f.name)
    k = 0
    for ya in ("-Y", "+Y"):
        for xa in ("+X", "-X"):
            for x_first in (False, True):
                major, minor = (5, 9) if not x_first else (9, 5)
                res = f"{xa} {major} {ya} {minor}" if x_first else f"{ya} {major} {xa} {minor}"
                name = f"synth{k}.hdr"
                (WORK / name).write_bytes(synthetic(res.encode(), minor, major, legacy=k % 2 == 0))
                cases.append(name)
                k += 1
    (WORK / "crlf.hdr").write_bytes(b"#?RGBE\r\nFORMAT=32-bit_rle_rgbe\r\n\r\n-Y 2 +X 3\n" + bytes(range(40, 64)))
    cases.append("crlf.hdr")
    for name in cases:
        data = (WORK / name).read_bytes()
        w, h, want = hdr_decode(data)
        info = json.loads(run("hdr-raw", name, "out.f32")[1])
        ok((info["w"], info["h"], info["channels"]) == (w, h, 3), f"{name}: size {info}")
        got = read_f32(WORK / "out.f32")
        ok(got == want, f"{name}: decoded floats match the Python RGBE decoder")
        # encoder: decode -> encode -> independent decode must give the same floats
        run("hdr-roundtrip", name, "rt.hdr")
        w2, h2, again = hdr_decode((WORK / "rt.hdr").read_bytes())
        ok((w2, h2) == (w, h) and again == want, f"{name}: hdrEncode round-trips through the Python decoder")
        if FFMPEG and os.path.exists(FFMPEG) and w >= 8:
            p = subprocess.run([FFMPEG, "-v", "error", "-i", "rt.hdr", "-f", "rawvideo", "-pix_fmt", "gbrpf32le", "-"],
                               cwd=WORK, capture_output=True, stdin=subprocess.DEVNULL, timeout=120)
            ok(p.returncode == 0 and len(p.stdout) == w * h * 12, f"{name}: ffmpeg decodes the encoded .hdr")
            planes = struct.unpack(f"<{w * h * 3}f", p.stdout)
            n = w * h
            worst = max(abs(planes[i] - want[i * 3 + 1]) for i in range(0, n, max(1, n // 5000)))
            ok(worst == 0.0, f"{name}: ffmpeg's green plane equals ours (worst {worst})")


# ------------------------------------------------------------------ PNG

def png_chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def png_filter(rows, bpp, pick):
    out = bytearray()
    prev = bytes(len(rows[0]))
    for y, row in enumerate(rows):
        f = pick(y)
        out.append(f)
        for i, v in enumerate(row):
            a = row[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            pred = [0, a, b, (a + b) // 2, paeth(a, b, c)][f]
            out.append((v - pred) & 255)
        prev = row
    return bytes(out)


def png_unfilter(raw, stride, bpp, h):
    rows, prev = [], bytes(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            line[i] = (line[i] + [0, a, b, (a + b) // 2, paeth(a, b, c)][f]) & 255
        rows.append(bytes(line))
        prev = bytes(line)
    return rows


def png_parse(data):
    """Independent PNG decoder for 8-bit non-palette files -> (w, h, channels, bytes)."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at, idat, head = 8, b"", None
    kinds = []
    while at < len(data):
        n = struct.unpack_from(">I", data, at)[0]
        kind = data[at + 4:at + 8]
        body = data[at + 8:at + 8 + n]
        assert zlib.crc32(kind + body) == struct.unpack_from(">I", data, at + 8 + n)[0], "chunk CRC"
        kinds.append(kind)
        if kind == b"IHDR":
            head = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat += body
        at += 12 + n
    assert kinds[0] == b"IHDR" and kinds[-1] == b"IEND" and at == len(data)
    w, h, depth, ctype, comp, filt, lace = head
    assert depth == 8 and comp == 0 and filt == 0 and lace == 0
    ch = {0: 1, 4: 2, 2: 3, 6: 4}[ctype]
    raw = zlib.decompress(idat)  # verifies Adler-32
    assert len(raw) == h * (w * ch + 1)
    return w, h, ch, b"".join(png_unfilter(raw, w * ch, ch, h))


def scale(v, depth, bits):
    return v * ((1 << bits) - 1) // ((1 << depth) - 1)


def make_png(rng, ctype, depth, w, h, compress, trns=False, split=1):
    """Returns (file bytes, expected 16-bit samples, expected 8-bit samples, channels)."""
    samples = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    top = (1 << depth) - 1
    px = [[[rng.randrange(top + 1) for _ in range(samples)] for _ in range(w)] for _ in range(h)]
    palette, pal_alpha, key = None, None, None
    extra = b""
    if ctype == 3:
        n = min(256, top + 1)
        palette = [(rng.randrange(256), rng.randrange(256), rng.randrange(256)) for _ in range(n)]
        extra += png_chunk(b"PLTE", bytes(v for rgb in palette for v in rgb))
        if trns:
            pal_alpha = [rng.randrange(256) for _ in range(max(1, n // 2))]
            extra += png_chunk(b"tRNS", bytes(pal_alpha))
    elif trns and ctype in (0, 2):
        key = px[0][0][:]  # make sure the key occurs
        extra += png_chunk(b"tRNS", b"".join(struct.pack(">H", v) for v in key))
    rows = []
    for y in range(h):
        if depth == 16:
            rows.append(b"".join(struct.pack(">H", v) for p in px[y] for v in p))
        elif depth == 8:
            rows.append(bytes(v for p in px[y] for v in p))
        else:
            bits = "".join(format(p[0], f"0{depth}b") for p in px[y])
            bits += "0" * (-len(bits) % 8)
            rows.append(bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8)))
    bpp = max(1, samples * depth // 8)
    raw = png_filter(rows, bpp, lambda y: (y + ctype) % 5)
    z = compress(raw)
    step = max(1, len(z) // split)
    idats = b"".join(png_chunk(b"IDAT", z[i:i + step]) for i in range(0, len(z), step))
    data = (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, depth, ctype, 0, 0, 0)) +
            png_chunk(b"tEXt", b"Comment\0made by test_image_io.py") + extra + idats + png_chunk(b"IEND", b""))
    wide, narrow = [], []
    def emit(v16, v8):
        wide.append(v16)
        narrow.append(v8)
    for y in range(h):
        for x in range(w):
            p = px[y][x]
            if ctype == 3:
                for v in palette[p[0]]:
                    emit(v * 257, v)
                if pal_alpha is not None and any(a != 255 for a in pal_alpha):
                    a = pal_alpha[p[0]] if p[0] < len(pal_alpha) else 255
                    emit(a * 257, a)
            else:
                for v in p:
                    emit(scale(v, depth, 16), v >> 8 if depth == 16 else scale(v, depth, 8))
                if key is not None:
                    a = 0 if p == key else 65535
                    emit(a, a >> 8)
    channels = len(wide) // (w * h)
    return data, wide, narrow, channels


def test_png_decode():
    rng = random.Random(11)
    compressors = {
        "stored": lambda raw: zlib.compress(raw, 0),
        "level1": lambda raw: zlib.compress(raw, 1),
        "dynamic": lambda raw: zlib.compress(raw, 9),
        "fixed": lambda raw: (lambda c: c.compress(raw) + c.flush())(zlib.compressobj(6, zlib.DEFLATED, 15, 8, zlib.Z_FIXED)),
    }
    combos = [(0, d) for d in (1, 2, 4, 8, 16)] + [(2, 8), (2, 16)] + [(3, d) for d in (1, 2, 4, 8)] + \
             [(4, 8), (4, 16), (6, 8), (6, 16)]
    n = 0
    for ctype, depth in combos:
        for cname, comp in compressors.items():
            for trns in (False, True):
                if trns and ctype in (4, 6):
                    continue
                w, h = rng.choice([(1, 1), (7, 5), (33, 21), (64, 40)])
                data, wide, narrow, channels = make_png(rng, ctype, depth, w, h, comp, trns, split=1 + n % 4)
                (WORK / "in.png").write_bytes(data)
                what = f"png type {ctype} depth {depth} {cname} trns={trns} {w}x{h}"
                info = json.loads(run("png-raw", "in.png", "out.bin")[1])
                ok(info == {"w": w, "h": h, "channels": channels}, f"{what}: header {info}")
                ok((WORK / "out.bin").read_bytes() == bytes(narrow), f"{what}: 8-bit samples")
                info = json.loads(run("png-raw16", "in.png", "out.bin")[1])
                got = (WORK / "out.bin").read_bytes()
                ok(info["channels"] == channels and list(struct.unpack(f"<{len(got) // 2}H", got)) == wide, f"{what}: 16-bit samples")
                n += 1
    # a larger, compressible image: long matches and many dynamic blocks
    w, h = 640, 360
    px = bytearray()
    for y in range(h):
        for x in range(w):
            px += bytes(((x * 255) // w, (y * 255) // h, ((x // 16 + y // 16) % 2) * 200, 255))
    rows = [bytes(px[y * w * 4:(y + 1) * w * 4]) for y in range(h)]
    data = (b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
            png_chunk(b"IDAT", zlib.compress(png_filter(rows, 4, lambda y: 4), 6)) + png_chunk(b"IEND", b""))
    (WORK / "big.png").write_bytes(data)
    run("png-raw", "big.png", "out.bin")
    ok((WORK / "out.bin").read_bytes() == bytes(px), "640x360 RGBA Paeth image decodes exactly")
    if SIPS:
        # a third-party encoder: ImageIO re-encodes the file, we decode ImageIO's bytes
        p = subprocess.run([SIPS, "-s", "format", "png", "big.png", "--out", "sips.png"], cwd=WORK, capture_output=True, timeout=60)
        ok(p.returncode == 0, "sips re-encodes a PNG")
        info = json.loads(run("png-raw", "sips.png", "out.bin")[1])
        got = (WORK / "out.bin").read_bytes()
        ch = info["channels"]
        ok((info["w"], info["h"]) == (w, h) and ch in (3, 4), f"ImageIO PNG header {info}")
        rgb = bytes(v for i in range(0, len(got), ch) for v in got[i:i + 3])
        ok(rgb == bytes(v for i in range(0, len(px), 4) for v in px[i:i + 3]), "ImageIO-encoded PNG decodes to the same pixels")
    # Adam7 is refused cleanly
    lace = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 4, 8, 2, 0, 0, 1)) + \
        png_chunk(b"IDAT", zlib.compress(bytes(100))) + png_chunk(b"IEND", b"")
    (WORK / "lace.png").write_bytes(lace)
    code, _, err = run("png-raw", "lace.png", "out.bin", expect=1)
    ok("Adam7" in err, f"interlaced PNG is refused with a reason: {err!r}")
    return n


def test_png_encode():
    rng = random.Random(5)
    for ch in (1, 2, 3, 4):
        for w, h, kind in ((1, 1, "noise"), (17, 9, "noise"), (200, 120, "gradient"), (300, 5, "flat")):
            if kind == "noise":
                px = bytes(rng.randrange(256) for _ in range(w * h * ch))
            elif kind == "flat":
                px = bytes([37, 99, 200, 255][:ch]) * (w * h)
            else:
                px = bytes(((x * (c + 1) + y * 3) // 2 + (rng.randrange(3) if c == 0 else 0)) & 255
                           for y in range(h) for x in range(w) for c in range(ch))
            (WORK / "in.raw").write_bytes(px)
            for mode in ("deflate", "store"):
                args = ["png-encode", w, h, ch, "in.raw", "out.png"] + (["store"] if mode == "store" else [])
                size = json.loads(run(*args)[1])["bytes"]
                data = (WORK / "out.png").read_bytes()
                ok(size == len(data), "pngEncode reports its size")
                what = f"encode {ch}ch {w}x{h} {kind} {mode}"
                ok(png_parse(data) == (w, h, ch, px), f"{what}: Python zlib decoder gets the pixels back")
                if kind in ("gradient", "flat") and mode == "deflate":
                    ok(len(data) < len(px), f"{what}: output is smaller than the raw pixels ({len(data)} vs {len(px)})")
                if os.path.exists(FFMPEG) and ch >= 3:
                    fmt = "rgb24" if ch == 3 else "rgba"
                    p = subprocess.run([FFMPEG, "-v", "error", "-i", "out.png", "-f", "rawvideo", "-pix_fmt", fmt, "-"],
                                       cwd=WORK, capture_output=True, stdin=subprocess.DEVNULL, timeout=60)
                    ok(p.returncode == 0 and p.stdout == px, f"{what}: ffmpeg decodes the same pixels")
                if SIPS and mode == "deflate":
                    p = subprocess.run([SIPS, "-g", "pixelWidth", "-g", "pixelHeight", "out.png"], cwd=WORK, capture_output=True, timeout=60)
                    ok(p.returncode == 0 and f"pixelWidth: {w}" in p.stdout.decode() and f"pixelHeight: {h}" in p.stdout.decode(),
                       f"{what}: ImageIO reads it")
    code, _, err = run("png-encode", 4, 4, 3, "in.raw", "out.png", expect=1)
    ok("pixel data" in err, "pngEncode refuses pixel data of the wrong size")


def test_zlib():
    rng = random.Random(3)
    text = (b"the quick brown fox jumps over the lazy dog. " * 400)
    blobs = {
        "empty": b"", "one": b"x", "zeros": bytes(100000), "text": text,
        "noise": bytes(rng.randrange(256) for _ in range(70000)),
        "mixed": b"".join(bytes([rng.randrange(8)]) * rng.randrange(1, 300) for _ in range(900)),
        "far": bytes(rng.randrange(256) for _ in range(30000)) * 3,
    }
    strategies = {"default": zlib.Z_DEFAULT_STRATEGY, "fixed": zlib.Z_FIXED, "huffman": zlib.Z_HUFFMAN_ONLY, "rle": zlib.Z_RLE}
    for name, blob in blobs.items():
        for level in (0, 1, 6, 9):
            for sname, strategy in strategies.items():
                c = zlib.compressobj(level, zlib.DEFLATED, 15, 9, strategy)
                (WORK / "z.in").write_bytes(c.compress(blob) + c.flush())
                run("zlib", "d", "z.in", "z.out")
                ok((WORK / "z.out").read_bytes() == blob, f"inflate {name} level {level} {sname}")
        (WORK / "z.in").write_bytes(blob)
        for mode in ("c", "s"):
            run("zlib", mode, "z.in", "z.out")
            packed = (WORK / "z.out").read_bytes()
            ok(zlib.decompress(packed) == blob, f"Python zlib inflates our {'deflate' if mode == 'c' else 'stored'} stream of {name}")
            if mode == "c" and name in ("zeros", "text", "mixed", "far"):
                ok(len(packed) < len(blob) // 2, f"deflate compresses {name}: {len(packed)} of {len(blob)}")


# ------------------------------------------------------------------ malformed input

def test_bad():
    rng = random.Random(1)
    run("exr-aov", "good.exr", 9, 20, "half", "zip")
    run("exr-aov", "good_none.exr", 9, 20, "float", "none")
    data, *_ = make_png(rng, 6, 8, 40, 30, lambda raw: zlib.compress(raw, 9))
    (WORK / "good.png").write_bytes(data)
    hdr = sorted((ROOT / "assets" / "hdri").glob("*.hdr"))[0].read_bytes()[:60000]
    (WORK / "good.z").write_bytes(zlib.compress(b"hello hello hello hello " * 200, 9))
    cases = [("exr-dump", (WORK / "good.exr").read_bytes(), "bad.exr", ()),
             ("exr-dump", (WORK / "good_none.exr").read_bytes(), "bad.exr", ()),
             ("png-raw", data, "bad.png", ("out.bin",)),
             ("hdr-raw", hdr, "bad.hdr", ("out.f32",)),
             ("zlib", (WORK / "good.z").read_bytes(), "bad.z", ("out.bin",))]
    total = rejected = 0
    for cmd, good, name, tail in cases:
        variants = []
        for cut in sorted({0, 1, 4, 7, 8, 9, 16, 33, 64, len(good) // 3, len(good) // 2, len(good) - 5, len(good) - 1}):
            if 0 <= cut < len(good):
                variants.append(good[:cut])
        for _ in range(60):
            bad = bytearray(good)
            for _ in range(rng.randrange(1, 4)):
                bad[rng.randrange(len(bad))] = rng.randrange(256)
            variants.append(bytes(bad))
        for _ in range(10):  # hostile sizes and counts near the start
            bad = bytearray(good)
            at = rng.randrange(min(len(bad) - 4, 96))
            bad[at:at + 4] = rng.choice([b"\xff\xff\xff\xff", b"\xff\xff\xff\x7f", b"\x00\x00\x00\x80", b"\0\0\0\0"])
            variants.append(bytes(bad))
        for bad in variants:
            (WORK / name).write_bytes(bad)
            args = ("zlib", "d", name, *tail) if cmd == "zlib" else (cmd, name, *tail)
            code, out, err = run(*args, expect=None)
            total += 1
            ok(code in (0, 1), f"{cmd} on corrupt input must not trap or crash: exit {code}, {err!r}")
            if code == 1:
                ok(err.startswith("image_io_test: ") and len(err.strip()) > 20, f"{cmd}: error has a reason: {err!r}")
                rejected += 1
    # truncations are always errors
    for cmd, good, name, tail in cases:
        (WORK / name).write_bytes(good[:len(good) // 2])
        args = ("zlib", "d", name, *tail) if cmd == "zlib" else (cmd, name, *tail)
        code, _, err = run(*args, expect=None)
        ok(code == 1, f"{cmd}: a file cut in half is an error (exit {code})")
    # checksums catch a flipped payload bit
    bad = bytearray(data)
    bad[len(bad) // 2] ^= 0x10
    (WORK / "bad.png").write_bytes(bad)
    code, _, err = run("png-raw", "bad.png", "out.bin", expect=1)
    ok("checksum" in err, f"PNG CRC failure is reported: {err!r}")
    return total, rejected


def main():
    global WORK, DRIVER
    bench = "--bench" in sys.argv
    keep = "--keep" in sys.argv
    top = Path(os.path.realpath(tempfile.mkdtemp(prefix="cfx-image-io-")))
    try:
        build = subprocess.run([CLEVER, "build", str(ROOT / "tests/host/image_io"), "--target", "exe", "--release",
                                "--no-lock", "-o", str(top / "bin")], capture_output=True, timeout=600)
        if build.returncode:
            print(build.stdout.decode() + build.stderr.decode())
            return 1
        DRIVER = top / "bin" / "image_io_test"
        WORK = top / "work"
        WORK.mkdir()
        readers = test_exr()
        print(f"exr   ok  readers: {', '.join(readers)}")
        test_hdr()
        print("hdr   ok")
        n = test_png_decode()
        print(f"png   ok  decode: {n} generated files")
        test_png_encode()
        print("png   ok  encode")
        test_zlib()
        print("zlib  ok")
        total, rejected = test_bad()
        print(f"bad   ok  {total} corrupt files: {rejected} rejected with an error, {total - rejected} decoded, 0 traps")
        for note in dict.fromkeys(skipped):
            print(f"skipped: {note}")
        print(f"PASS  {checks} checks")
        if bench:
            (WORK / "bench").mkdir()
            print("bench", run("bench", "bench")[1].strip())
            if os.path.exists(FFMPEG):
                p = subprocess.run([FFMPEG, "-v", "error", "-i", "bench/bench_aov_zip.exr", "-f", "null", "-"], cwd=WORK,
                                   capture_output=True, stdin=subprocess.DEVNULL, timeout=120)
                print("bench ffmpeg decodes the 1080p ZIP AOV file:", "ok" if p.returncode == 0 else p.stderr.decode()[-300:])
        return 0
    finally:
        if keep:
            print("kept", top)
        else:
            shutil.rmtree(top, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
