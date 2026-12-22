#!/usr/bin/env python3
"""Plugin SDK tests: manifest validation, SHA-256 asset pins, discovery through `spec` and MCP,
the capability sandbox, scaffolding, and the cfx-example-wave plugin end to end.

No GPU and no built renderer needed: python3 tools/test_plugin_sdk.py [name ...]
"""

import hashlib
import http.server
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, str(Path(__file__).resolve().parent))

import plugin_discover as pd  # noqa: E402
from scene_input import read_scene  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
CLEVER = os.environ.get("CLEVER_BIN") or pd.DEFAULT_CLEVER
WAVE = ROOT / "plugins" / "cfx-example-wave"
SCENE = WAVE / "example"
LONG = 1800  # seconds; the compiler shares this machine with other lanes' test suites

GOOD = (WAVE / "clever.toml").read_text(encoding="utf-8")
BARE = "\n".join(line[2:].strip() if line.startswith("#:") else line for line in GOOD.splitlines()) + "\n"
BAD = """[package]
name = "bad"
[cleverfx.plugin]
name = "Bad Name"
version = "1.0"
kind = ["sim", "warp"]
gpu = ["rtx"]
caps = ["Gpu"]
foo = 1
[[cleverfx.plugin.assets]]
path = "../escape.bin"
url = "ftp://host/x"
sha256 = "ABCDEF"
[[cleverfx.plugin.ask]]
query = "two words"
[deps]
name = "ignored"
"""
FIXTURES = {
    "example (#: prefixed)": GOOD,
    "example (bare tables)": BARE,
    "every rule broken": BAD,
    "kind as one string": '#: [cleverfx.plugin]\n#: name = "one"\n#: version = "1.2.3"\n#: api = 1\n#: kind = "pass"\n',
    "wrong api": '[cleverfx.plugin]\nname = "old"\nversion = "0.0.1"\napi = 7\nkind = ["oracle"]\n',
    "ask without oracle": '[cleverfx.plugin]\nname = "q"\nversion = "0.0.1"\napi = 1\nkind = ["sim"]\n'
                          '[[cleverfx.plugin.ask]]\nquery = "q.x"\ndoc = "x"\n',
    "assets without the block": '[[cleverfx.plugin.assets]]\npath = "a.bin"\nurl = "https://h/a.bin"\n'
                                f'sha256 = "{"0" * 64}"\n',
    "unknown cleverfx table": '[cleverfx.plugin]\nname = "t"\nversion = "0.0.1"\napi = 1\nkind = ["sim"]\n'
                              '[cleverfx.extra]\nx = 1\n',
    "no block": '[package]\nname = "plain"\n\n[deps]\ncleverfx = { path = "../.." }\n',
    "comment after value": '[cleverfx.plugin] # the block\nname = "c" # its name\nversion = "0.0.1"\napi = 1\n'
                           'kind = ["geometry", "shader"] # two kinds\ndoc = "a # inside a string"\n',
}


def run(cmd, timeout=LONG, **kwargs):
    return subprocess.run([str(part) for part in cmd], capture_output=True, text=True, timeout=timeout, **kwargs)


def served(path):
    """The address of this file's folder behind a web server that lives as long as the test."""
    class Quiet(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a): super().__init__(*a, directory=str(path.parent))
        def log_message(self, *a): pass
    web = http.server.HTTPServer(("127.0.0.1", 0), Quiet)
    threading.Thread(target=web.serve_forever, daemon=True).start()
    return f"http://127.0.0.1:{web.server_port}/{path.name}"


def cli(*args, **kwargs):
    return run([ROOT / "cleverfx", *args], **kwargs)


def build(package, out):
    done = run([CLEVER, "build", package, "--target", "exe", "--dev", "--no-lock", "-o", out])
    if done.returncode != 0:
        return done, None
    return done, next((f for f in Path(out).iterdir() if f.is_file() and os.access(f, os.X_OK)), None)


_checker = {}


def checker(work):
    """The CleverLang manifest checker (tools/plugin_manifest), built once."""
    if "exe" not in _checker:
        done, exe = build(ROOT / "tools" / "plugin_manifest", Path(work) / "checker")
        assert exe, done.stderr
        _checker["exe"] = exe
    return _checker["exe"]


def copy_plugin(work, name="wave"):
    """A private copy of cfx-example-wave and its example scene, with absolute dependency paths."""
    target = Path(work) / name
    shutil.copytree(WAVE, target)
    for toml, deps in ((target / "clever.toml", {"cleverfx": ROOT}),
                       (target / "example" / "clever.toml", {"cleverfx": ROOT})):
        text = toml.read_text(encoding="utf-8")
        for dep, path in deps.items():
            start = text.index(f"{dep} = {{ path = ")
            end = text.index("}", start)
            text = text[:start] + f'{dep} = {{ path = {json.dumps(str(path))} ' + text[end:]
        toml.write_text(text, encoding="utf-8")
    return target


# ── Tests ───────────────────────────────────────────────────────────────────

def test_manifest_rules(work):
    """Python's validator: every rule, with its message."""
    manifest, errors = pd.parse_manifest(GOOD)
    assert errors == [] and manifest["name"] == "cfx-example-wave" and manifest["kind"] == ["sim", "oracle"], errors
    assert manifest["api"] == 1 and manifest["caps"] == [] and manifest["gpu"] == [], manifest
    assert [pin["path"] for pin in manifest["assets"]] == ["assets/ripple_profile.bin"], manifest
    assert [decl["query"] for decl in manifest["ask"]] == ["wave.energy", "wave.peak", "wave.stability"]
    assert pd.parse_manifest(BARE) == (manifest, []), "bare and #: spellings must agree"
    assert pd.parse_manifest(FIXTURES["no block"]) == (None, [])

    _, errors = pd.parse_manifest(BAD)
    for want in ("name: expected [a-z][a-z0-9-]*, at most 64 bytes", "version: expected MAJOR.MINOR.PATCH",
                 "api: required", "kind: unknown kind warp", "gpu: unknown capability rtx",
                 "caps: unknown capability Gpu", "unknown key foo",
                 "assets[0].path: expected a relative path inside the package",
                 "assets[0].url: expected https:// or http://",
                 "assets[0].sha256: expected 64 lowercase hex digits",
                 "ask[0].query: expected a name without spaces", "ask: only an oracle plugin declares queries"):
        assert want in errors, (want, errors)
    assert len(errors) == 12, errors
    for path, good in (("a/b.bin", True), ("../a", False), ("/abs", False), ("a//b", False), ("a/./b", False),
                       ("a\\b", False), ("", False), ("a/..", False), (".hidden/x", True)):
        assert pd.package_path_ok(path) is good, path
    return f"{len(errors)} rule violations reported for the broken manifest"


def test_manifest_parity(work):
    """CleverLang's parsePluginManifest and Python's parse_manifest give one answer per fixture."""
    exe = checker(work)
    for label, text in FIXTURES.items():
        done = run([exe, "manifest"], input=text)
        assert done.returncode == 0, (label, done.stderr)
        clvr = json.loads(done.stdout)
        manifest, errors = pd.parse_manifest(text)
        assert clvr["found"] == (manifest is not None), (label, clvr)
        assert sorted(clvr["errors"]) == sorted(errors), (label, clvr["errors"], errors)
        if manifest is None:
            continue
        for key in ("name", "version", "api", "kind", "gpu", "caps", "doc", "assets", "ask"):
            assert clvr[key] == manifest[key], (label, key, clvr[key], manifest[key])
    return f"{len(FIXTURES)} fixtures agree"


def test_sha256_parity(work):
    """The CleverLang SHA-256 against hashlib, across the padding boundaries."""
    exe = checker(work)
    sizes = (0, 1, 3, 55, 56, 57, 63, 64, 65, 119, 120, 4096, 100003)
    for size in sizes:
        blob = bytes((i * 131 + size) % 251 for i in range(size))
        done = subprocess.run([str(exe), "sha256"], input=blob, capture_output=True, timeout=LONG)
        assert done.stdout.decode().strip() == hashlib.sha256(blob).hexdigest(), size
    assert subprocess.run([str(exe), "sha256"], input=b"abc", capture_output=True, timeout=LONG).stdout.decode().strip() \
        == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    return f"{len(sizes)} message sizes match hashlib"


def test_registry(work):
    """PluginRegistry and verifyAssetPin, run in CleverLang."""
    done = run([checker(work), "registry"], stdin=subprocess.DEVNULL)
    lines = done.stdout.split("\n")[:-1]
    assert done.returncode == 0 and len(lines) == 12 and all(line.endswith(" ok") for line in lines), done.stdout
    return f"{len(lines)} registry and pin rules hold"


def test_hooks(work):
    """useMaterialShader, useVolumeShader and addPostPass: slots, records, per-frame overlays."""
    done = run([checker(work), "hooks"], stdin=subprocess.DEVNULL)
    assert done.returncode == 0, done.stderr
    ir, _, rest = done.stdout.partition("===STREAM===\n")
    records = pd.plugin_records(ir)
    shaders = [record for record in records if record["op"] == "shader"]
    assert [(r["plugin"], r["kind"], r["slot"]) for r in shaders] == \
        [("tint", "material", 16), ("tint", "material", 17), ("fog", "volume", 18)], shaders
    assert [r.get("mat") for r in shaders] == ["m0", "m1", None], "each material instance has its own fallback"
    assert shaders[2]["aabb"] == [0.0, 1.0, 3.0, 2.0, 3.0, 5.0], "the volume box follows the enclosing at()"
    assert shaders[2]["kernel"] == "fogDensity" and shaders[2]["params"][0] == 0.4, shaders[2]
    passes = [record for record in records if record["op"] == "pass"]
    assert [(p["stage"], p["order"], p["name"], p["kernel"], p["writes"]) for p in passes] == \
        [("beforeTonemap", 0, "bloom", "tintBloom", "bloom"), ("afterTonemap", 1, "grain", "tintGrain", "color")], passes
    assert ir.count("overlay bar ") == 1, "outside animate, onFrameReady draws on every frame"
    lines = rest.splitlines()
    frames = [json.loads(line) for line in lines[:2]]
    assert [frame["overlay"][0]["progress"] for frame in frames] == [0.0, 0.5], "inside animate, once per frame"
    assert lines[2:] == ["default-material ok", "volume-density ok", "default-volume ok", "mat-handles ok"], lines[2:]
    summary = pd.record_summary(records)
    assert {p["name"]: p["kinds"] for p in summary["plugins"]} == {"tint": ["shader", "pass"], "fog": ["shader"]}
    return "3 material-ID slots from 16, 2 frame-graph passes, CPU kernel meanings"


def test_asset_pins(work):
    """A pinned asset is verified, a tampered one fails, a missing one is fetched and re-verified."""
    plugin = copy_plugin(work, "pins")
    asset = plugin / "assets" / "ripple_profile.bin"
    original = asset.read_bytes()
    loaded = pd.load_plugin(plugin)
    assert loaded["errors"] == [] and loaded["assets"][0]["status"] == "verified", loaded

    asset.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))  # same size, one bit flipped
    loaded = pd.load_plugin(plugin)
    assert loaded["assets"][0]["status"].startswith("sha256 mismatch"), loaded["assets"]
    assert any("sha256 mismatch" in error for error in loaded["errors"]), loaded["errors"]
    done = cli("plugin", "validate", plugin)
    assert done.returncode == 1 and "sha256 mismatch" in done.stdout, done.stdout + done.stderr

    asset.write_bytes(original + b"\0")
    assert pd.load_plugin(plugin)["assets"][0]["status"].startswith("size mismatch")

    asset.unlink()
    loaded = pd.load_plugin(plugin)
    assert loaded["assets"][0]["status"] == "missing" and loaded["errors"] == [] and loaded["warnings"], loaded

    # fetch from a mirror: the pin decides what lands in the package
    mirror = Path(work) / "mirror.bin"
    mirror.write_bytes(original)
    toml = plugin / "clever.toml"
    text = toml.read_text(encoding="utf-8")
    url = "https://example.invalid/cfx-example-wave/ripple_profile.bin"
    assert url in text
    toml.write_text(text.replace(url, served(mirror)), encoding="utf-8")
    done = cli("plugin", "fetch", plugin)
    assert done.returncode == 0 and "fetched" in done.stdout, done.stdout + done.stderr
    assert asset.read_bytes() == original and pd.load_plugin(plugin)["assets"][0]["status"] == "verified"
    assert "verified" in cli("plugin", "fetch", plugin).stdout  # already there: nothing downloaded

    asset.unlink()
    mirror.write_bytes(original[:-1] + b"\x7f")  # the mirror now serves something else
    done = cli("plugin", "fetch", plugin)
    assert done.returncode == 2 and "sha256 mismatch" in done.stderr, done.stdout + done.stderr
    assert not asset.exists() and not asset.with_name(asset.name + ".part").exists(), "a bad download must not land"

    try:
        pd.asset_file(plugin, {"path": "../outside.bin"})
    except ValueError:
        pass
    else:
        raise AssertionError("a pin may not leave the package")
    (plugin / "assets" / "link").symlink_to(Path(work))
    try:
        pd.asset_file(plugin, {"path": "assets/link/outside.bin"})
    except ValueError:
        pass
    else:
        raise AssertionError("a pin may not leave the package through a link")
    return "verified, tampered, resized, missing, fetched, refused download, path escape"


def test_spec_discovery(work):
    """`./cleverfx spec SCENE` appends the scene's plugins; without a scene it is SPEC.md."""
    base = (ROOT / "SPEC.md").read_text(encoding="utf-8")
    assert cli("spec").stdout == base
    assert cli("spec", ROOT / "examples" / "kinetic_vault").stdout == base, "a scene without plugins adds nothing"
    done = cli("spec", SCENE)
    assert done.returncode == 0 and done.stdout.startswith(base), done.stderr
    section = done.stdout[len(base):]
    for want in ("## Plugins of this scene", "### cfx-example-wave 0.1.0 (sim, oracle)", "`import cfx_example_wave.*`",
                 "simulate(sim, frames, fps)", "oracle(plugin)", "impl SimPlugin, OraclePlugin for WaveSim",
                 "data WaveSim(n: U32 = 10u32", "// A damped wave pool of", "fun WaveSim.energy(&this): F32",
                 "sandbox caps = []", "assets/ripple_profile.bin (verified)", "- `wave.energy`: energy:",
                 "- `wave.stability`:"):
        assert want in section, (want, section)
    assert "ERROR" not in section and "WARNING" not in section and "private" not in section, section
    assert cli("spec", SCENE / "src" / "main.clvr").stdout == done.stdout, "a package's main.clvr is the same scene"

    listed = cli("plugin", "list", SCENE, "--json", "--no-budget")
    report = json.loads(listed.stdout)
    assert listed.returncode == 0 and report["ok"] and report["plugins"][0]["sandbox"] == "caps = []", report
    assert report["plugins"][0]["assets"][0]["status"] == "verified", report
    everything = json.loads(cli("plugin", "list", "--json").stdout)
    assert "cfx-example-wave" in [plugin["name"] for plugin in everything["plugins"]], everything
    return f"{len(section.splitlines())} lines of plugin reference appended"


def test_example_end_to_end(work):
    """cfx-example-wave: registration records, solver-driven frames, oracle answers, lint."""
    ir, stream = read_scene(SCENE)
    records = pd.plugin_records(ir)
    ops = [(record["op"], record.get("kind")) for record in records]
    assert ops[:2] == [("use", "sim"), ("use", "oracle")] and ops.count(("fact", None)) == 4, ops
    assert records[0]["frames"] == 72 and records[0]["fps"] == 24 and records[0]["substeps"] == 4, records[0]
    manifest, _ = pd.parse_manifest(GOOD)
    assert {record["plugin"] for record in records} == {manifest["name"]}
    assert {record["version"] for record in records} == {manifest["version"]}
    baked = [record["query"] for record in records if record["op"] == "fact"]
    assert baked[:3] == [decl["query"] for decl in manifest["ask"]], "the manifest lists what the oracle declares"
    docs = {record["query"]: record.get("doc") for record in records if record["op"] == "fact"}
    assert all(docs[decl["query"]] == decl["doc"] for decl in manifest["ask"]), docs

    frames = [json.loads(line) for line in stream.splitlines()]
    assert len(frames) == 72 and all(len(frame["objs"]) == 100 for frame in frames), len(frames)
    assert all(list(frame)[:3] == ["frame", "time", "cam"] for frame in frames), "camera precedes the poses"
    centre = [frame["objs"][55]["pos"][2] for frame in frames]
    assert abs(centre[0] - 0.4988) < 0.001, centre[0]           # the initial bump, half a cell off its peak
    assert min(centre) < -0.05 and centre != sorted(centre), "the pool oscillates"
    assert abs(centre[-1]) < abs(centre[0]), "damping takes energy out"
    first, second = (frames[i]["objs"][55]["pos"][2] for i in (0, 1))
    assert first != second, "the solver steps between frames"

    lint = json.loads(cli("lint", SCENE, "--json").stdout)
    assert (lint["primitives"], lint["frames"], lint["issues"]) == (101, 72, []), lint
    assert lint["plugins"] == [{"name": "cfx-example-wave", "version": "0.1.0", "kinds": ["sim", "oracle"]}], lint

    asked = cli("ask", SCENE, "plugin wave.energy", "plugin wave.stability", "plugin wave.height 5 5",
                "plugin wave.nope", "plugin")
    answers = json.loads(asked.stdout)
    energy, stability, height, nope, everything = answers
    assert energy["ok"] and energy["plugin"] == "cfx-example-wave" and 0 < energy["answer"]["energy"] < 50, energy
    assert abs(energy["answer"]["time"] - 71 / 24) < 1e-3, energy
    assert stability["answer"]["stable"] is True and 0 < stability["answer"]["courant"] < 0.7072, stability
    assert height["ok"] and abs(height["answer"]["height"] - centre[-1]) < 1e-4, (height, centre[-1])
    assert not nope["ok"] and "wave.energy" in nope["error"], nope
    assert everything["ok"] and set(everything["facts"]) >= {"wave.energy", "wave.peak", "wave.stability"}, everything
    return f"72 frames, 100 bodies, energy {energy['answer']['energy']:.3f}, courant {stability['answer']['courant']:.4f}"


def test_oracle_lint(work):
    """An OraclePlugin error fails a strict lint; a warning is a note."""
    plugin = copy_plugin(work, "lint")
    main = plugin / "example" / "src" / "main.clvr"
    source = main.read_text(encoding="utf-8")
    assert "WaveSim(n = 10u32, mat = steel)" in source
    toml = plugin / "example" / "clever.toml"
    toml.write_text(toml.read_text(encoding="utf-8").replace('path = ".."', f'path = {json.dumps(str(plugin))}'),
                    encoding="utf-8")
    main.write_text(source.replace("WaveSim(n = 10u32, mat = steel)",
                                   "WaveSim(n = 6u32, speed = 60.0f32, amp = 0.0f32, mat = steel)"), encoding="utf-8")
    done = cli("lint", plugin / "example", "--json", "--strict")
    result = json.loads(done.stdout)
    assert done.returncode == 1, done.stdout
    assert [issue["code"] for issue in result["issues"]] == ["plugin:wave-unstable"], result
    assert "[cfx-example-wave]" in result["issues"][0]["fix"], result
    assert [note["code"] for note in result["notes"]] == ["plugin:wave-flat"], result
    answer = json.loads(cli("ask", plugin / "example", "plugin wave.stability").stdout)
    assert answer["answer"]["stable"] is False and answer["answer"]["courant"] > 0.7072, answer
    return f"wave-unstable fails --strict (courant {answer['answer']['courant']:.2f}), wave-flat is a note"


def test_sandbox(work):
    """`caps = []` on the dependency: the compiler refuses a plugin that takes a capability."""
    plugin = copy_plugin(work, "sandbox")
    scene = plugin / "example"
    toml = scene / "clever.toml"
    toml.write_text(toml.read_text(encoding="utf-8").replace('path = ".."', f'path = {json.dumps(str(plugin))}'),
                    encoding="utf-8")
    done = cli("plugin", "list", scene, "--json")
    assert done.returncode == 0 and json.loads(done.stdout)["ok"], done.stdout + done.stderr

    # The plugin grows a function that wants the filesystem, and the scene hands it over.
    wave = plugin / "src" / "wave.clvr"
    wave.write_text(wave.read_text(encoding="utf-8") +
                    '\nfun waveSnoop(fs: &mut Fs): U64 {\n  val p = b"secrets.txt"\n  fs.size(p)\n}\n', encoding="utf-8")
    main = scene / "src" / "main.clvr"
    source = main.read_text(encoding="utf-8")
    head = "  val (sout, _, _, _, _, _, _, _) = io\n  var out = sout\n"
    assert head in source
    main.write_text(source.replace(head, "  val (sout, _, _, fs0, _, _, _, _) = io\n  var out = sout\n"
                                         "  var fs = fs0\n  val leaked = waveSnoop(fs)\n"), encoding="utf-8")
    done = cli("plugin", "list", scene, "--json")
    report = json.loads(done.stdout)
    assert done.returncode == 1 and not report["ok"], report
    assert any("capability budget" in error and "`Fs`" in error and "waveSnoop" in error for error in report["errors"]), \
        report["errors"]
    lint = cli("lint", scene, "--json")
    assert lint.returncode != 0, "the sandboxed scene must not evaluate"

    # Granting Fs lets it build, and discovery says the grant exceeds the manifest.
    toml.write_text(toml.read_text(encoding="utf-8").replace("caps = []", 'caps = ["Fs"]'), encoding="utf-8")
    done = cli("plugin", "list", scene, "--json")
    report = json.loads(done.stdout)
    assert done.returncode == 0 and report["errors"] == [], report
    assert any("is granted Fs" in warning for warning in report["plugins"][0]["warnings"]), report["plugins"][0]
    assert cli("plugin", "list", scene, "--strict", "--no-budget").returncode == 1

    # No budget at all: a warning that names the fix.
    text = toml.read_text(encoding="utf-8").replace(', caps = ["Fs"]', "")
    assert "caps" not in pd.tomllib.loads(text)["deps"]["cfx_example_wave"]
    toml.write_text(text, encoding="utf-8")
    report = pd.discover(scene)
    assert report["plugins"][0]["sandbox"] == "none", report["plugins"][0]
    assert any("no capability budget" in warning for warning in report["plugins"][0]["warnings"])
    assert "WARNING: dependency cfx_example_wave has no capability budget" in pd.spec(scene)
    return "budget violation refused by the compiler; over-grant and missing budget reported"


def test_gpu_capabilities(work):
    """A plugin that needs a GPU capability the device lacks is an error."""
    plugin = copy_plugin(work, "gpu")
    toml = plugin / "clever.toml"
    toml.write_text(toml.read_text(encoding="utf-8").replace("#: gpu = []", '#: gpu = ["compute", "ray_query", "f16"]'),
                    encoding="utf-8")
    saved = os.environ.get("CLEVERFX_GPU_CAPS")
    try:
        os.environ["CLEVERFX_GPU_CAPS"] = "compute,ray_query,f16"
        assert pd.load_plugin(plugin)["errors"] == []
        os.environ["CLEVERFX_GPU_CAPS"] = "compute"
        errors = pd.load_plugin(plugin)["errors"]
        assert errors == ["gpu: this device lacks ray_query, f16"], errors
    finally:
        if saved is None:
            del os.environ["CLEVERFX_GPU_CAPS"]
        else:
            os.environ["CLEVERFX_GPU_CAPS"] = saved
    return "missing ray_query and f16 reported"


def test_scaffold(work):
    """`./cleverfx plugin init` for every kind: valid manifest, compiles, lints clean."""
    parent = Path(work) / "scaffold"
    parent.mkdir()
    cases = [(kind, f"my-{kind}") for kind in pd.KINDS] + [(",".join(pd.KINDS), "my-kit")]
    for kinds, name in cases:
        done = cli("plugin", "init", name, "--kind", kinds, "--dir", parent)
        assert done.returncode == 0, done.stderr
        plugin = parent / name
        loaded = pd.load_plugin(plugin)
        assert loaded["errors"] == [] and loaded["kind"] == kinds.split(","), (name, loaded["errors"])
        report = pd.discover(plugin / "example")
        assert pd.ok(report) and report["plugins"][0]["sandbox"] == "caps = []", (name, report)
        assert not report["plugins"][0]["warnings"], report["plugins"][0]["warnings"]
        lint = cli("lint", plugin / "example", "--json")
        assert lint.returncode == 0, (name, lint.stderr[-1500:])
        result = json.loads(lint.stdout)
        assert result["issues"] == [] and result["plugins"][0]["name"] == name, (name, result)
        want = sorted(kinds.split(","), key=pd.KINDS.index)
        assert sorted(result["plugins"][0]["kinds"], key=pd.KINDS.index) == want, (name, result["plugins"])
        if "oracle" in kinds:
            answer = json.loads(cli("ask", plugin / "example", f"plugin {name}.headroom").stdout)
            assert answer["ok"] and answer["answer"]["headroom"] == 230.0, answer
        if kinds == ",".join(pd.KINDS):
            ir, stream = read_scene(plugin / "example")
            records = pd.plugin_records(ir)
            shader = next(record for record in records if record["op"] == "shader")
            assert shader["slot"] == 16 and shader["kind"] == "material" and shader["kernel"] == "myKitShaderMask", shader
            assert shader["params"][0] == 8.0 and shader["mat"].startswith("m"), shader
            passes = [record for record in records if record["op"] == "pass"]
            assert [(p["stage"], p["name"], p["kernel"]) for p in passes] == \
                [("beforeTonemap", "vignette", "myKitPassGain")], passes
            geometry = next(record for record in records if record.get("kind") == "geometry")
            assert (geometry["vertices"], geometry["triangles"]) == (18, 6), geometry  # flat-shaded: 3 per face
            assert 'overlay text text "my-kit"' in ir, "onFrameReady draws through the overlay"
            assert len(stream.splitlines()) == 48, "the sim scaffold animates"
    assert cli("plugin", "init", "Bad_Name", "--kind", "sim", "--dir", parent).returncode == 2
    assert cli("plugin", "init", "my-sim", "--kind", "sim", "--dir", parent).returncode == 2, "no overwrite"
    assert cli("plugin", "init", "other", "--kind", "warp", "--dir", parent).returncode == 2
    return f"{len(cases)} scaffolds validate, compile and lint clean"


class Mcp:
    def __init__(self, process):
        self.process, self.id = process, 0

    def request(self, method, params=None):
        self.id += 1
        message = {"jsonrpc": "2.0", "method": method, "id": self.id, **({"params": params} if params else {})}
        self.process.stdin.write(json.dumps(message).encode() + b"\n")
        self.process.stdin.flush()
        assert select.select([self.process.stdout], [], [], LONG)[0], f"{method} timed out"
        reply = json.loads(self.process.stdout.readline())
        assert reply["id"] == self.id and "error" not in reply, reply
        return reply["result"]

    def call(self, name, args=None):
        return self.request("tools/call", {"name": name, "arguments": args or {}})


def test_mcp_discovery(work):
    """The MCP server: `spec` with a scene carries its plugins, `ask` answers plugin queries."""
    scene = str(SCENE.relative_to(ROOT))
    with subprocess.Popen([ROOT / "cleverfx", "mcp"], cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL) as process:
        try:
            client = Mcp(process)
            client.request("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                          "clientInfo": {"name": "plugin-sdk-test", "version": "1"}})
            listing = client.request("tools/list")
            size = len(json.dumps(listing, separators=(",", ":")).encode())
            assert size < 2400, f"tool schema exceeds the byte-level token bound: {size}"
            assert [tool["name"] for tool in listing["tools"]] == [
                "spec", "inspect", "preview", "render", "render_view", "pick", "ask", "live"]
            base = (ROOT / "SPEC.md").read_text(encoding="utf-8")
            assert client.call("spec")["content"][0]["text"] == base
            with_plugins = client.call("spec", {"path": scene})
            text = with_plugins["content"][0]["text"]
            assert not with_plugins["isError"] and text == pd.spec(SCENE), text[-600:]
            assert "### cfx-example-wave 0.1.0 (sim, oracle)" in text and "- `wave.energy`" in text
            inspected = client.call("inspect", {"path": scene})
            assert inspected["structuredContent"]["plugins"][0]["name"] == "cfx-example-wave", inspected
            asked = client.call("ask", {"path": scene, "queries": [{"op": "plugin", "name": "wave.peak"},
                                                                   {"op": "plugin"}]})
            answers = asked["structuredContent"]["answers"]
            assert not asked["isError"] and answers[0]["answer"]["cells"] == 100.0, asked
            assert "wave.energy" in answers[1]["facts"], answers[1]
            process.stdin.close()
            assert process.wait(timeout=60) == 0
        except BaseException:
            process.kill()
            raise
    return f"spec, inspect and ask carry the plugin over MCP ({size}-byte tool list)"


TESTS = [test_manifest_rules, test_manifest_parity, test_sha256_parity, test_registry, test_hooks, test_asset_pins,
         test_gpu_capabilities, test_spec_discovery, test_example_end_to_end, test_oracle_lint, test_sandbox,
         test_scaffold, test_mcp_discovery]


def main():
    wanted = sys.argv[1:]
    failed = 0
    with tempfile.TemporaryDirectory(prefix="cleverfx-plugin-test-") as work:
        for test in TESTS:
            name = test.__name__[5:]
            if wanted and name not in wanted:
                continue
            try:
                print(f"{name} PASS ({test(work)})", flush=True)
            except Exception as error:  # noqa: BLE001 - report every failing test, then exit nonzero
                failed += 1
                print(f"{name} FAIL: {type(error).__name__}: {error}", flush=True)
    print("plugin SDK tests " + ("FAILED" if failed else "PASS"))
    return int(bool(failed))


if __name__ == "__main__":
    sys.exit(main())
