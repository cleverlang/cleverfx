#!/usr/bin/env python3
"""One-time converter: NeDO PyTorch checkpoint (.pt) -> nedo_weights_v1 binary.

The runtime (host/nedo_sim, the CleverLang kernels) never touches Python or PyTorch; it reads
this file. Run once with any PyTorch install:

    python3 tools/convert_weights.py nedo/checkpoints/2026-12-05.pt weights/nedo_weights_v1.f16bin
    python3 tools/convert_weights.py nedo/checkpoints/2026-12-05.pt out/nedo_weights_v1.f32bin --dtype f32

The checkpoint is loaded with `weights_only=True` (tensors only, no pickled code).

File layout (little-endian):

  offset  size  field
  0       8     magic "NEDOW001"
  8       4     u32 version = 1
  12      4     u32 dtype: 1 = IEEE f16, 2 = IEEE f32
  16      4     u32 width (96)
  20      4     u32 depth (1)
  24      4     u32 tensor count (24)
  28      4     u32 parameter count (113574)
  32      4     u32 table offset (96)
  36      4     u32 data offset (64-byte aligned)
  40      4     u32 data bytes
  44      4     f32 initial_scale (network.initial_scale, 1e-4)
  48      16    reserved (zero)
  64      32    SHA-256 of the data block
  96      64*T  tensor table: name[48] (NUL padded), u32 element offset (from data start),
                u32 element count, u32 rows, u32 cols (PyTorch layout: Linear weight is
                [out][in] row-major, vectors have rows = count, cols = 1)
  data          tensors in state_dict order, each in PyTorch row-major layout
"""

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

import numpy as np

MAGIC = b"NEDOW001"
HEADER = 64
TABLE = 96
ENTRY = 64
ORDER = [
    "input_encoder.0.weight", "input_encoder.0.bias",
    "input_encoder.2.weight", "input_encoder.2.bias",
    "blocks.0.norm1.weight", "blocks.0.norm1.bias",
    "blocks.0.projection.weight", "blocks.0.projection.bias",
    "blocks.0.norm2.weight", "blocks.0.norm2.bias",
    "blocks.0.mlp.0.weight", "blocks.0.mlp.0.bias",
    "blocks.0.mlp.2.weight", "blocks.0.mlp.2.bias",
    "output_norm.weight", "output_norm.bias",
    "direction_head.0.weight", "direction_head.0.bias",
    "direction_head.2.weight", "direction_head.2.bias",
    "scale_head.0.weight", "scale_head.0.bias",
    "scale_head.2.weight", "scale_head.2.bias",
]


def load_state(path):
    import torch
    checkpoint = torch.load(path, map_location="cpu", weights_only=True)
    config = checkpoint["config"]["network"]
    state = {k: v.detach().cpu().float().numpy() for k, v in checkpoint["network"].items()}
    return state, config


def write_weights(state, config, out, dtype):
    if config.get("width") != 96 or config.get("depth") != 1:
        raise ValueError(f"expected the width-96, depth-1 NeDO network, got {config}")
    if sorted(state) != sorted(ORDER):
        raise ValueError(f"unexpected tensors: {sorted(set(state) ^ set(ORDER))}")
    np_dtype = np.float16 if dtype == "f16" else np.float32
    code = 1 if dtype == "f16" else 2
    table = bytearray()
    blocks = []
    offset = 0
    for name in ORDER:
        tensor = state[name]
        rows = tensor.shape[0]
        cols = tensor.shape[1] if tensor.ndim == 2 else 1
        data = np.ascontiguousarray(tensor, dtype=np.float32).astype(np_dtype)
        if not np.all(np.isfinite(data)):
            raise ValueError(f"{name} does not fit {dtype}")
        encoded = name.encode()
        table += encoded + b"\0" * (48 - len(encoded))
        table += struct.pack("<4I", offset, data.size, rows, cols)
        blocks.append(data.astype("<" + data.dtype.str[1:]).tobytes())
        offset += data.size
    payload = b"".join(blocks)
    data_offset = (TABLE + len(table) + 63) // 64 * 64
    header = MAGIC + struct.pack("<9If", 1, code, 96, 1, len(ORDER), offset, TABLE, data_offset,
                                 len(payload), float(config.get("initial_scale", 1e-4)))
    header += b"\0" * (HEADER - len(header))
    digest = hashlib.sha256(payload).digest()
    blob = header + digest + bytes(table)
    blob += b"\0" * (data_offset - len(blob)) + payload
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(blob)
    return {
        "file": str(out),
        "dtype": dtype,
        "parameters": offset,
        "bytes": len(blob),
        "data_sha256": digest.hex(),
        "file_sha256": hashlib.sha256(blob).hexdigest(),
    }


def read_weights(path):
    """Return ({name: float32 array in PyTorch layout}, header dict); validates the SHA-256."""
    blob = Path(path).read_bytes()
    if blob[:8] != MAGIC:
        raise ValueError(f"{path}: not a nedo_weights_v1 file")
    version, code, width, depth, count, params, table, data_offset, data_bytes, scale = \
        struct.unpack_from("<9If", blob, 8)
    payload = blob[data_offset:data_offset + data_bytes]
    if hashlib.sha256(payload).digest() != blob[64:96]:
        raise ValueError(f"{path}: data SHA-256 mismatch")
    dtype = np.dtype("<f2") if code == 1 else np.dtype("<f4")
    values = np.frombuffer(payload, dtype=dtype).astype(np.float32)
    state = {}
    for i in range(count):
        entry = blob[table + i * ENTRY: table + (i + 1) * ENTRY]
        name = entry[:48].rstrip(b"\0").decode()
        offset, size, rows, cols = struct.unpack_from("<4I", entry, 48)
        array = values[offset:offset + size]
        state[name] = array.reshape(rows, cols) if cols > 1 else array.copy()
    return state, {"version": version, "dtype": "f16" if code == 1 else "f32", "width": width,
                   "depth": depth, "parameters": params, "initial_scale": scale}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("checkpoint", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--dtype", choices=("f16", "f32"), default="f16")
    args = parser.parse_args()
    state, config = load_state(args.checkpoint)
    info = write_weights(state, config, args.output, args.dtype)
    info["source"] = str(args.checkpoint)
    info["source_sha256"] = hashlib.sha256(args.checkpoint.read_bytes()).hexdigest()
    roundtrip, _ = read_weights(args.output)
    info["max_abs_quantization_error"] = float(max(np.abs(roundtrip[k] - state[k].reshape(roundtrip[k].shape)).max()
                                                  for k in ORDER))
    print(json.dumps(info, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
