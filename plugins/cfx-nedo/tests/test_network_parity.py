#!/usr/bin/env python3
"""Network parity: the CleverLang/Metal learned optimizer vs upstream PyTorch `LearnedOptimizer`.

Runs one forward pass on a test graph (a 23 x 21 cloth grid, 483 vertices so the last network
tile is partial, with pinned vertices and gradients spanning six decades) and compares every
stage: h0 = input_encoder(features), v = norm1(h0), the MeanGraphBlock output, the normalized
hidden state, the direction head, the per-axis log step scale and the final update.

Three comparisons, as the gate asks:
  A. f16 file on Metal  vs PyTorch with the same dequantized weights   (implementation, < 1e-5)
  B. f32 file on Metal  vs PyTorch with the original f32 checkpoint    (implementation, < 1e-5)
  C. f16 file on Metal  vs PyTorch with the original f32 checkpoint    (quantization, reported)

Usage: tests/test_network_parity.py --upstream PATH/TO/nedo --checkpoint PATH/TO/2026-12-05.pt
"""

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
PLUGIN = HERE.parent
sys.path.insert(0, str(PLUGIN / "tools"))
import upstream  # noqa: E402
from convert_weights import read_weights, write_weights, load_state  # noqa: E402


def grid(nx, ny):
    faces = []
    for j in range(ny - 1):
        for i in range(nx - 1):
            a = j * nx + i
            faces += [[a, a + 1, a + nx], [a + 1, a + nx + 1, a + nx]]
    return np.array(faces)


def build_inputs(seed=7):
    import torch
    rng = np.random.default_rng(seed)
    nx, ny = 23, 21
    n = nx * ny
    faces = grid(nx, ny)
    edges = np.unique(np.sort(np.concatenate([faces[:, [0, 1]], faces[:, [1, 2]], faces[:, [2, 0]]]), axis=1), axis=0)
    pinned = np.zeros(n, dtype=bool)
    pinned[[0, nx - 1, 5 * nx + 7, n - 1]] = True
    # Gradients over six decades, with a few large outliers (soft_clip territory).
    magnitude = 10.0 ** rng.uniform(-3, 3, size=(n, 1))
    grad = rng.normal(size=(n, 3)) * magnitude
    grad[rng.integers(0, n, 5)] *= 300.0
    last_g = rng.normal(size=(n, 3)) * magnitude
    log_scale = np.log(np.array([2e-4, 7e-5, 1.5e-4]))
    last_u = rng.normal(size=(n, 3)) * np.exp(log_scale) * 2.0
    return {"n": n, "edges": edges, "pinned": pinned, "grad": grad.astype(np.float32),
            "last_g": last_g.astype(np.float32), "last_u": last_u.astype(np.float32),
            "log_scale": log_scale.astype(np.float32)}


def torch_forward(nedo, state, data, max_log_scale):
    import torch
    from nedo.nn.network import LearnedOptimizer, MeshGraph, node_features
    from nedo.state import History
    net = LearnedOptimizer(96, 1, 1e-4)
    net.load_state_dict({k: torch.as_tensor(v) for k, v in state.items()})
    net.eval()
    n = data["n"]
    edges = torch.as_tensor(data["edges"].T, dtype=torch.long)
    loops = torch.arange(n).expand(2, -1)
    graph = MeshGraph.build(torch.cat((edges, edges.flip(0), loops), dim=1), n)
    pinned = torch.as_tensor(data["pinned"])
    history = History(torch.as_tensor(data["last_g"])[None], torch.as_tensor(data["last_u"])[None],
                      torch.as_tensor(data["log_scale"]).reshape(1, 1, 3))
    gradient = torch.as_tensor(data["grad"])[None]
    with torch.no_grad():
        features, raw = node_features(gradient=gradient, history=history, pinned=pinned)
        f = features.flatten(0, 1)
        h0 = net.input_encoder(f)
        block = net.blocks[0]
        v = block.norm1(h0)
        y = block(h0, graph)
        hidden = net.output_norm(y)
        direction = torch.tanh(net.direction_head(hidden))
        update, new_history = net(gradient=gradient, history=history, pinned=pinned, graph=graph)
        controller = net.scale_controller(hidden.mean(dim=0, keepdim=True))[0]
    log_scale = new_history.log_scale.reshape(3).numpy()
    return {"h0": h0.numpy(), "v": v.numpy(), "block": y.numpy(), "hidden": hidden.numpy(),
            "direction": direction.numpy(), "update": update[0].numpy(), "log_scale": log_scale,
            "history_log_scale": np.minimum(log_scale, max_log_scale), "controller": controller.numpy(),
            "graph": (graph.row_ptr.numpy().astype(np.uint32), graph.neighbors.numpy().astype(np.uint32))}


def metal_forward(sim, weights, data, graph, max_log_scale, work):
    n = data["n"]
    row_ptr, neighbors = graph
    f4 = lambda a: np.concatenate([a, np.zeros((n, 1), np.float32)], axis=1).astype("<f4").tobytes()
    blob = b"NTST" + struct.pack("<2I", n, len(neighbors)) + struct.pack("<4f", *data["log_scale"], max_log_scale)
    blob += f4(data["grad"]) + f4(data["last_g"]) + f4(data["last_u"])
    blob += data["pinned"].astype("<u4").tobytes() + row_ptr.astype("<u4").tobytes() + neighbors.astype("<u4").tobytes()
    src, dst = work / "net_in.bin", work / "net_out.bin"
    src.write_bytes(blob)
    subprocess.run([str(sim), "net-test", str(weights), str(src), str(dst)], check=True)
    out = np.frombuffer(dst.read_bytes(), dtype="<f4")
    at = 0

    def take(count, shape=None):
        nonlocal at
        a = out[at:at + count]
        at += count
        return a.reshape(shape) if shape else a
    res = {"rms": take(1)[0], "log_scale": take(3), "history_log_scale": take(3), "controller": take(3),
           "direction": take(n * 3, (n, 3)), "h0": take(n * 96, (n, 96)), "v": take(n * 96, (n, 96)),
           "block": take(n * 96, (n, 96)), "hidden": take(n * 96, (n, 96)), "update": take(n * 3, (n, 3))}
    assert at == out.size
    return res


def compare(ref, got):
    rows = {}
    for key in ("h0", "v", "block", "hidden", "direction", "controller", "log_scale", "history_log_scale", "update"):
        r, g = np.asarray(ref[key], np.float64), np.asarray(got[key], np.float64)
        err = np.abs(r - g)
        scale = np.abs(r).max()
        rows[key] = {"max_abs": float(err.max()), "max_rel_to_peak": float(err.max() / max(scale, 1e-30)),
                     "peak": float(scale)}
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--upstream")
    parser.add_argument("--checkpoint", required=True, type=Path)
    parser.add_argument("--sim", type=Path, default=PLUGIN / "out/nedo_sim")
    parser.add_argument("--weights", type=Path, default=PLUGIN / "weights/nedo_weights_v1.f16bin")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    nedo, _ = upstream.load(args.upstream)
    data = build_inputs()
    max_log_scale = float(np.log(0.5 * 0.85 * 0.02))
    original, config = load_state(args.checkpoint)
    dequant, header = read_weights(args.weights)
    report = {"weights": str(args.weights), "weights_dtype": header["dtype"], "vertices": data["n"]}
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        f32 = work / "nedo_weights_v1.f32bin"
        write_weights(original, config, f32, "f32")
        ref_f32 = torch_forward(nedo, original, data, max_log_scale)
        ref_f16 = torch_forward(nedo, {k: v.reshape(original[k].shape) for k, v in dequant.items()}, data, max_log_scale)
        got_f16 = metal_forward(args.sim, args.weights, data, ref_f32["graph"], max_log_scale, work)
        got_f32 = metal_forward(args.sim, f32, data, ref_f32["graph"], max_log_scale, work)
        report["A_f16_metal_vs_f16_torch"] = compare(ref_f16, got_f16)
        report["B_f32_metal_vs_f32_torch"] = compare(ref_f32, got_f32)
        report["C_f16_metal_vs_f32_torch"] = compare(ref_f32, got_f16)
    ok = True
    for name in ("A_f16_metal_vs_f16_torch", "B_f32_metal_vs_f32_torch"):
        for key, row in report[name].items():
            if row["max_rel_to_peak"] > 1e-5 and row["max_abs"] > 1e-5:
                ok = False
    report["pass"] = ok
    text = json.dumps(report, indent=1)
    print(text)
    if args.json:
        args.json.write_text(text)
    for name in ("A_f16_metal_vs_f16_torch", "B_f32_metal_vs_f32_torch", "C_f16_metal_vs_f32_torch"):
        worst = max(report[name].items(), key=lambda kv: kv[1]["max_rel_to_peak"])
        print(f"{name}: worst {worst[0]} max_abs {worst[1]['max_abs']:.3e} rel {worst[1]['max_rel_to_peak']:.3e}",
              file=sys.stderr)
    print("PASS" if ok else "FAIL", file=sys.stderr)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
