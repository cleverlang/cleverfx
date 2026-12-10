#!/usr/bin/env python3
"""`cleverfx-cli ask` against tools/ask.py: the same query batch on every repository scene.

Batches cover objects, bounds, screen, ray, contact and auto_frame over a spread of objects,
plus selector forms and error cases. Answers must agree structurally, with numbers equal to
a tolerance (both sides round, so a last-digit rounding flip is allowed for).

  python3 tests/host/test_ask.py FIXTURE_DIR [--only NAME]
"""
import json
import sys
from pathlib import Path

from common import diff, fixtures, run_cli, timed

import ask  # noqa: E402  (tools/)
from scene_input import STREAM_MARKER  # noqa: E402

TOL = 2e-4  # values are rounded to 4..6 places; iterative queries (contact, auto_frame) differ in the last ulps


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


def main():
    directory = Path(sys.argv[1])
    only = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == "--only" else None
    failures = total = 0
    for item in fixtures(directory):
        if only and item["name"] != only:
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
            a = run_cli("ask", item["fixture"], "--batch", "-", "--asset-dir", item["asset_dir"], stdin=batch)
            b = run_cli("ask", item["fixture"], "--batch", "-", "--asset-dir", item["asset_dir"], "--view",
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
                d = diff(x, y, tol=TOL)
                if d:
                    bad.append(f"query {json.dumps(x['query'])}: " + "; ".join(d[:4]))
        total += len(want)
        failures += len(bad)
        oks = sum(x["ok"] for x in want)
        print(f"{'ok  ' if not bad else 'FAIL'} ask {item['name']:<26} {len(want):3d} answers ({oks} ok, {len(want) - oks} errors)"
              f"   cli {ms:8.1f} ms   python {py_ms:9.1f} ms")
        for line in bad[:8]:
            print("     ", line[:600])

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
            ok = done.returncode == status and not diff(want, json.loads(done.stdout), tol=TOL)
        total += 1
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} ask cli {words!r} -> exit {done.returncode}"
              + ("" if ok else f"  want {want_err or want!r:.300}  got {done.stdout.decode()[:300]!r} {done.stderr.decode()[:200]!r}"))
    print(f"ask: {failures} failure(s) in {total} checks")
    return int(failures > 0)


if __name__ == "__main__":
    sys.exit(main())
