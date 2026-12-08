#!/usr/bin/env python3
"""Benchmark the v2 session daemon and render profiles at 1080p; writes JSON for BENCH_SESSION_FINAL.md.

  python3 tools/bench/bench_session_final.py [--out out/bench/v2.json] [--scenes a,b,c] [--reps N]

Timings are medians. Session times are request -> PNG on disk, measured in this process
around the front end's call (so they include JSON, scene-cache checks and the PNG write).
GPU utilization (ioreg "Device Utilization %") is sampled before each block, because other
jobs may share the GPU.
"""

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tools" / "bench"))
from metrics import compare  # noqa: E402
from session import Session  # noqa: E402
from imgstats import image_stats  # noqa: E402


def gpu_busy():
    out = subprocess.run(["ioreg", "-r", "-d", "1", "-c", "IOAccelerator"], capture_output=True, text=True).stdout
    for part in out.split('"Device Utilization %"=')[1:]:
        return int("".join(ch for ch in part[:3] if ch.isdigit()) or 0)
    return None


def med(values):
    return round(statistics.median(values), 1)


class Bench:
    def __init__(self, out_dir):
        self.s = Session()
        self.n = 0
        self.dir = out_dir

    def render(self, **kw):
        self.n += 1
        kw.setdefault("out", str(self.dir / f"r{self.n}.png"))
        t = time.perf_counter()
        r = self.s.call({"op": "render", "id": self.n, **kw})
        r["wall_ms"] = (time.perf_counter() - t) * 1000
        if not r.get("ok"):
            raise RuntimeError(r)
        return r


def cold_cli(scene, profile, spp, out_png, extra=()):
    t = time.perf_counter()
    run = subprocess.run([str(ROOT / "cleverfx"), "render", scene, "--profile", profile, "--spp", str(spp),
                          "--frames", "1", "--out", str(out_png.with_suffix(".mp4")), "--dump-frame", "0",
                          str(out_png), *extra], cwd=ROOT, capture_output=True, text=True)
    if run.returncode:
        raise RuntimeError(run.stderr[-800:])
    return (time.perf_counter() - t) * 1000


def bench_scene(b, scene, reps, out_dir):
    name = Path(scene).name
    res = {"scene": scene, "gpu_busy_start": gpu_busy()}
    view0 = None
    first = b.render(scene=scene, profile="final", spp=4)
    res["first_request_ms"] = round(first["wall_ms"], 1)
    res["first_request_tier"] = first["tier"]
    # Camera tweaks: request-local view orbiting the scene camera (warm, tier reused).
    cam = b.s.ask({"scene": scene, "queries": ["objects"]})["answers"][0]["camera"]
    pos, tgt = cam["pos"], cam["target"]

    def view(i):
        return {"pos": [pos[0] + 0.02 * (i % 7) - 0.06, pos[1], pos[2] + 0.01 * (i % 5)], "target": tgt,
                "lens": cam["lens"]}

    ref_png = out_dir / f"{name}_ref_path128.png"
    ref = b.render(scene=scene, profile="path", spp=128, view=view(0), out=str(ref_png))
    res["reference"] = {"profile": "path", "spp": 128, "ms": round(ref["wall_ms"], 1)}
    ref_stats = image_stats(ref_png)
    rows = []
    cases = [
        ("fast", 1, {}, "shipped"),
        ("final", 4, {}, "shipped"),
        ("final", 8, {}, "shipped"),
        ("path", 32, {}, "shipped"),
        ("path", 128, {}, "reference"),
        ("final", 4, {"bounce_cap": [1, 2], "atrous": 2}, "as-specified"),
        ("final", 8, {"bounce_cap": [1, 2], "atrous": 2}, "as-specified"),
        ("final", 4, {"bounce_cap": [1, 2]}, "cap only"),
        ("final", 4, {"atrous": 2}, "exchange only"),
    ]
    for profile, spp, extra, label in cases:
        n = reps if spp <= 8 else (max(3, reps // 3) if spp <= 32 else 2)
        busy = gpu_busy()
        times, parts, png = [], [], None
        for i in range(n + 1):  # +1 warm-up for this configuration (OIDN quality switch etc.)
            png = out_dir / f"{name}_{profile}{spp}_{label.replace(' ', '-')}.png"
            r = b.render(scene=scene, profile=profile, spp=spp, view=view(0), out=str(png), **extra)
            if i:
                times.append(r["wall_ms"])
                parts.append(r["ms"])
        q = compare(png, ref_png)
        st = image_stats(png)
        rows.append({
            "profile": profile, "spp": spp, "variant": label, "extra": extra, "n": n, "gpu_busy": busy,
            "wall_ms": med(times), "min_ms": round(min(times), 1),
            "trace_ms": med([p["trace"] for p in parts]), "denoise_ms": med([p["denoise"] for p in parts]),
            "guides_ms": med([p["guides"] for p in parts]), "encode_ms": med([p["encode"] for p in parts]),
            "psnr": q["psnr"], "ssim": q["ssim"],
            "mean_luma_ratio": round(st["mean_luma"] / ref_stats["mean_luma"], 4),
            "fireflies": st["fireflies"], "png": str(png.relative_to(ROOT)),
        })
        print(name, rows[-1], flush=True)
    res["profiles"] = rows

    # Warm camera tweak latency (each request a new view): fast and final.
    for profile, spp in (("fast", 1), ("final", 4)):
        busy = gpu_busy()
        walls, daemon, tiers = [], [], set()
        for i in range(reps * 2):
            r = b.render(scene=scene, profile=profile, spp=spp, view=view(i + 1))
            walls.append(r["wall_ms"])
            daemon.append(r["ms"]["total"])
            tiers.add(r["tier"])
        res[f"camera_tweak_{profile}"] = {"n": len(walls), "gpu_busy": busy, "wall_ms": med(walls),
                                          "min_ms": round(min(walls), 1), "p90_ms": round(sorted(walls)[int(0.9 * len(walls)) - 1], 1),
                                          "daemon_ms": med(daemon), "tiers": sorted(tiers)}
        print(name, profile, res[f"camera_tweak_{profile}"], flush=True)
    return res


def bench_tiers(b, out_dir, reps):
    """IR-level edits on a copy of the studio IR: material, move, new shape."""
    from session import SceneCache
    entry = SceneCache().resolve(str(ROOT / "examples" / "cleverfx_studio"))
    base = Path(entry["cfx"]).read_text()
    work = out_dir / "tiers"
    work.mkdir(exist_ok=True)
    cfx = work / "scene.cfx"
    asset_dir = entry["asset_dir"]
    lines = base.splitlines()
    mat_i = next(i for i, l in enumerate(lines) if l.startswith("material m2 "))
    sph_i = next(i for i, l in enumerate(lines) if l.startswith("rbox c 0.00000 0.00000 0.04600 half 2.57000 1.32000 0.06000 r 0.05500"))

    def variant(kind, k):
        ls = list(lines)
        if kind == "updated":        # material colour: words only, no BLAS/TLAS work
            ls[mat_i] = ls[mat_i].replace("col 0.43000", f"col {0.30 + 0.01 * k:.5f}", 1)
        elif kind == "rebuilt_tlas":  # move: pivot-relative BLAS reused, TLAS rebuilt
            ls[sph_i] = ls[sph_i].replace("c 0.00000", f"c {0.02 * (k + 1):.5f}", 1)
        elif kind == "reloaded":      # new radius: new shape key, one BLAS built
            ls[sph_i] = ls[sph_i].replace("r 0.05500", f"r {0.055 + 0.002 * (k + 1):.5f}", 1)
        return "\n".join(ls) + "\n"

    cam = b.s.ask({"scene": str(ROOT / "examples" / "cleverfx_studio"), "queries": ["objects"]})["answers"][0]["camera"]

    def tweak(k):
        return {"pos": [cam["pos"][0] + 0.01 * (k + 1), cam["pos"][1], cam["pos"][2]], "target": cam["target"],
                "lens": cam["lens"]}

    out = {}
    cfx.write_text(base)
    b.render(scene=str(cfx), asset_dir=asset_dir, profile="fast")
    for kind in ("reused", "updated", "rebuilt_tlas", "reloaded"):
        busy = gpu_busy()
        walls, daemon, scene_ms, tlas, built, tiers = [], [], [], [], [], set()
        for k in range(reps):
            if kind == "reused":
                cfx.write_text(base)
            else:
                cfx.write_text(variant(kind, k))
            r = b.render(scene=str(cfx), asset_dir=asset_dir, profile="fast",
                         view=tweak(k) if kind == "reused" else None)
            walls.append(r["wall_ms"])
            daemon.append(r["ms"]["total"])
            scene_ms.append(r["ms"].get("scene", 0.0))
            tlas.append(r.get("tlas_gpu_ms", 0.0))
            built.append(r.get("blas_built", 0))
            tiers.add(r["tier"])
            if kind != "reused":
                cfx.write_text(base)
                b.render(scene=str(cfx), asset_dir=asset_dir, profile="fast")  # back to base (not timed)
        out[kind] = {"n": reps, "gpu_busy": busy, "wall_ms": med(walls), "daemon_ms": med(daemon),
                     "scene_ms": med(scene_ms), "tlas_gpu_ms": med(tlas), "blas_built": max(built), "tiers": sorted(tiers)}
        print("tier", kind, out[kind], flush=True)
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", default="out/bench/v2.json")
    parser.add_argument("--scenes", default="examples/cleverfx_studio,examples/kinetic_vault,examples/optics_showcase")
    parser.add_argument("--reps", type=int, default=10)
    parser.add_argument("--cold", type=int, default=3)
    args = parser.parse_args()
    out_path = ROOT / args.out
    out_dir = out_path.parent
    out_dir.mkdir(parents=True, exist_ok=True)
    result = {"date": time.strftime("%Y-%m-%d %H:%M"), "resolution": [1920, 1080],
              "device": subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip()}

    # Cold: a fresh `./cleverfx render` process per frame (compile, export, BLAS, PSOs, OIDN init).
    studio = "examples/cleverfx_studio"
    cold = {}
    for profile, spp in (("fast", 1), ("final", 4)):
        busy = gpu_busy()
        walls = [cold_cli(studio, profile, spp, out_dir / f"cold_{profile}.png") for _ in range(args.cold)]
        cold[f"{profile}{spp}"] = {"n": args.cold, "gpu_busy": busy, "wall_ms": med(walls), "min_ms": round(min(walls), 1)}
        print("cold", profile, cold[f"{profile}{spp}"], flush=True)
    result["cold_cli"] = cold

    b = Bench(out_dir)
    t = time.perf_counter()
    b.render(scene=studio, profile="fast")
    result["session_first_render_ms"] = round((time.perf_counter() - t) * 1000, 1)
    result["daemon_startup_ms"] = b.s.daemon.ready.get("startup_ms")
    result["tiers"] = bench_tiers(b, out_dir, max(5, args.reps // 2))
    result["scenes"] = [bench_scene(b, scene, args.reps, out_dir) for scene in args.scenes.split(",")]
    result["stats"] = b.s.call({"op": "stats"})
    b.s.close()
    out_path.write_text(json.dumps(result, indent=1))
    print("wrote", out_path)


if __name__ == "__main__":
    main()
