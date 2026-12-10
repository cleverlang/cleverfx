#!/usr/bin/env python3
"""Evaluate the repository's scenes to raw IR fixtures for the host-tool parity tests.

For every example package, standalone example and .cfx scene, writes
  <out>/<name>.cfx        the IR exactly as the scene program printed it (embedded OBJ
                          blocks, stream marker and NDJSON stream included)
  <out>/index.json        [{"name", "scene" (repo-relative source), "fixture", "asset_dir"}]
The Python tools read the source scene; the CleverLang CLI reads the fixture with
--asset-dir, which is what the `cleverfx` launcher does for a .clvr scene.

  python3 tests/host/make_fixtures.py OUT_DIR [--only NAME ...]
"""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from scene_input import STREAM_MARKER, asset_directory, read_scene  # noqa: E402


def scenes():
    for p in sorted((ROOT / "examples").iterdir()):
        if p.is_dir() and (p / "src/main.clvr").is_file():
            yield p.name, p
        elif p.suffix == ".clvr":
            yield p.stem, p
    for p in sorted(ROOT.glob("benchmarks/*.cfx")) + sorted(ROOT.glob("examples/*/*.cfx")):
        yield p.stem + "_cfx", p


def main():
    out = Path(sys.argv[1]).resolve()
    only = set(sys.argv[3:]) if len(sys.argv) > 2 and sys.argv[2] == "--only" else None
    out.mkdir(parents=True, exist_ok=True)
    index = []
    for name, scene in scenes():
        if only and name not in only:
            continue
        try:
            ir, stream = read_scene(scene)
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            print(f"skip {name}: {error}", file=sys.stderr)
            continue
        fixture = out / f"{name}.cfx"
        fixture.write_text(ir + (STREAM_MARKER + "\n" + stream if stream else ""), encoding="utf-8")
        index.append({"name": name, "scene": str(scene.relative_to(ROOT)), "fixture": str(fixture),
                      "asset_dir": str(asset_directory(scene))})
        print(f"{name}: {len(ir)} bytes IR, {len(stream)} bytes stream", file=sys.stderr)
    (out / "index.json").write_text(json.dumps(index, indent=1))


if __name__ == "__main__":
    main()
