#!/usr/bin/env python3
"""`cleverfx-cli ask` against tools/ask.py: the same query batch on every repository scene.

Batches cover objects, bounds, screen, ray, contact and auto_frame over a spread of objects,
plus selector forms and error cases. Answers must agree structurally, with numbers equal to
a tolerance (both sides round, so a last-digit rounding flip is allowed for).

  python3 tests/host/test_ask.py FIXTURE_DIR [--only NAME | --only glb] [--all]
"""
import json
import re
import sys
from pathlib import Path

from common import ROOT, diff, fixtures, run_cli, timed

import ask  # noqa: E402  (tools/)
from scene_input import STREAM_MARKER  # noqa: E402

HUGE = 8 << 20  # fixtures past this are answered by the CLI alone unless --all is given
SMOKE = [{"op": "objects"}, {"op": "bounds", "object": "all"}, {"op": "screen", "object": "all"},
         {"op": "auto_frame", "object": "all"}, {"op": "ray", "origin": "0 0 50", "dir": "0 0 -1"}, {"op": "contact", "a": 0, "b": 1}]
TOL = 2e-4  # values are rounded to 4..6 places; iterative queries (contact, auto_frame) differ in the last ulps


def same(python, cli):
    """The differences that count: the CLI adds a hint in words, and names a missing file without its settings."""
    cli = {k: v for k, v in cli.items() if k != "hint"}
    if isinstance(python.get("error"), str) and "No such file" in python["error"]:
        python = {**python, "error": re.sub(r"\?[^']*'$", "'", python["error"])}
    return diff(python, cli, tol=TOL)


def queries_for(scene, limit=6):
    """A batch touching a spread of the scene's objects."""
    objs = [o for o in scene.objects if o.take is None]
    step = max(1, len(objs) // limit)
    picked = objs[::step][:limit]
    cam = scene.camera
    qs = [{"op": "objects"}, {"op": "bounds", "object": "all"}, {"op": "screen", "object": "all"},
          {"op": "ray", "origin": list(cam["pos"]), "dir": [t - p for t, p in zip(cam["target"], cam["pos"])]},
          {"op": "ray", "origin": "0 0 50", "dir": "0,0,-1", "include_hidden": True},
          {"op": "auto_frame", "object": "all", "fill": 0.7}]
    for o in picked:
        qs += [{"op": "bounds", "object": o.index}, {"op": "screen", "object": f"{o.kind}#{o.ordinal}"},
               {"op": "bounds", "object": f"line:{o.line}"}, {"op": "auto_frame", "object": f"#{o.index}"}]
        if o.mat:
            qs.append({"op": "bounds", "object": o.mat})
        if o.name:
            qs.append({"op": "screen", "object": o.name})
    for a, b in zip(picked, picked[1:]):
        qs.append({"op": "contact", "a": a.index, "b": str(b.index)})
    qs += [{"op": "bounds", "object": "no-such-thing"}, {"op": "bounds"}, {"op": "ray", "origin": [0, 0, 0], "dir": [0, 0, 0]},
           {"op": "ray", "origin": "1 2", "dir": "0 0 1"}, {"op": "contact", "a": "all", "b": 0},
           {"op": "auto_frame", "object": 0, "fill": 3}, {"op": "frobnicate"}, {"op": "bounds", "object": 99999}]
    return qs


def glb_scene(work):
    """A static GLB (node hierarchy, matrix and TRS nodes, three materials, u8/u16/no indices,
    a line primitive) and the rigged test tube, placed in a scene with `#part` selectors."""
    import struct
    import subprocess
    work.mkdir(exist_ok=True)
    subprocess.run([sys.executable, ROOT / "tools/gen_test_rig.py", work / "rig.glb"], check=True, stdout=subprocess.DEVNULL)
    pos, idx = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)], [0, 2, 1, 0, 1, 3, 0, 3, 2, 1, 2, 3]
    blob = b"".join(struct.pack("<3f", *p) for p in pos) + struct.pack("<12H", *idx) + struct.pack("<12B", *idx)
    doc = {"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 3]}],
           "nodes": [{"translation": [1, 2, 3], "rotation": [0, 0.5, 0, 1.0], "scale": [2, 1, 0.5], "children": [1, 2], "mesh": 0},
                     {"matrix": [1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0, 4, 5, 6, 1], "mesh": 1},
                     {"translation": [-3, 0, 1]}, {"mesh": 0, "scale": [0.5, 0.5, 0.5]}],
           "materials": [{"name": "Body_Paint"}, {"name": "glass"}, {}],
           "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0}]},
                      {"primitives": [{"attributes": {"POSITION": 0}, "indices": 2, "material": 1},
                                      {"attributes": {"POSITION": 0}, "material": 2}, {"attributes": {"POSITION": 0}, "mode": 1}]}],
           "buffers": [{"byteLength": len(blob)}],
           "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 48}, {"buffer": 0, "byteOffset": 48, "byteLength": 24},
                           {"buffer": 0, "byteOffset": 72, "byteLength": 12}],
           "accessors": [{"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3"},
                         {"bufferView": 1, "componentType": 5123, "count": 12, "type": "SCALAR"},
                         {"bufferView": 2, "componentType": 5121, "count": 12, "type": "SCALAR"}]}
    text = json.dumps(doc).encode()
    text += b" " * (-len(text) % 4)
    (work / "static.glb").write_bytes(struct.pack("<III", 0x46546C67, 2, 28 + len(text) + len(blob)) + struct.pack("<II", len(text), 0x4E4F534A)
                                      + text + struct.pack("<II", len(blob), 0x004E4942) + blob)
    scene = work / "scene.cfx"
    scene.write_text("""camera pos 6 -14 6 target 2 0 2 lens 35
material m plastic col 1 1 1
box c 0 0 -0.05 size 30 30 0.1 mat m
mesh path "static.glb" mat m pos 0 0 0.5
mesh path "static.glb#paint" mat m pos 6 0 0 rot 0.3 0.2 0.1 scale 1.5 1 2
mesh path "static.glb#!*paint" mat m pos -4 2 0
mesh path "rig.glb" mat m pos 3 -4 0 # name: tube
""")
    qs = [{"op": "objects"}] + [q for i in range(1, 5) for q in (
        {"op": "bounds", "object": i}, {"op": "screen", "object": i}, {"op": "auto_frame", "object": i})]
    qs += [{"op": "contact", "a": 1, "b": 0}, {"op": "contact", "a": "tube", "b": 0}, {"op": "contact", "a": 2, "b": 1},
           {"op": "contact", "a": 3, "b": "tube"}, {"op": "ray", "origin": "3 -4 9", "dir": "0 0 -1"},
           {"op": "ray", "origin": [6, -14, 6], "dir": [-4, 14, -4]}]
    want = json.loads(json.dumps(ask.ask(scene, qs)))
    got = json.loads(run_cli("ask", scene, "--batch", "-", stdin=json.dumps(qs)).stdout)
    bad = [f"{json.dumps(w['query'])}: " + "; ".join(d[:3]) for w, g in zip(want, got) if (d := same(w, g))]
    print(f"{'ok  ' if not bad and len(want) == len(got) else 'FAIL'} ask GLB meshes: node hierarchy, #part selectors, rigged tube "
          f"({len(want)} answers, {sum(a['ok'] for a in want)} ok)")
    for line in bad[:6]:
        print("     ", line[:500])
    return len(bad) + (len(want) != len(got)), len(want)


def main():
    directory = Path(sys.argv[1])
    only = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == "--only" else None
    everything = "--all" in sys.argv
    failures = total = 0
    for item in fixtures(directory):
        if only and item["name"] != only:
            continue
        if not only and not everything and Path(item["fixture"]).stat().st_size > HUGE:
            # the Python oracle needs tens of minutes on these; the CLI alone is checked below
            done, ms = timed(lambda: run_cli("ask", item["fixture"], "--batch", "-", "--asset-dir", item["asset_dir"], "--no-sandbox",
                                             stdin=json.dumps(SMOKE), timeout=1200))
            try:
                answers = json.loads(done.stdout)
            except ValueError:
                answers = []
            ok = done.returncode in (0, 1) and len(answers) == len(SMOKE) and all(a["ok"] for a in answers[:3])
            total += 1
            failures += not ok
            print(f"{'ok  ' if ok else 'FAIL'} ask {item['name']:<26} cli only ({Path(item['fixture']).stat().st_size / 1e6:.0f} MB of IR): "
                  f"{len(answers)} answers in {ms:.0f} ms, exit {done.returncode}; not compared with Python")
            continue
        text = Path(item["fixture"]).read_text(encoding="utf-8")
        ir = text.partition(STREAM_MARKER + "\n")[0]
        scene = ask.Scene(ir, Path(item["asset_dir"]))
        qs = queries_for(scene)
        view = {"pos": [4.0, -9.0, 3.5], "target": [0.0, 0.0, 1.0], "lens": 35.0}

        def python():
            out = []
            for v, w, h in ((None, 1920, 1080), (view, 1280, 720)):
                cam = scene.make_camera(v, w, h)
                for q in qs:
                    try:
                        out.append({"query": q, "ok": True, **ask.run_query(scene, q, cam)})
                    except (KeyError, ValueError, TypeError, OSError) as error:
                        out.append({"query": q, "ok": False, "error": str(error) if not isinstance(error, KeyError)
                                    else f"missing argument {error.args[0]!r}"})
            return out

        want, py_ms = timed(python)
        want = json.loads(json.dumps(want))
        batch = json.dumps(qs)

        def cli():
            a = run_cli("ask", item["fixture"], "--batch", "-", "--asset-dir", item["asset_dir"], "--no-sandbox", stdin=batch)
            b = run_cli("ask", item["fixture"], "--batch", "-", "--asset-dir", item["asset_dir"], "--no-sandbox", "--view",
                        json.dumps(view), "--w", 1280, "--h", 720, stdin=batch)
            return a, b

        (a, b), ms = timed(cli)
        try:
            got = json.loads(a.stdout) + json.loads(b.stdout)
        except ValueError:
            got = [{"crash": (a.stderr + b.stderr).decode()[-300:], "status": [a.returncode, b.returncode]}]
        bad = []
        if len(got) != len(want):
            bad = [f"{len(want)} python answers, {len(got)} cli answers: {got[:1]}"]
        else:
            for i, (x, y) in enumerate(zip(want, got)):
                d = same(x, y)
                if d:
                    bad.append(f"query {json.dumps(x['query'])}: " + "; ".join(d[:4]))
        total += len(want)
        failures += len(bad)
        oks = sum(x["ok"] for x in want)
        print(f"{'ok  ' if not bad else 'FAIL'} ask {item['name']:<26} {len(want):3d} answers ({oks} ok, {len(want) - oks} errors)"
              f"   cli {ms:8.1f} ms   python {py_ms:9.1f} ms")
        for line in bad[:8]:
            print("     ", line[:600])

    if not only or only == "glb":
        bad, n = glb_scene(directory / "glb")
        failures += bad
        total += n

    # the CLI query syntax and exit statuses
    studio = next(i for i in fixtures(directory) if i["name"] == "door7_shot_cfx")
    for words, status in ((["bounds 3"], 0), (["contact 3 4", "ray '0 0 9' 0,0,-1"], 0), ([], 0), (["bounds nope"], 1),
                          (["bounds"], 2), (["wobble 1"], 2), (["auto_frame 2 0.5"], 0), (["auto_frame 2"], 0)):
        done = run_cli("ask", studio["fixture"], *words)
        try:
            want = ask.ask(Path(studio["fixture"]), [ask.parse_cli_query(w) for w in words] or [{"op": "objects"}])
            want = json.loads(json.dumps(want if len(want) != 1 else want[0]))
            want_err = None
        except ValueError as error:
            want, want_err = None, f"cleverfx ask: {error}"
        if want_err:
            ok = done.returncode == 2 == status and done.stderr.decode().strip() == want_err
        else:
            ok = done.returncode == status and not any(same(x, y) for x, y in zip(*[v if isinstance(v, list) else [v] for v in (want, json.loads(done.stdout))], strict=True))
        total += 1
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} ask cli {words!r} -> exit {done.returncode}"
              + ("" if ok else f"  want {want_err or want!r:.300}  got {done.stdout.decode()[:300]!r} {done.stderr.decode()[:200]!r}"))
    print(f"ask: {failures} failure(s) in {total} checks")
    return int(failures > 0)


if __name__ == "__main__":
    sys.exit(main())
