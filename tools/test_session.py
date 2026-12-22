#!/usr/bin/env python3
"""CleverFX v2 tests: ask oracle, warm session tiers/latency/progressive/cancel/pick, profiles.

Run after ./cleverfx build. `--no-gpu` runs only the ask oracle tests.
"""

import json
import math
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import ask  # noqa: E402
from session import Session  # noqa: E402

FAILURES = []


def check(name, condition, detail=""):
    print(f"{'PASS' if condition else 'FAIL'} {name}{(' — ' + str(detail)) if detail and not condition else ''}")
    if not condition:
        FAILURES.append(name)


SCENE = """# synthetic v2 test scene
sky zenith 0.55 0.65 0.85 nadir 0.18 0.17 0.16
camera pos 0 -6 1.6 target 0 0 0.9 lens 35
material floor lambert col 0.6 0.6 0.6
material red plastic col 0.8 0.1 0.1 rough 0.3
material blue metal col 0.2 0.3 0.9 rough 0.2
material lamp emit emit 6 6 6
box lo -5 -5 -0.5 hi 5 5 0.5 mat floor
sphere c 0 0 1.0 r 0.5 mat red
rbox c 1.6 0.4 0.9 half 0.4 0.4 0.4 r 0.05 mat blue
rect c 0 -1 4 u 1 0 0 v 0 1 0 mat lamp light rad 6 6 6 nocam
"""

CUBE_OBJ = """v -0.5 -0.5 -0.5
v 0.5 -0.5 -0.5
v 0.5 0.5 -0.5
v -0.5 0.5 -0.5
v -0.5 -0.5 0.5
v 0.5 -0.5 0.5
v 0.5 0.5 0.5
v -0.5 0.5 0.5
f 1 3 2
f 1 4 3
f 5 6 7
f 5 7 8
f 1 2 6
f 1 6 5
f 2 3 7
f 2 7 6
f 3 4 8
f 3 8 7
f 4 1 5
f 4 5 8
"""


def write_scene(directory, text, name="scene.cfx"):
    path = Path(directory) / name
    path.write_text(text, encoding="utf-8")
    return path


def query(scene_path, *queries, view=None):
    return ask.ask(scene_path, [ask.parse_cli_query(q) if isinstance(q, str) else q for q in queries], view)


# ------------------------------------------------------------------ ask (no GPU)

def test_ask(work):
    scene = write_scene(work, SCENE)
    (work / "cube.obj").write_text(CUBE_OBJ)
    mesh_scene = write_scene(work, SCENE.replace("rect c", "mesh path \"cube.obj\" pos -1.8 0 1.0 scale 1 1 1 "
                                                  "mat blue\nrect c"), "mesh.cfx")

    b = query(scene, "bounds sphere#0")[0]
    check("ask bounds sphere exact", b["ok"] and b["min"] == [-0.5, -0.5, 0.5] and b["max"] == [0.5, 0.5, 1.5], b)
    b = query(scene, "bounds rbox#0")[0]
    check("ask bounds rbox exact", b["min"] == [1.2, 0.0, 0.5] and b["size"] == [0.8, 0.8, 0.8], b)
    b = query(mesh_scene, "bounds mesh#0")[0]
    check("ask bounds mesh from OBJ", b["min"] == [-2.3, -0.5, 0.5] and b["max"] == [-1.3, 0.5, 1.5], b)
    b = query(scene, "bounds red")[0]
    check("ask material selector", [o["id"] for o in b["objects"]] == ["sphere#0"], b)

    r = query(scene, "ray 0,-5,1 0,1,0")[0]
    check("ask ray hits sphere front", r["hit"] and r["object"]["id"] == "sphere#0"
          and abs(r["distance"] - 4.5) < 1e-6 and r["normal"] == [0.0, -1.0, 0.0], r)
    r = query(scene, "ray 0,0,3 0,0,-1")[0]
    check("ask ray hits sphere top", abs(r["point"][2] - 1.5) < 1e-6 and r["normal"] == [0.0, 0.0, 1.0], r)
    r = query(scene, "ray 3,-3,2 0,0,-1")[0]
    check("ask ray hits floor", r["object"]["id"] == "box#0" and abs(r["distance"] - 1.5) < 1e-6, r)
    r = query(scene, "ray 1.6,-3,0.9 0,1,0")[0]
    check("ask ray hits rounded box", r["object"]["id"] == "rbox#0" and abs(r["point"][1] - 0.0) < 1e-5, r)
    r = query(mesh_scene, "ray -1.8,-5,1.0 0,1,0")[0]
    check("ask ray hits mesh", r["object"]["id"] == "mesh#0" and abs(r["distance"] - 4.5) < 1e-6, r)
    r = query(scene, "ray 0,0,-10 0,0,-1")[0]
    check("ask ray miss", r["ok"] and not r["hit"], r)

    c = query(scene, "contact sphere#0 box#0")[0]
    check("ask contact touching", c["status"] == "touching" and abs(c["gap_m"]) < 1e-5, c)
    floating = write_scene(work, SCENE.replace("sphere c 0 0 1.0", "sphere c 0 0 1.137"), "float.cfx")
    c = query(floating, "contact sphere#0 box#0")[0]
    check("ask contact floating gap 0.137 m", c["status"] == "floating" and abs(c["gap_m"] - 0.137) < 1e-4, c)
    sunk = write_scene(work, SCENE.replace("sphere c 0 0 1.0", "sphere c 0 0 0.93"), "sunk.cfx")
    c = query(sunk, "contact sphere#0 box#0")[0]
    check("ask contact penetration 0.07 m", c["status"] == "penetrating" and abs(c["penetration_m"] - 0.07) < 1e-3, c)
    c = query(mesh_scene, "contact mesh#0 box#0")[0]
    check("ask contact mesh on floor", c["status"] == "touching", c)

    # Screen: the sphere's projected center must land where the camera model puts it.
    s = query(scene, "screen sphere#0")[0]
    cam = ask.Camera((0, -6, 1.6), (0, 0, 0.9), 35)
    cx, cy = cam.project((0, 0, 1.0))
    bx = s["bbox_px"]
    check("ask screen centered on projection", abs((bx[0] + bx[2]) / 2 - cx) < 2 and s["inside_fraction"] == 1.0, s)
    s = query(scene, "screen sphere#0", view=None)[0]
    off = query(scene, {"op": "screen", "object": "sphere#0"},
                view={"pos": [0, -4, 1.0], "target": [1.8, 0, 1.0]})[0]
    check("ask screen detects crop", off["cropped"] and 0 < off["inside_fraction"] < 1, off)

    a = query(scene, "auto_frame sphere#0 0.5")[0]
    roundtrip = query(scene, {"op": "screen", "object": "sphere#0"}, view=a["view"])[0]
    check("ask auto_frame round-trips through screen", abs(roundtrip["fill"] - a["screen"]["fill"]) < 1e-3
          and 0.45 <= roundtrip["fill"] <= 0.5 and roundtrip["inside_fraction"] == 1.0, (a, roundtrip))
    bad = query(scene, "bounds nothing")[0]
    check("ask reports bad selectors", not bad["ok"] and "no object matches" in bad["error"], bad)
    return scene


# ------------------------------------------------------------------ session (GPU)

def gpu_busy():
    out = subprocess.run(["ioreg", "-r", "-d", "1", "-c", "IOAccelerator"], capture_output=True, text=True).stdout
    for part in out.split('"Device Utilization %"=')[1:]:
        return int("".join(ch for ch in part[:3] if ch.isdigit()) or 0)
    return None


def test_session(work, scene):
    s = Session()
    out = work / "frames"
    out.mkdir(exist_ok=True)
    rid = iter(range(1, 10000))

    def render(**kw):
        kw.setdefault("scene", str(scene))
        kw.setdefault("out", str(out / f"f{kw.get('id', 0)}.png"))
        return s.call({"op": "render", "id": next(rid), **kw})

    r = render(profile="fast")
    check("session first render reloads", r["ok"] and r["tier"] == "reloaded" and r["blas_built"] == 4, r)  # box, sphere, rbox, light rect
    png = Path(r["out"]).read_bytes()[:8]
    check("session writes PNG", png == b"\x89PNG\r\n\x1a\n", png)

    # camera tweaks: request-local view override, warm latency
    times = []
    for i in range(7):
        r = render(profile="fast", view={"pos": [0.2 * i - 0.6, -6, 1.6], "target": [0, 0, 0.9]})
        times.append(r["ms"]["total"])
    check("session view override is tier reused", r["tier"] == "reused" and "blas_built" not in r, r)
    med = statistics.median(times[2:])
    busy = gpu_busy()
    check(f"session warm camera tweak < 120 ms (median {med:.1f} ms, GPU busy {busy}%)", med < 120, times)

    edited = scene.read_text().replace("col 0.8 0.1 0.1", "col 0.1 0.8 0.1")
    scene.write_text(edited)
    r = render(profile="fast")
    check("session material edit is tier updated (0 BLAS, no TLAS)", r["tier"] == "updated"
          and r["blas_built"] == 0 and not r["tlas_rebuilt"], r)

    scene.write_text(edited.replace("sphere c 0 0 1.0", "sphere c 0.4 0.3 1.0"))
    r = render(profile="fast")
    check("session move is tier rebuilt_tlas (0 BLAS)", r["tier"] == "rebuilt_tlas" and r["blas_built"] == 0
          and r["tlas_rebuilt"], r)
    check(f"session TLAS rebuild < 2 ms GPU ({r.get('tlas_gpu_ms')} ms)", r.get("tlas_gpu_ms", 99) < 2.0, r)

    scene.write_text(edited.replace("sphere c 0 0 1.0 r 0.5", "sphere c 0.4 0.3 1.1 r 0.6"))
    r = render(profile="fast")
    check("session new shape is tier reloaded (1 BLAS)", r["tier"] == "reloaded" and r["blas_built"] == 1, r)
    scene.write_text(SCENE)
    r = render(profile="fast")
    check("session revert reuses cached BLASes", r["blas_built"] == 0, r)

    # progressive accumulation
    view = {"pos": [0, -6, 1.6], "target": [0, 0, 0.9]}
    a = render(profile="final", spp=4, view=view)
    b = render(profile="final", spp=4, view=view, continue_from=a["id"] if "id" in a else None)
    check("session continue_from accumulates", b["ok"] and b["spp_total"] == 8, b)
    c = render(profile="final", spp=4, view={"pos": [1, -6, 1.6], "target": [0, 0, 0.9]}, continue_from=b["id"])
    check("session continue_from rejects a changed view", not c["ok"] and "continue_from" in c["error"], c)

    # pick vs ask screen
    r = render(profile="fast", view=view)
    sphere_px = ask.Camera(view["pos"], view["target"], 35).project((0, 0, 1.0))
    p = s.call({"op": "pick", "x": int(sphere_px[0]), "y": int(sphere_px[1])})
    check("session pick names the sphere", p["ok"] and p["hit"] and p.get("object", {}).get("id") == "sphere#0", p)
    scr = s.ask({"scene": str(scene), "queries": ["screen sphere#0"], "view": view})["answers"][0]
    err = max(abs(a - b) for a, b in zip(p["bbox_px"], scr["bbox_px"]))
    check(f"session pick bbox matches ask screen within 3 px ({err:.1f})", err <= 3.0, (p["bbox_px"], scr["bbox_px"]))
    sky = s.call({"op": "pick", "x": 960, "y": 5})
    check("session pick sky", sky["ok"] and not sky["hit"], sky)

    # energy conservation of the a-trous exchange (opt-in) on a firefly-prone scene
    vault = s.call({"op": "render", "id": next(rid), "scene": str(ROOT / "examples/kinetic_vault"),
                    "profile": "final", "spp": 4, "atrous": 3, "energy_audit": True, "out": str(out / "vault.png")})
    check(f"a-trous exchange conserves energy (rel {vault.get('energy_rel_err')})",
          vault["ok"] and vault["energy_rel_err"] < 1e-5 and vault["energy_before"] > 0, vault)
    stats = s.call({"op": "stats"})
    check("session stats report caches", stats["ok"] and stats["blas_cached"] >= 4 and stats["hdri_cached"] == 0, stats)

    # respawn after the daemon dies
    s.daemon.proc.kill()
    s.daemon.proc.wait()
    time.sleep(0.2)
    r = render(profile="fast")
    check("session respawns a dead daemon", r["ok"] and r["tier"] == "reloaded", r)
    bad = s.call({"op": "render", "id": next(rid), "scene": str(scene), "profile": "nope", "out": str(out / "x.png")})
    check("session rejects a bad profile without dying", not bad["ok"] and s.daemon.alive(), bad)
    s.close()


def test_cli_session(work, scene):
    """The ./cleverfx session front: JSON lines, async forwarding, supersedes."""
    proc = subprocess.Popen([ROOT / "cleverfx", "session"], cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True)
    lines = [
        {"id": 1, "op": "render", "scene": str(scene), "profile": "fast", "out": str(work / "c1.png")},
        {"id": 2, "op": "render", "scene": str(scene), "profile": "path", "spp": 4096, "out": str(work / "c2.png")},
        {"id": 3, "op": "render", "scene": str(scene), "profile": "fast", "supersedes": 2, "out": str(work / "c3.png")},
        {"id": 4, "op": "ask", "scene": str(scene), "queries": ["bounds sphere#0"]},
    ]
    for line in lines:
        proc.stdin.write(json.dumps(line) + "\n")
    proc.stdin.close()
    replies = {r["id"]: r for r in (json.loads(x) for x in proc.stdout if x.strip()) if "id" in r}  # not the ready line
    proc.wait(timeout=600)
    check("cli session renders", replies.get(1, {}).get("ok"), replies.get(1))
    check("cli session supersedes cancels the long render", replies.get(2, {}).get("cancelled") is True, replies.get(2))
    check("cli session superseding render completes", replies.get(3, {}).get("ok"), replies.get(3))
    check("cli session ask", replies.get(4, {}).get("ok") and
          replies[4]["answers"][0]["min"] == [-0.5, -0.5, 0.5], replies.get(4))
    check("cli session exits cleanly on EOF", proc.returncode == 0, proc.returncode)


def test_profiles(work):
    for profile in ("fast", "final"):
        png = work / f"{profile}.png"
        run = subprocess.run([ROOT / "cleverfx", "render", "examples/kinetic_vault", "--profile", profile,
                              "--frames", "1", "--out", str(work / f"{profile}.mp4"), "--dump-frame", "0", str(png)],
                             cwd=ROOT, capture_output=True, text=True)
        ok = run.returncode == 0 and png.is_file() and f"profile={profile}" in run.stderr
        check(f"render --profile {profile}", ok, run.stderr[-600:])
    run = subprocess.run([ROOT / "cleverfx", "render", "examples/kinetic_vault", "--profile", "final", "--atrous", "2",
                          "--energy-audit", "--frames", "1", "--out", str(work / "audit.mp4")],
                         cwd=ROOT, capture_output=True, text=True)
    rel = [float(line.rsplit("rel ", 1)[1]) for line in run.stderr.splitlines() if "energy audit" in line]
    check("render --atrous energy audit < 1e-5", run.returncode == 0 and rel and max(rel) < 1e-5, run.stderr[-600:])


def main():
    gpu = "--no-gpu" not in sys.argv
    with tempfile.TemporaryDirectory(prefix="cfx-v2-test-") as tmp:
        work = Path(tmp)
        scene = test_ask(work)
        if gpu:
            test_session(work, scene)
            test_cli_session(work, scene)
            test_profiles(work)
    print(f"\n{'ALL PASS' if not FAILURES else f'{len(FAILURES)} FAILED: ' + ', '.join(FAILURES)}")
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
