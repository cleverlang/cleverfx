#!/usr/bin/env python3
"""`./cleverfx lint | inspect | ask` through the launcher, against the Python tools.

The parity tests call the binary on IR fixtures; this one covers what the launcher adds: every
kind of scene argument (IR file, package directory, src/main.clvr path, standalone .clvr),
--stream, --strict's exit status and --batch on standard input.

  python3 tests/host/test_launcher.py
"""
import json
import subprocess
import sys
from pathlib import Path

from common import ROOT, diff

TOOLS = ROOT / "tools"
SCENES = ["benchmarks/door7_shot.cfx", "examples/kinetic_vault", "examples/kinetic_vault/src/main.clvr",
          "examples/spectral_prism_studio.clvr", "examples/take_bench_rocks1000.clvr"]
failures = checks = 0


def run(*cmd, stdin=None):
    done = subprocess.run([str(c) for c in cmd], input=stdin, capture_output=True, text=True, cwd=ROOT, timeout=900)
    return done.returncode, done.stdout, done.stderr


def check(name, ok, detail=""):
    global failures, checks
    checks += 1
    failures += not ok
    print(f"{'ok  ' if ok else 'FAIL'} launcher {name}" + ("" if ok else f"\n      {str(detail)[:700]}"))


def same_json(name, new, old, tol=2e-4):
    if old[0] not in (0, 1):  # both refuse the scene: same status and message
        return check(name + " (refused alike)", new == old, f"python {old}\ncli {new}")
    try:
        a, b = json.loads(old[1]), json.loads(new[1])
    except ValueError:
        return check(name, False, f"python {old}\ncli {new}")
    d = diff(a, b, tol=tol)
    check(name, new[0] == old[0] and not d, f"exit {old[0]} vs {new[0]}; " + "; ".join(d[:4]))


def main():
    for scene in SCENES:
        same_json(f"lint --json {scene}", run(ROOT / "cleverfx", "lint", scene, "--json"),
                  run(sys.executable, TOOLS / "lint.py", scene, "--json"))
        new, old = run(ROOT / "cleverfx", "lint", scene), run(sys.executable, TOOLS / "lint.py", scene)
        check(f"lint text {scene}", new[:2] == old[:2], f"python {old}\ncli {new}")
        new, old = (run(ROOT / "cleverfx", "inspect", scene), run(sys.executable, TOOLS / "lint.py", scene))
        check(f"inspect {scene}", new[:2] == old[:2], f"python {old}\ncli {new}")
        same_json(f"ask {scene} 'bounds all' 'objects'", run(ROOT / "cleverfx", "ask", scene, "bounds all", "objects"),
                  run(sys.executable, TOOLS / "ask.py", scene, "bounds all", "objects"))

    scene = "benchmarks/door7_shot.cfx"
    new, old = run(ROOT / "cleverfx", "lint", scene, "--strict"), run(sys.executable, TOOLS / "lint.py", scene, "--strict")
    check(f"lint --strict exit status ({old[0]})", new[:2] == old[:2], f"python {old}\ncli {new}")
    batch = json.dumps([{"op": "bounds", "object": 0}, {"op": "ray", "origin": "0 0 9", "dir": "0 0 -1"}, {"op": "nope"}])
    same_json("ask --batch -", run(ROOT / "cleverfx", "ask", scene, "--batch", "-", stdin=batch),
              run(sys.executable, TOOLS / "ask.py", scene, "--batch", "-", stdin=batch))
    stream = ROOT / "out" / "host-launcher-stream.txt"
    stream.parent.mkdir(exist_ok=True)
    stream.write_text('{"f":0,"cam":{"pos":[0,-8,2],"target":[0,0,1]}}\n{"f":1,"cam":{"pos":[0,-7,2],"target":[0,0,1]}}\n')
    same_json("lint --stream FILE", run(ROOT / "cleverfx", "lint", scene, "--stream", stream, "--json"),
              run(sys.executable, TOOLS / "lint.py", scene, "--stream", stream, "--json"))
    new, old = run(ROOT / "cleverfx", "lint", "no/such/scene.cfx"), run(sys.executable, TOOLS / "lint.py", "no/such/scene.cfx")
    check("missing scene fails", new[0] != 0 and old[0] != 0, f"python {old}\ncli {new}")
    print(f"launcher: {failures} failure(s) in {checks} checks")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
