"""Import the upstream NeDO reference (https://github.com/zhojyu/nedo) on a CPU-only Mac.

Upstream needs CUDA for its fused Triton inference and its hash-grid detector, but the pieces
the parity tests need run on CPU: the PyTorch `LearnedOptimizer` (nedo/nn/network.py) and the
Warp energy kernels (nedo/energy). This module stubs `triton` (imported by nedo/nn/fused.py and
nedo/collision/hash*.py, never called here) and routes Warp launches to the CPU device.

Point NEDO_UPSTREAM (or `--upstream`) at a checkout: `git clone https://github.com/zhojyu/nedo`.
"""

import os
import sys
import types
from pathlib import Path


def load(upstream=None):
    root = Path(upstream or os.environ.get("NEDO_UPSTREAM", "")).resolve()
    if not (root / "nedo" / "nn" / "network.py").is_file():
        raise SystemExit("set NEDO_UPSTREAM (or --upstream) to a checkout of https://github.com/zhojyu/nedo")
    for name in ("triton", "triton.language", "triton.language.extra", "triton.language.extra.cuda",
                 "triton.language.extra.cuda.libdevice"):
        sys.modules.setdefault(name, types.ModuleType(name))
    triton = sys.modules["triton"]
    triton.jit = lambda fn=None, **_: fn if fn is not None else (lambda g: g)
    triton.cdiv = lambda a, b: -(-a // b)
    triton.next_power_of_2 = lambda n: 1 << max(0, int(n - 1).bit_length())
    sys.modules["triton.language"].constexpr = lambda value: value
    if str(root) not in sys.path:
        sys.path.insert(0, str(root))
    import warp as wp
    import nedo.warp_utils as warp_utils

    def launch(self, kernel, count, inputs, *, device=None):
        wp.launch(kernel, count, inputs=[warp_utils._to_warp_arg(v) for v in inputs], device="cpu")

    warp_utils.KernelLauncher.launch = launch
    wp.config.quiet = True
    wp.init()
    import nedo
    return nedo, root
