#!/usr/bin/env python3
"""`cleverfx-cli lint` against tools/lint.py on every repository scene.

Both read the same raw IR fixture (tests/host/make_fixtures.py); the JSON reports must be
equal: counts, GPU word estimate, issue codes, counts and the first fix message of each code.

  python3 tests/host/test_lint.py FIXTURE_DIR
A few scenes read assets outside their folder, which only `--no-sandbox` allows; test_launcher.py checks
that the sandbox, on by default, refuses them.
"""
import json
import sys
from pathlib import Path

from common import ROOT, close, diff, fixtures, run_cli, timed

import lint  # noqa: E402  (tools/)
from scene_input import STREAM_MARKER  # noqa: E402

BAD = [  # (name, IR, expected message fragment)
    ("unknown-statement", "frobnicate 1 2\n", "unknown statement 'frobnicate'"),
    ("unknown-key", 'material m plastic col 1 1 1\nsphere c 0 0 0 r 1 mat m wobble 3\n', "unknown sphere key 'wobble'"),
    ("missing-key", 'material m plastic col 1 1 1\nsphere r 1 mat m\n', "sphere requires 'c'"),
    ("undeclared", "sphere c 0 0 0 r 1 mat nope\n", "declare material 'nope' before use"),
    ("needs-values", 'material m plastic col 1 1\n', "'col' needs 3 value(s)"),
    ("bad-number", 'material m plastic rough abc\n', "could not convert string to float: 'abc'"),
    ("open-group", "group lo 0 0 0 hi 1 1 1\n", "close group with 'end'"),
    ("quote", 'material m plastic col "1 1 1\n', "No closing quotation"),
    ("shutter", "camera pos 0 0 0 target 1 0 0 shutter 2\n", "shutter must be between 0 and 1"),
    ("orthographic", "camera pos 0 0 0 target 1 0 0 ortho 4\n", "orthographic cameras are not rendered yet"),
    ("mesh-missing", 'material m plastic\nmesh path "nope.obj" mat m\n', "mesh asset does not exist: 'nope.obj'"),
]


def python_lint(text, asset_dir, frames=None):
    ir, _, stream = text.partition(STREAM_MARKER + "\n")
    return lint.inspect(ir, stream.splitlines() if stream.strip() else None, frames, Path(asset_dir))


def main():
    directory = Path(sys.argv[1])
    failures = 0
    for item in fixtures(directory):
        text = Path(item["fixture"]).read_text(encoding="utf-8")
        try:
            want, py_ms = timed(lambda: python_lint(text, item["asset_dir"]))
        except ValueError as error:
            want, py_ms = {"error": str(error)}, 0.0
        done, ms = timed(lambda: run_cli("lint", item["fixture"], "--json", "--asset-dir", item["asset_dir"], "--no-sandbox"))
        if done.returncode == 2:
            got = {"error": done.stderr.decode().strip().removeprefix("cleverfx: ")}
        else:
            got = json.loads(done.stdout)
        ok = close(want, got)
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} lint {item['name']:<28} cli {ms:8.1f} ms   python {py_ms:8.1f} ms   "
              f"{got.get('primitives', '-')} prims, {len(got.get('issues', []))} issue codes")
        if not ok:
            for line in diff(want, got)[:12]:
                print("     ", line)

    # --frames on a camera move, and text mode
    studio = next(i for i in fixtures(directory) if i["name"] == "door7_shot_cfx")
    text = Path(studio["fixture"]).read_text()
    want = python_lint(text, studio["asset_dir"], 5)
    got = json.loads(run_cli("lint", studio["fixture"], "--json", "--frames", "5").stdout)
    ok = close(want, got)
    failures += not ok
    print(f"{'ok  ' if ok else 'FAIL'} lint --frames 5")

    work = directory / "bad"
    work.mkdir(exist_ok=True)
    for name, ir, fragment in BAD:
        path = work / f"{name}.cfx"
        path.write_text(ir)
        try:
            lint.inspect(ir, None, None, work)
            want = None
        except ValueError as error:
            want = str(error)
        done = run_cli("lint", path, "--json")
        got = done.stderr.decode().strip().removeprefix("cleverfx: ")
        ok = done.returncode == 2 and want == got and fragment in got
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} lint error {name:<18} {got!r}" + ("" if ok else f"   python: {want!r}"))

    # stream validation
    base = 'material m plastic col 1 1 1\nsphere c 0 0 2 r 1 mat m light rad 1 1 1\n'
    for name, frame, fragment in [
        ("stream-index", '{"objs":[{"i":5}]}', "objs.i must be a valid primitive index"),
        ("stream-vec", '{"objs":[{"i":0,"pos":[1,2]}]}', "expected 3 numbers"),
        ("stream-scale", '{"objs":[{"i":0,"scale":[0,1,1]}]}', "scale must be invertible"),
        ("stream-exposure", '{"exposure":0}', "exposure must be positive"),
        ("stream-cam", '{"cam":3}', "cam must be an object"),
    ]:
        path = work / f"{name}.cfx"
        path.write_text(base + STREAM_MARKER + "\n" + frame + "\n")
        try:
            lint.inspect(base, [frame], None, work)
            want = None
        except ValueError as error:
            want = str(error)
        done = run_cli("lint", path, "--json")
        got = done.stderr.decode().strip().removeprefix("cleverfx: ")
        ok = done.returncode == 2 and want == got and fragment in got
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} lint error {name:<18} {got!r}" + ("" if ok else f"   python: {want!r}"))

    # --strict exit status and the text report
    path = work / "strict.cfx"
    path.write_text("material m plastic col 1 1 1\nmaterial unused plastic\nsphere c 0 0 2 r 1 mat m\n")
    done = run_cli("lint", path, "--strict")
    ok = done.returncode == 1 and b"unused (1)" in done.stdout and b"dark (1)" in done.stdout
    failures += not ok
    print(f"{'ok  ' if ok else 'FAIL'} lint --strict exit 1 with issues: {done.stdout.decode().splitlines()[0]}")
    print(f"lint: {failures} failure(s)")
    return int(failures > 0)


if __name__ == "__main__":
    sys.exit(main())
