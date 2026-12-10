#!/usr/bin/env python3
"""Benchmark the cfx-nedo baker: ms per time step and per frame for growing scenes.

Every scene runs `out/nedo_sim sim` (15 NeDO iterations per step, DAT on, 10 substeps per
30 fps frame) and reads the wall-clock split that the baker writes to stats.json. Start it on
an idle GPU:  python3 tools/bench.py [--frames 20] [--json out/bench.json]
"""
import argparse
import json
import subprocess
import tempfile
from pathlib import Path

PLUGIN = Path(__file__).resolve().parents[1]
SILK = {"density": 0.4, "triKe": 20, "triKa": 40, "edgeKe": 0.003, "friction": 0.6}


def sheet(name, res, z, angle=0.0, size=1.0):
    return {"name": name, "sheet": {"size": [size, size], "res": [res, res], "center": [0.1, 0.05, z], "angle": angle}}


def cloth(*bodies):
    return {"name": "silk", "kind": "cloth", "material": SILK, "bodies": list(bodies),
            "physics": {"bodyContactRadius": 0.003}}


ORB = [{"name": "floor", "kind": "floor"},
       {"name": "orb", "kind": "sphere", "radius": 0.2, "pos": [0, 0, 0.2]}]
SCENES = {
    "sheet 32x32 (1.0k verts)": (ORB, [cloth(sheet("a", 32, 0.5))]),
    "sheet 56x56 (3.1k verts)": (ORB, [cloth(sheet("a", 56, 0.5))]),
    "3 sheets 56x56 (9.4k verts)": (ORB, [cloth(sheet("a", 56, 0.5), sheet("b", 56, 0.508, 18), sheet("c", 56, 0.516, 36))]),
    "sheet 100x100 (10k verts)": (ORB, [cloth(sheet("a", 100, 0.5))]),
    "soft ball 1.3k verts / 6k tets": ([{"name": "floor", "kind": "floor"}],
                                       [{"name": "jelly", "kind": "tet",
                                         "material": {"density": 1000, "young": 8e4, "poisson": 0.4, "friction": 0.6},
                                         "physics": {"bodyContactRadius": 0.006, "bodyContactStiffness": 1e4},
                                         "bodies": [{"name": "jelly", "ball": {"radius": 0.12, "res": 10,
                                                                               "center": [0, 0, 0.3], "tilt": [20, 0, 35]}}]}]),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--sim", type=Path, default=PLUGIN / "out/nedo_sim")
    parser.add_argument("--frames", type=int, default=20)
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    rows = []
    with tempfile.TemporaryDirectory() as tmp:
        for name, (colliders, groups) in SCENES.items():
            work = Path(tmp) / str(len(rows))
            work.mkdir()
            spec = {"fps": 30, "substeps": 10, "frames": args.frames, "colliders": colliders, "groups": groups}
            (work / "spec.json").write_text(json.dumps(spec))
            subprocess.run([str(args.sim), "sim", str(work / "spec.json"), str(work / "out")], check=True,
                           stderr=subprocess.DEVNULL)
            stats = json.loads((work / "out/stats.json").read_text())
            g = stats["groups"][0]
            row = {"scene": name, "vertices": g.get("vertices"), "ms_per_step": g["msPerStepWall"],
                   "ms_per_frame": stats["msPerFrameWall"],
                   "gpu_ms_per_step": g["msPerStepGpu"], "detect_ms_per_step": g["msPerStepDetect"],
                   "iterate_wall_ms_per_step": g["msPerStepIterWall"], "pair_upload_ms_per_step": g["msPerStepPairUpload"],
                   "detections": g.get("detections"), "refreshes": g.get("refreshes"),
                   "energy_increase_fraction": g["energyIncreases"] / max(g["energyIterationChecks"], 1),
                   "steps_energy_up": g["stepsEnergyUp"], "steps": g["steps"],
                   "audit": stats["audit"]}
            rows.append(row)
            print(f"{name:32s} {row['ms_per_step']:7.1f} ms/step (gpu {row['gpu_ms_per_step']:.1f}, "
                  f"detect {row['detect_ms_per_step']:.1f})  {row['ms_per_frame']:8.1f} ms/frame  "
                  f"iterations with energy increase {row['energy_increase_fraction']:.1%}, "
                  f"steps ending above their start {row['steps_energy_up']}/{row['steps']}")
    if args.json:
        args.json.write_text(json.dumps(rows, indent=1))


if __name__ == "__main__":
    main()
