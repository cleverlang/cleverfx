"""Shared helpers for the host-tool tests: locating the CLI and running it as the launcher does."""
import json
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
CLI = Path(os.environ.get("CFX_CLI", ROOT / "out" / "cleverfx-cli"))


def cli_env(cwd=None):
    env = dict(os.environ)
    env.update({"CLEVER_ROOT": "/", "CFX_CWD": os.path.realpath(cwd or os.getcwd()),
                "CFX_ROOT": os.path.realpath(ROOT)})
    return env


def run_cli(*args, stdin=None, cwd=None, timeout=300):
    """Run the CLI with physical absolute paths visible (CLEVER_ROOT=/). Returns CompletedProcess."""
    data = stdin.encode() if isinstance(stdin, str) else stdin
    return subprocess.run([str(CLI), *map(str, args)], input=data, stdin=None if data is not None else subprocess.DEVNULL,
                          capture_output=True, env=cli_env(cwd), cwd=cwd, timeout=timeout)


def timed(fn):
    t0 = time.perf_counter()
    value = fn()
    return value, (time.perf_counter() - t0) * 1000


def fixtures(directory):
    return json.loads((Path(directory) / "index.json").read_text())


def close(a, b, tol=1e-6):
    """Structural equality with a numeric tolerance (floats are computed by two implementations)."""
    if isinstance(a, bool) or isinstance(b, bool):
        return a is b
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        return abs(a - b) <= tol * max(1.0, abs(a), abs(b))
    if isinstance(a, dict) and isinstance(b, dict):
        return a.keys() == b.keys() and all(close(a[k], b[k], tol) for k in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(close(x, y, tol) for x, y in zip(a, b))
    return a == b


def diff(a, b, path="", tol=1e-6, out=None):
    """Human-readable list of differences between two JSON values."""
    out = [] if out is None else out
    if isinstance(a, dict) and isinstance(b, dict):
        for k in sorted(set(a) | set(b)):
            if k not in a or k not in b:
                out.append(f"{path}.{k}: only in {'python' if k in a else 'cli'}")
            else:
                diff(a[k], b[k], f"{path}.{k}", tol, out)
    elif isinstance(a, list) and isinstance(b, list) and len(a) == len(b):
        for i, (x, y) in enumerate(zip(a, b)):
            diff(x, y, f"{path}[{i}]", tol, out)
    elif not close(a, b, tol):
        out.append(f"{path}: python {a!r} != cli {b!r}")
    return out
