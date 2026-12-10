#!/usr/bin/env python3
"""Solver parity: cfx-nedo's Metal time step vs upstream NeDO's own `Solver` (PyTorch + Warp).

Runs the same scenes through both and compares, step by step, the vertex positions and the
incremental-potential energy after every NeDO iteration. Upstream runs on the CPU (Warp CPU
kernels, the PyTorch LearnedOptimizer instead of the fused Triton kernel), so the comparison
covers what the CPU reference can run: DAT and cloth self-contact need upstream's Triton
detector and are off (they are checked by the penetration audit of `nedo_sim sim` instead).

Scenes
  pinned  cloth sheet hanging from two corners (stretching, bending, inertia, gravity, pins)
  floor   cloth sheet thrown onto the ground (+ body contact and friction)
  ball    tetrahedral ball dropped onto the ground (Stable Neo-Hookean + body contact)

Usage (the venv needs torch, warp-lang, numpy, trimesh, scipy):
  python -I tests/test_solver_parity.py --upstream <nedo clone> --checkpoint <clone>/checkpoints/2026-12-05.pt
"""
import argparse
import json
import math
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

PLUGIN = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PLUGIN / "tools"))
import upstream  # noqa: E402
from convert_weights import load_state, write_weights  # noqa: E402

FPS, SUBSTEPS = 30, 10

SCENES = {
    "pinned": {
        "colliders": [],
        "group": {"name": "g", "kind": "cloth",
                  "material": {"density": 0.4, "triKe": 20, "triKa": 40, "edgeKe": 0.003, "friction": 0.6},
                  "bodies": [{"name": "sheet", "sheet": {"size": [0.5, 0.5], "res": [17, 17], "center": [0, 0, 0.6],
                                                         "angle": 10, "pins": "twoCorners"}}]},
    },
    "floor": {
        "colliders": [{"name": "floor", "kind": "floor"}],
        "group": {"name": "g", "kind": "cloth",
                  "material": {"density": 0.4, "triKe": 20, "triKa": 40, "edgeKe": 0.003, "friction": 0.6},
                  "bodies": [{"name": "sheet", "velocity": [0.3, 0, -0.6],
                              "sheet": {"size": [0.5, 0.5], "res": [17, 17], "center": [0, 0, 0.004], "angle": 0}}]},
    },
    "ball": {
        "colliders": [{"name": "floor", "kind": "floor"}],
        "group": {"name": "g", "kind": "tet",
                  "material": {"density": 1000, "young": 1e5, "poisson": 0.4, "friction": 0.6},
                  "bodies": [{"name": "ball", "velocity": [0.2, 0, -0.8],
                              "ball": {"radius": 0.1, "res": 4, "center": [0, 0, 0.103], "tilt": [20, 0, 35]}}]},
    },
}


def run_metal(sim, weights, scene, frames, iterations, work):
    group = dict(scene["group"])
    group["solver"] = {"iterations": iterations, "dat": 0, "reuseContacts": 0, "restExclusion": 0}
    group["physics"] = {"clothContactStiffness": 0}
    spec = {"fps": FPS, "substeps": SUBSTEPS, "frames": frames, "audit": 0, "trace": 1, "weights": str(weights),
            "colliders": scene["colliders"], "groups": [group]}
    (work / "spec.json").write_text(json.dumps(spec))
    subprocess.run([str(sim), "sim", str(work / "spec.json"), str(work / "out")], check=True,
                   stderr=subprocess.DEVNULL)
    raw = (work / "out/trace.bin").read_bytes()
    n, nf, k, nt = np.frombuffer(raw[:16], "<u4")
    at = 16

    def take(dtype, count):
        nonlocal at
        size = np.dtype(dtype).itemsize * count
        a = np.frombuffer(raw[at:at + size], dtype)
        at += size
        return a
    rest = take("<f4", n * 3).reshape(n, 3)
    faces = take("<u4", nf * 3).reshape(nf, 3)
    flags = take("<u4", n)
    tets = take("<u4", nt * 4).reshape(nt, 4) if nt else None
    steps = []
    while at < len(raw):
        pos = take("<f4", n * 3).reshape(n, 3)
        energy = take("<f8", k + 1)
        steps.append((pos.astype(np.float64), energy))
    return {"rest": rest, "faces": faces, "pinned": (flags & 1) != 0, "tets": tets, "steps": steps}


def run_upstream(nedo, state, scene, model_data, velocity_world, steps, iterations):
    import torch
    import trimesh
    from nedo.config import Material, PhysicsConfig, SolverConfig, TetMaterial
    from nedo.model import ModelBuilder, TetModelBuilder
    from nedo.nn import fused
    from nedo.nn.network import LearnedOptimizer
    from nedo.solver.solver import Solver
    from nedo.state import Control, State

    fused.FusedOptimizer.supports = staticmethod(lambda network: False)  # no Triton on the CPU
    torch.set_grad_enabled(False)
    mat = scene["group"]["material"]
    physics = PhysicsConfig(dt=1.0 / (FPS * SUBSTEPS), gravity=9.81, cloth_contact_stiffness=0.0)
    solver_cfg = SolverConfig(iterations=iterations, cuda_graph=False, dat=False, reuse_contacts=False,
                              initialization="adaptive", rest_exclusion_radius=0.0)
    rest = torch.tensor(model_data["rest"], dtype=torch.float32)
    pinned = torch.tensor(model_data["pinned"])
    if model_data["tets"] is not None:
        tm = TetMaterial(density=mat["density"], young_modulus=mat["young"], poisson_ratio=mat["poisson"],
                         friction=mat["friction"])
        model = TetModelBuilder(rest, torch.tensor(model_data["tets"].astype(np.int64)), pinned=pinned).build(tm, physics)
    else:
        m = Material(density=mat["density"], tri_ke=mat["triKe"], tri_ka=mat["triKa"], edge_ke=mat["edgeKe"],
                     friction=mat["friction"])
        model = ModelBuilder(rest, torch.tensor(model_data["faces"].astype(np.int64)), pinned=pinned).build(m, physics)
    net = LearnedOptimizer(96, 1, 1e-4)
    net.load_state_dict({k: torch.as_tensor(v) for k, v in state.items()})
    net.eval()
    if scene["colliders"]:
        ground = trimesh.creation.box(extents=[4.0, 0.1, 4.0])
        ground.apply_translation([0, -0.05, 0])
        body = torch.tensor(np.asarray(ground.vertices), dtype=torch.float32)
        body_faces = torch.tensor(np.asarray(ground.faces), dtype=torch.long)
    else:
        body = torch.zeros((0, 3))
        body_faces = torch.zeros((0, 3), dtype=torch.long)
    solver = Solver(model, net, body_faces, config=solver_cfg)
    v = np.asarray(velocity_world, np.float32)
    vel = torch.tensor(np.tile([v[0], v[2], -v[1]], (len(rest), 1)), dtype=torch.float32)
    st = State(positions=rest.clone(), velocity=vel)
    control = Control(body_current=body, body_next=body, pin_targets=rest[pinned].clone() if pinned.any() else None)
    out = []
    for _ in range(steps):
        solver.prepare(st, control)
        energies = [float(solver.energy.evaluate(st.candidate, st.inertial, st.positions, st.body_contact,
                                                 cloth_pairs=st.collision_snapshot.contacts)[0])]
        for _ in range(iterations):
            result = solver.iterate(st, control, compute_energy=True)
            energies.append(float(result.energy))
            solver.accept(st, result)
        solver.finish(st)
        out.append((st.positions.double().numpy().copy(), np.array(energies)))
    return out


def compare(metal, ref, rest):
    rows = []
    for k, ((pm, em), (pr, er)) in enumerate(zip(metal, ref)):
        moved = np.abs(pr - rest).max()
        rows.append({"step": k + 1, "pos_max_abs": float(np.abs(pm - pr).max()), "moved": float(moved),
                     "energy_max_rel": float(np.max(np.abs(em - er) / np.maximum(np.abs(er), 1e-12))),
                     "ref_energy_first": float(er[0]), "ref_energy_last": float(er[-1]),
                     "metal_energy_first": float(em[0]), "metal_energy_last": float(em[-1]),
                     # how much of the step's starting energy the iterations removed
                     "ref_descent": float((er[0] - er[-1]) / max(abs(er[0]), 1e-12)),
                     "metal_descent": float((em[0] - em[-1]) / max(abs(em[0]), 1e-12)),
                     "ref_increases": int(np.sum(np.diff(er) > 1e-6 * np.abs(er[:-1]))),
                     "metal_increases": int(np.sum(np.diff(em) > 1e-6 * np.abs(em[:-1])))})
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--upstream")
    parser.add_argument("--checkpoint", required=True, type=Path)
    parser.add_argument("--sim", type=Path, default=PLUGIN / "out/nedo_sim")
    parser.add_argument("--frames", type=int, default=3, help="frames of 10 substeps (+1 initial frame)")
    parser.add_argument("--iterations", type=int, default=15)
    parser.add_argument("--scenes", default="pinned,floor,ball")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    nedo, _ = upstream.load(args.upstream)
    state, config = load_state(args.checkpoint)
    report = {}
    ok = True
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        weights = {}
        for dtype in ("f32", "f16"):
            weights[dtype] = work / f"w.{dtype}bin"
            write_weights(state, config, weights[dtype], dtype)
        for name in args.scenes.split(","):
            scene = SCENES[name]
            body = scene["group"]["bodies"][0]
            velocity = body.get("velocity", [0, 0, 0])
            report[name] = {}
            ref = None
            for dtype in ("f32", "f16"):
                d = work / f"{name}_{dtype}"
                d.mkdir()
                metal = run_metal(args.sim, weights[dtype], scene, args.frames, args.iterations, d)
                if ref is None:
                    ref = run_upstream(nedo, state, scene, metal, velocity, len(metal["steps"]), args.iterations)
                rows = compare(metal["steps"], ref, metal["rest"].astype(np.float64))
                last = rows[-1]
                worst_e = max(r["energy_max_rel"] for r in rows)
                worst_x = max(r["pos_max_abs"] for r in rows)
                # Same start state, same energy: the first iterations of step 1 agree to float
                # rounding; later iterations of contact-heavy steps amplify rounding (the learned
                # optimizer is not contractive there, upstream included), so they are reported only.
                e_m, e_r = metal["steps"][0][1][:4], ref[0][1][:4]
                first_e = float(np.max(np.abs(e_m - e_r) / np.maximum(np.abs(e_r), 1e-12)))
                report[name][dtype] = {"steps": rows, "final_pos_max_abs": last["pos_max_abs"],
                                       "max_pos_abs": worst_x, "max_energy_rel": worst_e,
                                       "step1_first_iterations_energy_rel": first_e, "moved": last["moved"]}
                print(f"{name:7s} {dtype}: {len(rows)} steps, max |dx| {worst_x:.3e} m "
                      f"(moved {last['moved']:.3e} m), step-1 energy rel err (iterations 0-3) {first_e:.2e}, "
                      f"max energy rel err {worst_e:.2e}, "
                      f"iterations with energy increase: metal {sum(r['metal_increases'] for r in rows)} "
                      f"/ upstream {sum(r['ref_increases'] for r in rows)} of {len(rows) * args.iterations}")
                print(f"{'':7s} {dtype}: mean energy descent per step (E0-E15)/|E0|: "
                      f"metal {np.mean([r['metal_descent'] for r in rows]):.4%} "
                      f"/ upstream {np.mean([r['ref_descent'] for r in rows]):.4%}")
                if dtype == "f32":
                    ok &= worst_x <= 1e-4 and first_e <= 1e-4
    if args.json:
        args.json.write_text(json.dumps(report, indent=1))
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
