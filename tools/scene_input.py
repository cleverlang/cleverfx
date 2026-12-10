"""Evaluate a CleverFX scene package or read its text IR."""

import argparse
import hashlib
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


SIM_LINE = re.compile(r"^#@cleverfx-sim[ \t]+(\S+)[ \t]+(\S+)[ \t]+(\{.*\})[ \t]*$", re.MULTILINE)
SIM_PATH = re.compile(r"^@cleverfx-sim/([^/]+)/([^/?#]+\.cfxdeform)(\?.*)?$")


def sim_plugins():
    """CleverFX v3 simulation plugins: a [cleverfx.plugin] table with kind = "sim" in
    plugins/*/cleverfx-plugin.toml (beside the package's clever.toml, whose compiler rejects
    unknown tables) or, for a compiler that accepts it, in plugins/*/clever.toml itself."""
    import tomllib
    found = {}
    for name in ("clever.toml", "cleverfx-plugin.toml"):  # the sidecar wins
        for manifest in sorted((ROOT / "plugins").glob(f"*/{name}")):
            data = tomllib.loads(manifest.read_text(encoding="utf-8"))
            plugin = data.get("cleverfx", {}).get("plugin", {})
            if plugin.get("kind") == "sim" and plugin.get("id"):
                found[plugin["id"]] = (manifest.parent, plugin)
    return found


def file_sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def prepare_sims(ir, work):
    """Bake the scene's simulations (`#@cleverfx-sim <plugin> <id> <spec>` lines) before rendering.

    Each simulation runs once through its plugin's baker into out/sim-cache/<plugin>/<key>/, keyed
    by the spec, the baker, its GPU kernels and the (pinned, verified) weights, and the
    `@cleverfx-sim/<id>/<body>.cfxdeform` mesh paths are pointed at the baked deform caches."""
    sims = SIM_LINE.findall(ir)
    if not sims:
        return ir
    plugins = sim_plugins()
    baked = {}
    for plugin_id, sim_id, spec_text in sims:
        if plugin_id not in plugins:
            raise ValueError(f"simulation {sim_id!r} needs the {plugin_id!r} plugin (plugins/*/cleverfx-plugin.toml)")
        directory, plugin = plugins[plugin_id]
        baker = directory / plugin["baker"]
        sources = [directory / plugin["build"]] if plugin.get("build") else []
        sources += [p for pattern in ("host/*", "src/gpu/*.clvr") for p in directory.glob(pattern)]
        stale = baker.is_file() and any(p.stat().st_mtime > baker.stat().st_mtime for p in sources if p.is_file())
        if (stale or not baker.is_file()) and plugin.get("build"):
            print(f"cleverfx: building plugin {plugin_id}", file=sys.stderr)
            subprocess.run([str(directory / plugin["build"])], check=True, cwd=directory, stdout=sys.stderr)
        if not baker.is_file():
            raise ValueError(f"plugin {plugin_id}: baker {baker} is missing")
        spec = json.loads(spec_text)
        weights = plugin.get("weights", {})
        if weights:
            path = directory / weights["path"]
            if file_sha256(path) != weights["sha256"]:
                raise ValueError(f"plugin {plugin_id}: {path} does not match its pinned SHA-256")
            spec["weights"] = str(path.resolve())
        key = hashlib.sha256()
        key.update(json.dumps(spec, sort_keys=True).encode())
        for extra in [baker] + sorted(baker.parent.glob("*.metallib")):
            key.update(file_sha256(extra).encode())
        out = ROOT / "out/sim-cache" / plugin_id / f"{sim_id}-{key.hexdigest()[:16]}"
        if not (out / "stats.json").is_file():
            out.mkdir(parents=True, exist_ok=True)
            (out / "spec.json").write_text(json.dumps(spec, indent=1), encoding="utf-8")
            print(f"cleverfx: baking simulation {sim_id!r} with {plugin_id} -> {out}", file=sys.stderr)
            args = [a.replace("{spec}", str(out / "spec.json")).replace("{outdir}", str(out))
                    for a in plugin.get("bake_args", ["{spec}", "{outdir}"])]
            subprocess.run([str(baker)] + args, check=True, stdout=sys.stderr)
        else:
            print(f"cleverfx: simulation {sim_id!r} already baked in {out}", file=sys.stderr)
        baked[sim_id] = out

    def rewrite(match):
        prefix, raw = match.groups()
        path = re.sub(r"\\(.)", r"\1", raw)
        hit = SIM_PATH.match(path)
        if not hit:
            return match.group(0)
        sim_id, name, query = hit.groups()
        if sim_id not in baked:
            raise ValueError(f"mesh {path!r} refers to a simulation that is not in the scene")
        cache = baked[sim_id] / name
        if not cache.is_file():
            raise ValueError(f"simulation {sim_id!r} did not produce {name}")
        text = f"{cache}{query or '?deform=1'}".replace("\\", "\\\\").replace('"', '\\"')
        return f'{prefix}"{text}"'

    ir = MESH_PATH.sub(rewrite, ir)
    return SIM_LINE.sub(lambda m: f"# cleverfx-sim {m.group(1)} {m.group(2)}: baked in {baked[m.group(2)]}", ir)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", type=Path)
    parser.add_argument("work", type=Path)
    args = parser.parse_args()
    try:
        ir, stream = read_scene(args.scene)
        ir = materialize_assets(ir, args.work)
        ir = prepare_sims(ir, args.work)
        ir = prepare_characters(ir, asset_directory(args.scene), args.work)
        (args.work / "scene.cfx").write_text(ir, encoding="utf-8")
        (args.work / "stream.jsonl").write_text(stream, encoding="utf-8")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"cleverfx: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
