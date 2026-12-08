"""Evaluate a CleverFX scene package or read its text IR."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from mesh_assets import materialize_assets


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CLEVER = "/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever"
STREAM_MARKER = "===CLEVERFX_STREAM==="
MESH_PATH = re.compile(r'(\bmesh\b[^\n]*?\bpath[ \t]+)"((?:[^"\\\n]|\\.)*)"')
LIPSYNC_FPS = 60
PACKAGE = re.compile(r"^[ \t]*package[ \t]+([A-Za-z_]\w*)[ \t]*(?://[^\r\n]*)?\r?$",
                     re.MULTILINE | re.ASCII)


def write_package(directory, source):
    match = PACKAGE.search(source)
    if match is None:
        raise ValueError("expected a complete .clvr program with a package declaration")
    (directory / "src").mkdir(parents=True)
    (directory / "clever.toml").write_text(
        f"[package]\nname = {json.dumps(match[1])}\n\n[deps]\n"
        f"cleverfx = {{ path = {json.dumps(str(ROOT), ensure_ascii=False)} }}\n",
        encoding="utf-8",
    )
    entry = directory / "src/main.clvr"
    entry.write_text(source, encoding="utf-8")
    return entry


def compile_scene(path, work):
    compiler = os.environ.get("CLEVER_BIN") or DEFAULT_CLEVER
    package = path.parent.parent
    if path.name == "main.clvr" and path.parent.name == "src" and (package / "clever.toml").is_file():
        # Let Clever fingerprint sources and dependencies. A fresh output dir is
        # safe for concurrent requests, and the compiler's artifact cache still hits.
        subprocess.run(
            [compiler, "build", package, "--target", "exe", "--dev", "--no-lock", "-o", work],
            stdout=subprocess.DEVNULL, check=True, timeout=60,
        )
        executables = [f for f in work.iterdir() if f.is_file() and os.access(f, os.X_OK)]
        if len(executables) != 1:
            raise ValueError(f"expected one executable from {package}")
        return executables[0]
    executable = work / "scene"
    subprocess.run(
        [compiler, "c", path, "--exe", "-o", executable],
        stdout=subprocess.DEVNULL, check=True, timeout=60,
    )
    return executable


def read_scene(path):
    path = Path(path).resolve()
    if path.is_dir():
        path = path / "src/main.clvr"
    if not path.is_file():
        raise ValueError(f"scene file does not exist: {path}")
    if path.suffix != ".clvr":
        raw = path.read_text(encoding="utf-8")
    else:
        with tempfile.TemporaryDirectory(prefix="cleverfx-") as scratch:
            work = Path(scratch)
            is_package_main = (path.name == "main.clvr" and path.parent.name == "src" and
                               (path.parent.parent / "clever.toml").is_file())
            if not is_package_main:
                # A standalone scene file (for example examples/shot.clvr inside this
                # repository) compiles as its own package that depends on CleverFX.
                source = path.read_text(encoding="utf-8")
                if PACKAGE.search(source):
                    path = write_package(work / "package", source)
            executable = compile_scene(path, work)
            raw = subprocess.run(
                [executable], stdout=subprocess.PIPE, check=True, timeout=60,
                encoding="utf-8",
            ).stdout
    ir, _, stream = raw.partition(STREAM_MARKER + "\n")
    if not ir.strip():
        raise ValueError(f"no scene IR emitted by {path}")
    return ir, stream


def asset_directory(path):
    path = Path(path).resolve()
    if path.is_dir():
        return path
    if path.suffix == ".clvr" and path.parent.name == "src":
        return path.parent.parent
    return path.parent


def prepare_characters(ir, asset_dir, work):
    """Resolve each rigged character's audio and compute its lipsync curves.

    A character's settings ride on its mesh path as a query (`rig.glb?clip=talk&audio=a.wav&lipsync=1`).
    `lipsync=1` becomes `lipsync=<curves.json>` computed from the audio by tools/lipsync.py; the audio
    paths are listed in work/audio.json for the CLI to mux into the video."""
    audio, count = [], 0

    def rewrite(match):
        nonlocal count
        prefix, raw = match.groups()
        path = re.sub(r"\\(.)", r"\1", raw)
        if "?" not in path:
            return match.group(0)
        file, query = path.split("?", 1)
        params = [kv.split("=", 1) if "=" in kv else [kv, ""] for kv in query.split("&") if kv]
        values = dict(params)
        sound = values.get("audio")
        if sound:
            sound_path = Path(sound) if Path(sound).is_absolute() else Path(asset_dir) / sound
            if not sound_path.is_file():
                raise ValueError(f"character audio does not exist: {sound_path}")
            sound_path = sound_path.resolve()
            values["audio"] = str(sound_path)
            if str(sound_path) not in audio:
                audio.append(str(sound_path))
        if values.get("lipsync", "").lower() in ("1", "true"):
            if not sound:
                raise ValueError(f"character {file}: lipsync needs audio")
            curves = Path(work).resolve() / f"lipsync{count}.json"
            count += 1
            subprocess.run([sys.executable, str(ROOT / "tools/lipsync.py"), str(values["audio"]), str(curves),
                            "--fps", str(LIPSYNC_FPS)], check=True, timeout=600, stdout=sys.stderr)
            values["lipsync"] = str(curves)
        query = "&".join(f"{k}={values[k]}" if values[k] != "" else k for k, _ in params)
        text = f"{file}?{query}".replace("\\", "\\\\").replace('"', '\\"')
        return f'{prefix}"{text}"'

    ir = MESH_PATH.sub(rewrite, ir)
    if audio:
        (Path(work) / "audio.json").write_text(json.dumps(audio), encoding="utf-8")
    return ir


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", type=Path)
    parser.add_argument("work", type=Path)
    args = parser.parse_args()
    try:
        ir, stream = read_scene(args.scene)
        ir = materialize_assets(ir, args.work)
        ir = prepare_characters(ir, asset_directory(args.scene), args.work)
        (args.work / "scene.cfx").write_text(ir, encoding="utf-8")
        (args.work / "stream.jsonl").write_text(stream, encoding="utf-8")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"cleverfx: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
