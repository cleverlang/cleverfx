#!/usr/bin/env python3
"""CleverFX viewport tests: diff-writer round trips and refusals, camera write-back, HTTP server.

Run after ./cleverfx build. `--no-gpu` skips the server test (the diff-writer needs only the
CleverLang compiler). The sample scene package is written to a temporary directory.
"""

import json
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "viewport"))
import ask  # noqa: E402
import diffwriter  # noqa: E402

FAILURES = []


def check(name, condition, detail=""):
    print(f"{'PASS' if condition else 'FAIL'} {name}{(' — ' + str(detail)) if detail and not condition else ''}")
    if not condition:
        FAILURES.append(name)


SCENE = """package vp_test
import std.*
import cleverfx.*

fun liftOf(): F32 = 0.25f32

fun Scene.pillar(&mut this, m: Mat) {
  cyl(Cyl(a = v3(-2.5f32, 1.5f32, 0.0f32), b = v3(-2.5f32, 1.5f32, 1.0f32), r = 0.12f32, mat = m))
}

fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    sky(Sky(zenith = rgb(0.55f32, 0.65f32, 0.85f32), nadir = rgb(0.18f32, 0.17f32, 0.16f32)))
    camera(Cam(pos = v3(0.0f32, -6.0f32, 2.0f32), target = v3(0.0f32, 0.0f32, 0.6f32), lens = 35.0f32))
    val grey = plastic(Plastic(col = rgb(0.6f32, 0.6f32, 0.6f32), rough = 0.5f32))
    val red = plastic(Plastic(col = rgb(0.8f32, 0.1f32, 0.1f32), rough = 0.3f32))
    val blue = metal(Metal(col = rgb(0.2f32, 0.3f32, 0.9f32), rough = 0.2f32))
    floor(mat = grey)
    // not a call: box(Box(c = v3(-1.5f32, 0.25f32, 0.5f32))) "sphere(Sphere())"
    box(Box(c = v3(-1.5f32, 0.25f32, 0.5f32), half = v3(0.5f32, 0.5f32, 0.5f32), mat = red))
    sphere(Sphere(c = v3(0.0f32, 0.0f32, 0.60f32), r = 0.6f32, mat = blue))
    cyl(Cyl(a = v3(1.5f32, 0.0f32, 0.0f32), b = v3(1.5f32, 0.0f32, 1.2f32),
      r = 0.3f32, mat = red))
    sphere(Sphere(r = 0.2f32, mat = red))
    at(v3(0.0f32, 2.0f32, 0.0f32)) {
      withMat(blue) {
        rbox(RBox(c = v3(-1.0f32, 0.0f32, 0.4f32), half = v3(0.4f32, 0.4f32, 0.4f32), r = 0.05f32))
      }
    }
    repeat(3u32) { i ->
      sphere(Sphere(c = v3(i.toF32() * 0.5f32 - 0.5f32, -1.5f32, 0.15f32), r = 0.15f32, mat = blue))
    }
    repeat(1u32) { _ ->
      torus(Torus(c = v3(2.5f32, 1.0f32, 0.5f32), major = 0.4f32, minor = 0.08f32, mat = red))
    }
    val base = v3(2.5f32, -1.0f32, 0.0f32)
    box(Box(c = base + v3(0.0f32, 0.0f32, liftOf()), half = v3(0.25f32, 0.25f32, 0.25f32), mat = blue))
    at(base) {
      cyl(Cyl(a = v3(0.0f32, 0.0f32, 0.5f32), b = v3(0.0f32, 0.0f32, 0.9f32), r = 0.1f32, mat = red))
    }
    pillar(grey)
    sphere(Sphere(c = v3(3.0f32, 2.5f32, 0.2f32), r = 0.2f32, mat = red))
    sphere(Sphere(c = v3(3.0f32, 2.5f32, 0.2f32), r = 0.1f32, mat = blue))
    val orb = sphere(Sphere(c = v3(-2.5f32, -1.0f32, 0.3f32), r = 0.3f32, mat = red))
    animate(4u32, 24u32) { f, t ->
      set(orb, Pose(pos = v3(0.0f32, 0.0f32, t * 2.0f32)))
    }
  }
}
"""

# A single .clvr file outside any package, with a camera that is not all literals.
STANDALONE = """package vp_single
import std.*
import cleverfx.*
fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    val eye = v3(0.0f32, -5.0f32, 1.5f32)
    camera(Cam(pos = eye, target = v3(0.0f32, 0.0f32, 0.5f32)))
    box(Box(c = v3(0.0f32, 0.0f32, 0.5f32), half = v3(0.5f32, 0.5f32, 0.5f32)))
  }
}
"""

# object id -> what builds it in SCENE
BOX, BALL, CYL, DEFAULT_BALL, RBOX = "box#1", "sphere#0", "cyl#0", "sphere#1", "rbox#0"
LOOP_BALL, LOOP_TORUS, COMPUTED_BOX, AT_CYL, HELPER_CYL, FLOOR = "sphere#3", "torus#0", "box#2", "cyl#1", "cyl#2", "box#0"
TWIN_A, TWIN_B, ORB = "sphere#5", "sphere#6", "sphere#7"


def make_package(work):
    package = work / "vp_test"
    (package / "src").mkdir(parents=True)
    (package / "clever.toml").write_text(
        f'[package]\nname = "vp_test"\n\n[deps]\ncleverfx = {{ path = {json.dumps(str(ROOT))} }}\n', encoding="utf-8")
    (package / "src/main.clvr").write_text(SCENE, encoding="utf-8")
    return package


def all_bounds(scene):
    """id -> (min, max) for every object, from a fresh compile through the ask oracle."""
    objects = ask.ask(scene, [{"op": "objects"}])[0]["objects"]
    answers = ask.ask(scene, [{"op": "bounds", "object": o["id"]} for o in objects])
    return {o["id"]: (a["min"], a["max"]) for o, a in zip(objects, answers)}


def moved_by(before, after, delta, tol=2e-5):
    return all(abs((a - b) - d) <= tol for lo_hi_b, lo_hi_a in zip(before, after)
               for b, a, d in zip(lo_hi_b, lo_hi_a, delta))


def changed_lines(old, new):
    old, new = old.splitlines(), new.splitlines()
    if len(old) != len(new):
        return None
    return [n for n, (a, b) in enumerate(zip(old, new), 1) if a != b]


def line_with(text, needle):
    return next(n for n, line in enumerate(text.splitlines(), 1) if needle in line and not line.lstrip().startswith("//"))


def diff_lines(diff):
    body = [line for line in diff.splitlines() if not line.startswith(("---", "+++", "@@"))]
    return [line[1:] for line in body if line.startswith("-")], [line[1:] for line in body if line.startswith("+")]


def refused(action):
    try:
        action()
    except diffwriter.Refusal as refusal:
        return refusal
    return None


# ------------------------------------------------------------------ diff-writer

def test_literals():
    comp = {"suffix": "f32", "dot": True, "decimals": 1, "digits": "5"}
    fmt = diffwriter.format_literal
    check("literal keeps the f32 suffix and the shortest decimal", fmt("1.55000", comp) == "1.55f32", fmt("1.55000", comp))
    check("literal keeps one decimal for whole numbers", fmt("2", comp) == "2.0f32", fmt("2", comp))
    check("literal never writes -0.0", fmt("-0.000001", comp) == "0.0f32", fmt("-0.000001", comp))
    check("literal is capped at 5 decimals", fmt("0.1234567", comp) == "0.12346f32", fmt("0.1234567", comp))
    padded = {"suffix": "f32", "dot": True, "decimals": 2, "digits": "60"}
    check("literal keeps zero padding (2.60 -> 2.70)", fmt("2.7", padded) == "2.70f32", fmt("2.7", padded))
    bare = {"suffix": "", "dot": True, "decimals": 1, "digits": "5"}
    check("literal without a suffix stays without one", fmt("-0.25", bare) == "-0.25", fmt("-0.25", bare))


def test_round_trip(package):
    source = package / "src/main.clvr"
    original = source.read_bytes()
    base = all_bounds(package)
    check("sample scene has the expected objects", len(base) == 16 and {BOX, ORB, HELPER_CYL} <= set(base), sorted(base))

    cases = [
        (BOX, (0.25, 0.0, -0.125), "box(Box(c = v3(-1.25f32, 0.25f32, 0.375f32), half", 1),
        (BALL, (0.0, 0.3, -0.1), "sphere(Sphere(c = v3(0.0f32, 0.3f32, 0.50f32), r = 0.6f32", 1),
        (CYL, (0.0, -0.5, 0.25), "cyl(Cyl(a = v3(1.5f32, -0.5f32, 0.25f32), b = v3(1.5f32, -0.5f32, 1.45f32),", 1),
        (RBOX, (-0.2, 0.0, 0.1), "rbox(RBox(c = v3(-1.2f32, 0.0f32, 0.5f32), half", 1),
        (ORB, (0.0, 1.0, 0.0), "val orb = sphere(Sphere(c = v3(-2.5f32, 0.0f32, 0.3f32), r = 0.3f32", 1),
    ]
    for oid, delta, expect, lines in cases:
        name = oid.split("#")[0] + " " + oid
        source.write_bytes(original)
        result = diffwriter.move_object(package, oid, delta)
        text = source.read_text()
        after = all_bounds(package)
        check(f"move {name}: recompiled bounds moved by exactly the delta", moved_by(base[oid], after[oid], delta),
              (base[oid], after[oid]))
        others = [k for k in base if k != oid and base[k] != after[k]]
        check(f"move {name}: every other object is unmoved", not others, others)
        touched = changed_lines(original.decode(), text)
        removed, added = diff_lines(result["diff"])
        check(f"move {name}: only the constructor's line changed", touched == [result["line"]] and
              len(removed) == lines and len(added) == lines and expect in added[0], (touched, result["diff"]))
        check(f"move {name}: f32 literal style preserved", expect in text, text.splitlines()[result["line"] - 1])
        diffwriter.move_object(package, oid, [-d for d in delta])
        check(f"move {name}: inverse delta restores the file byte-for-byte", source.read_bytes() == original)

    # An object at its default position gets one appended argument, and nothing else changes.
    source.write_bytes(original)
    result = diffwriter.move_object(package, DEFAULT_BALL, (0.5, -0.25, 0.2))
    text = source.read_text()
    after = all_bounds(package)
    check("move default-position sphere: inserts c = v3(..)",
          "sphere(Sphere(r = 0.2f32, mat = red, c = v3(0.5f32, -0.25f32, 0.2f32)))" in text
          and changed_lines(original.decode(), text) == [result["line"]], result["diff"])
    check("move default-position sphere: bounds moved, others unmoved", moved_by(base[DEFAULT_BALL], after[DEFAULT_BALL],
          (0.5, -0.25, 0.2)) and all(base[k] == after[k] for k in base if k != DEFAULT_BALL))

    # Two literal spheres at the same position: only verification can tell which call built which.
    source.write_bytes(original)
    result = diffwriter.move_object(package, TWIN_B, (0.0, 0.0, 0.5))
    text = source.read_text()
    after = all_bounds(package)
    check("move the second of two coincident spheres: the first candidate fails verification, the second is written",
          result["trials"] == 2 and "sphere(Sphere(c = v3(3.0f32, 2.5f32, 0.7f32), r = 0.1f32" in text
          and "sphere(Sphere(c = v3(3.0f32, 2.5f32, 0.2f32), r = 0.2f32" in text, result["diff"])
    check("move the second of two coincident spheres: only it moved", moved_by(base[TWIN_B], after[TWIN_B], (0, 0, 0.5))
          and base[TWIN_A] == after[TWIN_A])

    dry = source.read_bytes()
    result = diffwriter.move_object(package, BOX, (1.0, 0.0, 0.0), write=False)
    check("dry run returns a diff and leaves the file alone", result["diff"] and source.read_bytes() == dry)
    source.write_bytes(original)


def test_refusals(package):
    source = package / "src/main.clvr"
    original = source.read_bytes()
    cases = [
        ("loop-built sphere (computed inside repeat)", LOOP_BALL, "repeat(..) loop"),
        ("literal torus inside a one-iteration repeat", LOOP_TORUS, "repeat(..) loop"),
        ("box with a computed position", COMPUTED_BOX, "computed position `c = base + v3("),
        ("cyl inside at(<non-literal>)", AT_CYL, "at(base)"),
        ("cyl built by a helper function", HELPER_CYL, "helper function `Scene.pillar`"),
        ("floor() box", FLOOR, "floor()"),
    ]
    for name, oid, needle in cases:
        refusal = refused(lambda: diffwriter.move_object(package, oid, (0.5, 0.0, 0.0)))
        check(f"refuse {name}", refusal is not None and not refusal.unverified and needle in refusal.reason,
              refusal.reason if refusal else "it was accepted")
        check(f"refuse {name}: file untouched", source.read_bytes() == original)
    refusal = refused(lambda: diffwriter.move_object(package, "sphere#99", (0.5, 0.0, 0.0)))
    check("refuse an unknown object id", refusal is not None and "no object matches" in refusal.reason, refusal and refusal.reason)
    refusal = refused(lambda: diffwriter.move_object(package, BOX, (0.000001, 0.0, 0.0)))
    check("refuse a delta that rounds to zero", refusal is not None and "rounds to zero" in refusal.reason)

    # A source that does not compile is "could not verify", and nothing is written.
    broken = original.replace(b"val grey = plastic(", b"val grey = plastik(")
    source.write_bytes(broken)
    refusal = refused(lambda: diffwriter.move_object(package, BOX, (0.5, 0.0, 0.0)))
    check("a scene that does not compile is reported as unverifiable, file untouched",
          refusal is not None and refusal.unverified and source.read_bytes() == broken, refusal and refusal.reason)
    source.write_bytes(original)


def test_camera(package, work):
    source = package / "src/main.clvr"
    original = source.read_bytes()
    result = diffwriter.set_camera(package, (2.5, -5.25, 3.0), (0.0, 0.5, 0.6))
    text = source.read_text()
    cam = ask.ask(package, [{"op": "objects"}])[0]["camera"]
    check("camera write-back: recompiled camera is the requested view",
          cam["pos"] == [2.5, -5.25, 3.0] and cam["target"] == [0.0, 0.5, 0.6] and cam["lens"] == 35.0, cam)
    check("camera write-back: only the camera line changed, style preserved",
          changed_lines(original.decode(), text) == [line_with(SCENE, "camera(Cam(")] and
          "camera(Cam(pos = v3(2.5f32, -5.25f32, 3.0f32), target = v3(0.0f32, 0.5f32, 0.6f32), lens = 35.0f32))" in text,
          result["diff"])
    again = diffwriter.set_camera(package, (2.5, -5.25, 3.0), (0.0, 0.5, 0.6))
    check("camera write-back: an unchanged view writes nothing", again.get("unchanged") and again["diff"] == "")
    diffwriter.set_camera(package, (0.0, -6.0, 2.0), (0.0, 0.0, 0.6))
    check("camera write-back: restoring the view restores the file byte-for-byte", source.read_bytes() == original)

    # A single .clvr file outside a package is a scene too; its camera is not all literals.
    single = work / "single.clvr"
    single.write_text(STANDALONE, encoding="utf-8")
    before = single.read_bytes()
    refusal = refused(lambda: diffwriter.set_camera(single, (1.0, -4.0, 2.0), (0.0, 0.0, 0.5)))
    check("camera write-back refuses a computed camera position", refusal is not None and
          "computed position `pos = eye`" in refusal.reason and single.read_bytes() == before, refusal and refusal.reason)
    base = all_bounds(single)
    diffwriter.move_object(single, "box#0", (0.0, 0.75, 0.0))
    after = all_bounds(single)
    check("standalone .clvr scene: move round trip", moved_by(base["box#0"], after["box#0"], (0.0, 0.75, 0.0)) and
          "box(Box(c = v3(0.0f32, 0.75f32, 0.5f32)," in single.read_text())


# ------------------------------------------------------------------ server (GPU)

def decode_png(data):
    """(width, height, rows of RGB(A) bytes) for an 8-bit non-interlaced PNG."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat, header = 8, b"", None
    while pos < len(data):
        size, kind = struct.unpack(">I4s", data[pos:pos + 8])
        chunk = data[pos + 8:pos + 8 + size]
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", chunk)
        elif kind == b"IDAT":
            idat += chunk
        pos += 12 + size
    width, height, depth, colour = header[:4]
    assert depth == 8 and colour in (2, 6) and header[6] == 0
    bpp = 3 if colour == 2 else 4
    raw, stride, rows, prev = zlib.decompress(idat), width * bpp, [], bytearray(width * bpp)
    for y in range(height):
        kind, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b, c = prev[i], prev[i - bpp] if i >= bpp else 0
            if kind == 1:
                line[i] = (line[i] + a) & 255
            elif kind == 2:
                line[i] = (line[i] + b) & 255
            elif kind == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif kind == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    return width, height, rows


def image_stats(data):
    width, height, rows = decode_png(data)
    values = [v for row in rows[::6] for v in row[::7]]
    mean = sum(values) / len(values)
    return width, height, (sum((v - mean) ** 2 for v in values) / len(values)) ** 0.5, len(set(values))


class Client:
    def __init__(self, port):
        self.base = f"http://127.0.0.1:{port}"

    def get(self, path, raw=False):
        with urllib.request.urlopen(self.base + path, timeout=300) as response:
            data = response.read()
            return (data, response.headers.get("Content-Type")) if raw else json.loads(data)

    def post(self, path, body):
        request = urllib.request.Request(self.base + path, data=json.dumps(body).encode(), method="POST")
        with urllib.request.urlopen(request, timeout=300) as response:
            return json.loads(response.read())


def test_server(package):
    source = package / "src/main.clvr"
    original = source.read_bytes()
    proc = subprocess.Popen([str(ROOT / "cleverfx"), "viewport", str(package), "--port", "0"], cwd=ROOT,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        banner = proc.stdout.readline()
        check("server starts via ./cleverfx viewport and prints its URL", "http://127.0.0.1:" in banner, banner or proc.stderr.read())
        if "http://127.0.0.1:" not in banner:
            return
        http = Client(int(banner.split("http://127.0.0.1:")[1].split("/")[0]))
        page, kind = http.get("/", raw=True)
        check("server serves the page", b"<canvas" in page and kind.startswith("text/html"))
        state = http.get("/api/state")
        # Red on purpose since 2026-12-22: the native server has no timeline, no centres in its object list and no tier in
        # its answers yet. The page hides the timeline and the README calls the viewport experimental until it does.
        check("server state lists objects with bounds, camera and timeline", state["ok"] and len(state["objects"]) == 16
              and state["objects"][2]["id"] == BALL and state["objects"][2]["center"] == [0.0, 0.0, 0.6]
              and state["camera"]["pos"] == [0.0, -6.0, 2.0] and state["timeline"] == {"frames": 4, "fps": 24,
                                                                                    "animates_camera": False}, state)

        view = {"pos": [0.0, -6.0, 2.0], "target": [0.0, 0.0, 0.6], "lens": 35.0}
        first = http.post("/api/render", {"quality": "draft", "view": view})
        check("server renders a frame over HTTP", first["ok"] and first["tier"] == "reloaded" and first["spp_total"] == 1, first)
        png, kind = http.get(first["image"], raw=True)
        width, height, spread, distinct = image_stats(png)
        check(f"server frame is a non-trivial {width}x{height} image (std {spread:.1f}, {distinct} levels)",
              kind == "image/png" and (width, height) == (960, 540) and spread > 12 and distinct > 40)
        latest, _ = http.get("/frame/latest.png", raw=True)
        check("server serves the latest frame", latest == png)

        orbit = http.post("/api/render", {"quality": "draft", "view": {**view, "pos": [1.5, -5.8, 2.2]}})
        check(f"server camera move reuses the warm session ({orbit.get('ms')} ms)", orbit["ok"] and orbit["tier"] == "reused"
              and orbit["view"]["pos"] == [1.5, -5.8, 2.2], orbit)
        final = http.post("/api/render", {"quality": "final", "view": view})
        more = http.post("/api/render", {"quality": "final", "view": view, "continue_from": final.get("id")})
        check("server refines progressively (final 4 spp, then continue to 8)", final["ok"] and final["spp_total"] == 4
              and more["ok"] and more["spp_total"] == 8, (final, more))

        pick = http.post("/api/pick", {"u": 0.5, "v": 0.5})
        check("server pick at the centre pixel names the sphere", pick["ok"] and pick["hit"] and
              pick["object"]["id"] == BALL and pick["object"]["editable"]["editable"] and
              pick["object"]["editable"]["line"] == line_with(SCENE, "sphere(Sphere(c = v3(0.0f32, 0.0f32, 0.60f32)"), pick)
        sky = http.post("/api/pick", {"u": 0.5, "v": 0.01})
        check("server pick on the sky misses", sky["ok"] and not sky["hit"], sky)
        blocked = http.get("/api/object?id=torus%230")
        check("server reports why an object cannot be moved", blocked["ok"] and not blocked["object"]["editable"]["editable"]
              and "repeat(..) loop" in blocked["object"]["editable"]["reason"], blocked)

        live = http.post("/api/render", {"quality": "draft", "view": view, "nudge": {"object": BALL, "delta": [0.9, 0, 0]}})
        check("server previews a drag without touching the source (TLAS rebuild only)", live["ok"] and
              live["tier"] == "rebuilt_tlas" and source.read_bytes() == original, live)

        moved = http.post("/api/move", {"object": BALL, "delta": [0.9, 0.0, 0.0]})
        check("server move endpoint writes the source and returns a diff", moved.get("ok") and
              "+    sphere(Sphere(c = v3(0.9f32, 0.0f32, 0.60f32), r = 0.6f32, mat = blue))" in moved.get("diff", "") and
              "sphere(Sphere(c = v3(0.9f32, 0.0f32, 0.60f32)" in source.read_text() and
              moved["bounds"]["center"] == [0.9, 0.0, 0.6], moved)
        written = source.read_bytes()
        after = http.post("/api/render", {"quality": "draft", "view": view})
        centre = http.post("/api/pick", {"u": 0.5, "v": 0.5})
        # the drag preview above already rendered this exact IR, so the daemon may even report "reused"
        check("server re-renders the edited source without reloading geometry", after["ok"] and
              after["tier"] in ("reused", "rebuilt_tlas") and after["version"] == state["version"] + 1 and centre.get("object", {}).get("id") != BALL, (after, centre))
        nope = http.post("/api/move", {"object": LOOP_TORUS, "delta": [0.5, 0.0, 0.0]})
        check("server move endpoint refuses a loop-built object", nope.get("refused") and "repeat(..) loop" in nope["reason"]
              and source.read_bytes() == written, nope)

        base = http.post("/api/render", {"quality": "draft", "view": view})
        base_png, _ = http.get(base["image"], raw=True)
        frame = http.post("/api/render", {"quality": "draft", "view": view, "frame": 3})
        frame_png, _ = http.get(frame["image"], raw=True)
        orb = http.get("/api/object?id=" + ORB.replace("#", "%23") + "&frame=3")["object"]
        check("server scrubs the timeline: frame 3 applies the stream pose", frame["ok"] and frame["frame_info"]["frame"] == 3
              and frame["frame_info"]["moved_objects"] == 1 and frame["frame_info"]["not_applied"] == [] and
              frame_png != base_png and orb["center"] == [-2.5, -1.0, 0.55], (frame, orb))

        cam = http.post("/api/camera", {"pos": [1.5, -5.75, 2.25], "target": [0.0, 0.0, 0.6]})
        check("server camera endpoint writes the view back", cam.get("ok") and
              "camera(Cam(pos = v3(1.5f32, -5.75f32, 2.25f32), target = v3(0.0f32, 0.0f32, 0.6f32)" in source.read_text(), cam)
        undo = http.post("/api/undo", {})
        check("server undo restores the previous bytes", undo.get("ok") and
              source.read_bytes() == written, undo)

        children = subprocess.run(["pgrep", "-P", str(proc.pid)], capture_output=True, text=True).stdout.split()
        proc.send_signal(signal.SIGTERM)
        try:
            code = proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            code = None
        time.sleep(0.3)
        alive = [pid for pid in children if subprocess.run(["kill", "-0", pid], capture_output=True).returncode == 0]
        check("server shuts down cleanly on SIGTERM and stops its render daemon", code == 0 and children and not alive,
              (code, children, alive))
    finally:
        if proc.poll() is None:
            proc.kill()
        source.write_bytes(original)


def main():
    gpu = "--no-gpu" not in sys.argv
    with tempfile.TemporaryDirectory(prefix="cfx-viewport-test-") as tmp:
        work = Path(os.path.realpath(tmp))
        package = make_package(work)
        test_literals()
        test_round_trip(package)
        test_refusals(package)
        test_camera(package, work)
        if gpu:
            test_server(package)
    print(f"\n{'ALL PASS' if not FAILURES else f'{len(FAILURES)} FAILED: ' + ', '.join(FAILURES)}")
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
