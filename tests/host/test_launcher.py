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
import tempfile
from pathlib import Path

from common import ROOT, diff

TOOLS = ROOT / "tools"
SCENES = ["benchmarks/door7_shot.cfx", "examples/kinetic_vault", "examples/kinetic_vault/src/main.clvr",
          "examples/spectral_prism_studio.clvr", "examples/take_bench_rocks1000.clvr"]
OUTSIDE = SCENES[-1]  # reads ../out/takes, outside its own folder: refused unless the sandbox is off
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


SANDBOX_CHECK = """set -euo pipefail
eval "$(sed -n '/^sandbox_check() {/,/^}/p' cleverfx)"
nm() { echo ' U _sandbox_init' | sed "s/_sandbox_init/$SYMBOL/"; seq 40000; }
strings() { echo "$PROFILE"; seq 40000 | sed 's/.*/(allow file-ioctl)/' | head -n "$FORBIDDEN"; }
sandbox_check scene
"""


def sandbox(symbol="_sandbox_init", profile="(version 1)(deny default)", forbidden=0):
    script = SANDBOX_CHECK.replace("$SYMBOL", symbol).replace("$PROFILE", profile).replace("$FORBIDDEN", str(forbidden))
    return run("bash", "-c", script)


def test_sandbox_check():
    """The check of a compiled scene, on symbol tables too long for a pipe to hold: a `grep -q` that
    stops reading at its first match must not turn into a refusal, or worse, into a pass."""
    good = [sandbox()[0] for _ in range(20)]
    check("sandbox check accepts a confined scene every time", good == [0] * 20, good)
    for name, bad, words in (("no _sandbox_init", {"symbol": "_other"}, "missing kernel Seatbelt profile"),
                             ("no profile", {"profile": ""}, "missing kernel Seatbelt profile"),
                             ("one forbidden capability", {"forbidden": 1}, "forbidden capability"),
                             ("many forbidden capabilities", {"forbidden": 40000}, "forbidden capability")):
        got = [sandbox(**bad) for _ in range(5)]
        check(f"sandbox check refuses {name}", all(g[0] == 1 and words in g[2] for g in got), got[0])


def render_failures():
    """A live renderer that dies must fail the render; one that says what it cannot do may hand over to classic."""
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        copy, png = d / "cleverfx", d / "still.png"
        (d / "out").mkdir()
        for item in ROOT.iterdir():  # this checkout, but with a stand-in for out/cleverfx-live
            if item.name not in ("out", "cleverfx", ".git"):
                (d / item.name).symlink_to(item)
        for item in (ROOT / "out").iterdir():
            if item.name != "cleverfx-live":
                (d / "out" / item.name).symlink_to(item)
        copy.write_bytes((ROOT / "cleverfx").read_bytes())
        copy.chmod(0o755)
        live = d / "out" / "cleverfx-live"
        render = [copy, "render", ROOT / "benchmarks/door7_shot.cfx", "--w", 64, "--h", 36, "--spp", 1, "--frames", 1, "--out", png]
        loaded = 'read -r a; echo \'{"ok":true}\'; read -r b; '
        for name, body in (("dies while loading", "echo boom >&2; exit 7"), ("dies while rendering", loaded + "echo boom >&2; exit 7"),
                           ("reports failure without a reason", loaded + 'echo \'{"ok":false}\'; echo boom >&2; exit 7')):
            live.write_text("#!/bin/bash\n" + body + "\n")
            live.chmod(0o755)
            code, _, err = run(*render)
            check(f"live {name}: fails, says why", code != 0 and "exit status 7" in err and "boom" in err
                  and "classic renderer (" not in err and not png.exists(), f"exit {code}\n{err}")
        live.write_text("#!/bin/bash\n" + loaded + 'echo \'{"ok":false,"error":"no such feature","ms":1}\'\n')
        code, _, err = run(*render)
        check("live refuses with a reason: classic takes over", code == 0 and "classic renderer (" in err
              and "no such feature" in err and png.exists(), f"exit {code}\n{err}")


def main():
    test_sandbox_check()
    for command in (["lint", OUTSIDE, "--json"], ["ask", OUTSIDE, "bounds all"]):
        code, out, err = run(ROOT / "cleverfx", *command)
        check(f"{command[0]} refuses assets outside the scene's folder", code == 2 and not out and "sandbox:" in err, (code, out, err))
    for scene in SCENES:
        free = ["--no-sandbox"] if scene == OUTSIDE else []
        same_json(f"lint --json {scene}", run(ROOT / "cleverfx", "lint", scene, "--json", *free),
                  run(sys.executable, TOOLS / "lint.py", scene, "--json"))
        new, old = run(ROOT / "cleverfx", "lint", scene, *free), run(sys.executable, TOOLS / "lint.py", scene)
        check(f"lint text {scene}", new[:2] == old[:2], f"python {old}\ncli {new}")
        new, old = (run(ROOT / "cleverfx", "inspect", scene, *free), run(sys.executable, TOOLS / "lint.py", scene))
        check(f"inspect {scene}", new[:2] == old[:2], f"python {old}\ncli {new}")
        same_json(f"ask {scene} 'bounds all' 'objects'", run(ROOT / "cleverfx", "ask", scene, "bounds all", "objects", *free),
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
    render_failures()
    print(f"launcher: {failures} failure(s) in {checks} checks")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
