"""Discover, validate and scaffold CleverFX plugins.

A plugin is a CleverLang package whose clever.toml carries a `[cleverfx.plugin]` block
(src/plugin/manifest.clvr documents it). A scene consumes a plugin by listing it under
`[deps]`; this tool follows those dependencies.

  plugin_discover.py spec [SCENE]             SPEC.md, plus the plugins SCENE depends on
  plugin_discover.py list [SCENE] [--json]    plugins of SCENE (or of plugins/), with checks
  plugin_discover.py validate DIR             one plugin package: manifest, pins, sources
  plugin_discover.py fetch DIR|SCENE          download pinned assets, verifying SHA-256
  plugin_discover.py init NAME --kind KIND    scaffold a plugin package and an example scene
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile
import tomllib
import urllib.request


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CLEVER = "/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever"
RECORD = "#@cleverfx-plugin "
API = 1
KINDS = ("geometry", "sim", "shader", "pass", "oracle")
GPU_CAPS = ("compute", "ray_query", "f16")
CAP_NAMES = ("Fs", "Net", "Clock", "Rng", "In", "Out")
PLUGIN_KEYS = ("name", "version", "api", "kind", "gpu", "caps", "doc")
NAME = re.compile(r"[a-z][a-z0-9-]{0,63}")
VERSION = re.compile(r"[0-9]{1,9}\.[0-9]{1,9}\.[0-9]{1,9}")
SHA256 = re.compile(r"[0-9a-f]{64}")
MAX_ASSET = 8 << 30
HOOKS = {
    "geometry": "addGeometry(builder, mat)",
    "sim": "simulate(sim, frames, fps) { s, f, t -> .. }",
    "shader": "useMaterialShader(shader) / useVolumeShader(shader, lo, hi)",
    "pass": "addPostPass(pass)",
    "oracle": "oracle(plugin) / askOracle(plugin, \"query args\")",
}
TRAITS = {"geometry": "GeometryPlugin", "sim": "SimPlugin", "shader": "ShaderPlugin", "pass": "PassPlugin",
          "oracle": "OraclePlugin"}


# ── Manifest ────────────────────────────────────────────────────────────────

def manifest_block(text):
    """The `[cleverfx.*]` tables of a clever.toml as TOML text ('' when there are none).

    Lines may be written behind `#:`, which hides them from a compiler that rejects
    unknown sections."""
    kept, errors, inside = [], [], False
    for raw in text.splitlines():
        line = raw.strip()
        if line.startswith("#:"):
            line = line[2:].strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("["):
            header = line.split("#", 1)[0].strip()
            inside = header in ("[cleverfx.plugin]", "[[cleverfx.plugin.assets]]", "[[cleverfx.plugin.ask]]")
            if not inside and header.startswith(("[cleverfx.", "[[cleverfx.")):
                errors.append(f"unknown table {header}")
            line = header
        if inside:
            kept.append(line)
    return "\n".join(kept), errors


def package_path_ok(path):
    if not path or path.startswith("/") or "\\" in path or any(ord(c) < 32 for c in path):
        return False
    return all(part not in ("", ".", "..") for part in path.split("/"))


def url_ok(url):
    return any(url.startswith(scheme) and len(url) > len(scheme) for scheme in ("https://", "http://", "file://"))


def parse_manifest(text):
    """(manifest or None, errors) for a clever.toml. Same rules and messages as
    `parsePluginManifest` in src/plugin/manifest.clvr."""
    block, errors = manifest_block(text)
    if not block:
        return None, errors
    try:
        table = tomllib.loads(block)
    except tomllib.TOMLDecodeError as error:
        return {"name": "", "version": "", "api": 0, "kind": [], "gpu": [], "caps": [], "doc": "",
                "assets": [], "ask": []}, errors + [f"toml: {error}"]
    plugin = table.get("cleverfx", {}).get("plugin", {})
    manifest = {"name": "", "version": "", "api": 0, "kind": [], "gpu": [], "caps": [], "doc": "",
                "assets": [], "ask": []}
    has_api = has_kind = False

    def strings(value):
        return isinstance(value, list) and all(isinstance(item, str) for item in value)

    for key, value in plugin.items():
        if key in ("assets", "ask"):
            continue
        if key not in PLUGIN_KEYS:
            errors.append(f"unknown key {key}")
        elif key in ("name", "version", "doc") and isinstance(value, str):
            manifest[key] = value
        elif key == "api" and type(value) is int and value >= 0:
            manifest["api"], has_api = min(value, 65535), True
        elif key == "kind" and (isinstance(value, str) or strings(value)):
            has_kind = True
            for word in [value] if isinstance(value, str) else value:
                if word not in KINDS:
                    errors.append(f"kind: unknown kind {word}")
                elif word not in manifest["kind"]:
                    manifest["kind"].append(word)
        elif key == "gpu" and strings(value):
            for word in value:
                if word not in GPU_CAPS:
                    errors.append(f"gpu: unknown capability {word}")
                elif word not in manifest["gpu"]:
                    manifest["gpu"].append(word)
        elif key == "caps" and strings(value):
            for word in value:
                if word not in CAP_NAMES:
                    errors.append(f"caps: unknown capability {word}")
                manifest["caps"].append(word)
        else:
            errors.append(f"{key}: wrong type")
    manifest["kind"].sort(key=KINDS.index)
    manifest["gpu"].sort(key=GPU_CAPS.index)

    assets = plugin.get("assets", [])
    for index, entry in enumerate(assets if isinstance(assets, list) else []):
        pin = {"path": "", "url": "", "sha256": "", "size": 0}
        for key, value in (entry.items() if isinstance(entry, dict) else []):
            if key not in pin:
                errors.append(f"assets[{index}].unknown key")
            elif key == "size" and type(value) is int and value >= 0:
                pin["size"] = value
            elif key != "size" and isinstance(value, str):
                pin[key] = value
            else:
                errors.append(f"assets[{index}].wrong type")
        if not package_path_ok(pin["path"]):
            errors.append(f"assets[{index}].path: expected a relative path inside the package")
        if not url_ok(pin["url"]):
            errors.append(f"assets[{index}].url: expected https://, http:// or file://")
        if not SHA256.fullmatch(pin["sha256"]):
            errors.append(f"assets[{index}].sha256: expected 64 lowercase hex digits")
        manifest["assets"].append(pin)

    asks = plugin.get("ask", [])
    for index, entry in enumerate(asks if isinstance(asks, list) else []):
        decl = {"query": "", "doc": ""}
        for key, value in (entry.items() if isinstance(entry, dict) else []):
            if key not in decl:
                errors.append(f"ask[{index}].unknown key")
            elif isinstance(value, str):
                decl[key] = value
            else:
                errors.append(f"ask[{index}].wrong type")
        if not decl["query"] or " " in decl["query"]:
            errors.append(f"ask[{index}].query: expected a name without spaces")
        manifest["ask"].append(decl)

    if "plugin" not in table.get("cleverfx", {}) or "[cleverfx.plugin]" not in block.splitlines():
        errors.append("[cleverfx.plugin]: missing")
    if not NAME.fullmatch(manifest["name"]):
        errors.append("name: expected [a-z][a-z0-9-]*, at most 64 bytes")
    if not VERSION.fullmatch(manifest["version"]):
        errors.append("version: expected MAJOR.MINOR.PATCH")
    if not has_api:
        errors.append("api: required")
    elif manifest["api"] != API:
        errors.append(f"api: this CleverFX implements plugin API {API}")
    if not has_kind or not manifest["kind"]:
        errors.append("kind: expected one or more of geometry, sim, shader, pass, oracle")
    if manifest["ask"] and "oracle" not in manifest["kind"]:
        errors.append("ask: only an oracle plugin declares queries")
    return manifest, errors


# ── Assets ──────────────────────────────────────────────────────────────────

def file_sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as file:
        for chunk in iter(lambda: file.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def asset_file(directory, pin):
    """The pinned file's location, refusing a path that leaves the package (also through a link)."""
    if not package_path_ok(pin["path"]):
        raise ValueError(f"{pin['path']!r} is not a path inside the package")
    root = Path(directory).resolve()
    target = (root / pin["path"]).resolve()
    if root != target and root not in target.parents:
        raise ValueError(f"{pin['path']!r} resolves outside the package")
    return target


def check_asset(directory, pin):
    """'verified', 'missing', or the reason the file does not match its pin."""
    try:
        path = asset_file(directory, pin)
    except ValueError as error:
        return str(error)
    if not path.is_file():
        return "missing"
    if pin["size"] and path.stat().st_size != pin["size"]:
        return f"size mismatch: pinned {pin['size']} bytes, file has {path.stat().st_size}"
    if not SHA256.fullmatch(pin["sha256"]):
        return "no valid sha256 pin"
    actual = file_sha256(path)
    return "verified" if actual == pin["sha256"] else f"sha256 mismatch: pinned {pin['sha256']}, file is {actual}"


def fetch_asset(directory, pin, force=False):
    """Download one pinned asset. The file appears under its name only after its hash matched."""
    status = check_asset(directory, pin)
    if status == "verified" and not force:
        return "verified"
    if not url_ok(pin["url"]) or not SHA256.fullmatch(pin["sha256"]):
        raise ValueError(f"{pin['path']}: the pin needs a url and a sha256")
    target = asset_file(directory, pin)
    target.parent.mkdir(parents=True, exist_ok=True)
    partial = target.with_name(target.name + ".part")
    digest, size = hashlib.sha256(), 0
    limit = pin["size"] or MAX_ASSET
    try:
        request = urllib.request.Request(pin["url"], headers={"User-Agent": "cleverfx-plugin-fetch"})
        with urllib.request.urlopen(request, timeout=60) as response, open(partial, "wb") as file:
            for chunk in iter(lambda: response.read(1 << 20), b""):
                size += len(chunk)
                if size > limit:
                    raise ValueError(f"{pin['path']}: download exceeds the pinned size of {limit} bytes")
                digest.update(chunk)
                file.write(chunk)
        if pin["size"] and size != pin["size"]:
            raise ValueError(f"{pin['path']}: downloaded {size} bytes, pinned {pin['size']}")
        if digest.hexdigest() != pin["sha256"]:
            raise ValueError(f"{pin['path']}: sha256 mismatch: pinned {pin['sha256']}, download is {digest.hexdigest()}")
        os.replace(partial, target)
    finally:
        partial.unlink(missing_ok=True)
    return "fetched"


# ── Sources: DSL signatures and docstrings ──────────────────────────────────

DECL = re.compile(r"(?:(?:inline|transparent|kernel|partial|export|operator)\s+)*"
                  r"(fun|data|const|enum|trait|impl|value\s+class)\b")
IMPL_FOR = re.compile(r"impl\s+([A-Za-z_]\w*)\s+for\s+([A-Za-z_][\w<>, ]*?)\s*\{")
IMPL_OWN = re.compile(r"impl\s+([A-Za-z_]\w*)\s*\{")


def source_files(directory):
    directory = Path(directory)
    base = directory / "src" if (directory / "src").is_dir() else directory
    files = []
    for path in sorted(base.rglob("*.clvr")):
        inner = path.relative_to(directory).parts[:-1]
        nested = any((directory.joinpath(*inner[:depth]) / "clever.toml").is_file() for depth in range(1, len(inner) + 1))
        if not nested and not path.is_symlink():
            files.append(path)
    return files


def signature_of(lines, start):
    """The declaration starting at lines[start], up to its body, on one line."""
    text, depth = [], 0
    for line in lines[start:start + 40]:
        code = re.sub(r"\s*//.*$", "", line).strip()
        cut = None
        for index, char in enumerate(code):
            if char in "([":
                depth += 1
            elif char in ")]":
                depth -= 1
            elif depth == 0 and (char == "{" or (char == "=" and code[index:index + 2] != "==" and text
                                                 and not code.startswith("const"))):
                cut = index
                break
            elif depth == 0 and char == "=" and code.lstrip().startswith(("fun", "inline", "kernel", "transparent")):
                cut = index
                break
        if cut is not None:
            text.append(code[:cut].strip())
            break
        text.append(code)
        if depth <= 0:
            break
    signature = re.sub(r"\s+", " ", " ".join(part for part in text if part))
    return re.sub(r"\(\s+", "(", re.sub(r"\s+\)", ")", signature)).replace("val ", "")


def signatures(directory):
    """Public declarations of a plugin package: [{'sig', 'doc'}], and its trait impls."""
    found, impls = [], {}
    for path in source_files(directory):
        lines = path.read_text(encoding="utf-8").splitlines()
        owner = None  # the type of the inherent impl block we are inside
        for index, line in enumerate(lines):
            stripped = line.strip()
            top = line[:1] not in (" ", "\t", "")
            if top:
                owner = None
            if top and stripped.startswith("impl"):
                trait_impl = IMPL_FOR.match(stripped)
                own = IMPL_OWN.match(stripped)
                if trait_impl:
                    impls.setdefault(trait_impl[2].strip(), []).append(trait_impl[1])
                elif own:
                    owner = own[1]
                continue
            method = owner is not None and line.startswith("  ") and not line.startswith("   ")
            if not (top or method) or stripped.startswith(("private ", "internal ", "//", "}", "package ", "import ",
                                                           "public import ")):
                continue
            if not DECL.match(stripped):
                continue
            doc = []
            back = index - 1
            while back >= 0 and lines[back].strip().startswith("///"):
                doc.insert(0, lines[back].strip()[3:].strip())
                back -= 1
            sig = signature_of(lines, index)
            if method:
                sig = re.sub(r"\bfun\s+(<[^>]*>\s*)?", lambda m: f"fun {m[1] or ''}{owner}.", sig, count=1)
            found.append({"sig": sig, "doc": " ".join(doc)})
    return found, impls


# ── Dependencies ────────────────────────────────────────────────────────────

def scene_package(scene):
    """The package directory of a scene path (a directory, or its src/main.clvr), or None."""
    path = Path(scene).resolve()
    if path.is_dir():
        return path if (path / "clever.toml").is_file() else None
    if path.suffix == ".clvr" and path.parent.name == "src" and (path.parent.parent / "clever.toml").is_file():
        return path.parent.parent
    return None


def read_deps(directory):
    """{name: {'dir': Path, 'caps': list or None}} of a package's path dependencies."""
    try:
        table = tomllib.loads((Path(directory) / "clever.toml").read_text(encoding="utf-8"))
    except (OSError, tomllib.TOMLDecodeError) as error:
        raise ValueError(f"{directory}/clever.toml: {error}") from error
    deps = {}
    for name, spec in table.get("deps", {}).items():
        if isinstance(spec, dict) and isinstance(spec.get("path"), str):
            caps = spec.get("caps")
            deps[name] = {"dir": (Path(directory) / spec["path"]).resolve(),
                          "caps": caps if isinstance(caps, list) else None}
    return deps


def host_gpu_caps():
    """GPU capabilities of this machine. CLEVERFX_GPU_CAPS (comma separated) overrides the guess."""
    override = os.environ.get("CLEVERFX_GPU_CAPS")
    if override is not None:
        return [cap for cap in (word.strip() for word in override.split(",")) if cap]
    if sys.platform == "darwin":
        return list(GPU_CAPS) if platform.machine() == "arm64" else ["compute", "f16"]
    return ["compute"]


def load_plugin(directory, verify=True):
    """Everything known about the plugin package at `directory`, or None when it has no manifest."""
    directory = Path(directory).resolve()
    try:
        text = (directory / "clever.toml").read_text(encoding="utf-8")
    except OSError as error:
        raise ValueError(f"{directory}/clever.toml: {error}") from error
    manifest, errors = parse_manifest(text)
    if manifest is None:
        if errors:
            raise ValueError(f"{directory}/clever.toml: {'; '.join(errors)}")
        return None
    package = re.search(r'^\s*name\s*=\s*"([^"]+)"', text.split("[deps]")[0], re.M)
    declared, impls = signatures(directory)
    plugin = {**manifest, "package": package[1] if package else "", "dir": str(directory),
              "errors": list(errors), "warnings": [], "signatures": declared, "impls": impls}
    for kind in manifest["kind"]:
        if not any(TRAITS[kind] in traits for traits in impls.values()):
            plugin["errors"].append(f"kind {kind}: no `impl {TRAITS[kind]} for ..` in the package's sources")
    missing = [cap for cap in manifest["gpu"] if cap not in host_gpu_caps()]
    if missing:
        plugin["errors"].append(f"gpu: this device lacks {', '.join(missing)}")
    for pin in plugin["assets"]:
        pin["status"] = check_asset(directory, pin) if verify else "unchecked"
        if pin["status"] == "missing":
            plugin["warnings"].append(f"asset {pin['path']} is not downloaded: run ./cleverfx plugin fetch {directory}")
        elif pin["status"] not in ("verified", "unchecked"):
            plugin["errors"].append(f"asset {pin['path']}: {pin['status']}")
    return plugin


def budget_violations(package):
    """Capability-budget errors the compiler reports when it builds `package`.

    The scene is built the way every render and lint builds it, so a plugin that takes a
    capability its `caps` budget does not grant fails here with the compiler's own message."""
    compiler = os.environ.get("CLEVER_BIN") or DEFAULT_CLEVER
    try:
        with tempfile.TemporaryDirectory(prefix="cleverfx-budget-") as work:
            done = subprocess.run([compiler, "build", str(package), "--target", "exe", "--dev", "--no-lock",
                                   "-o", work], capture_output=True, text=True, timeout=180)
    except (OSError, subprocess.SubprocessError) as error:
        return [f"capability budget not checked: {error}"]
    lines = {line.strip() for line in (done.stdout + done.stderr).splitlines() if "capability budget:" in line}
    return sorted(re.sub(r"^clever:\s*", "", line) for line in lines)


def discover(scene=None, verify=True, enforce=False):
    """Plugins a scene depends on (or, without a scene, the packages under plugins/).

    Returns {'scene', 'plugins', 'errors', 'warnings'}; a plugin dict carries its own
    'errors' and 'warnings' too."""
    report = {"scene": None, "plugins": [], "errors": [], "warnings": []}
    if scene is None:
        for manifest in sorted((ROOT / "plugins").glob("*/clever.toml")):
            plugin = load_plugin(manifest.parent, verify)
            if plugin:
                plugin["sandbox"] = "not a scene dependency"
                report["plugins"].append(plugin)
    else:
        package = scene_package(scene)
        if package is None:
            return report  # a single .clvr or .cfx file has no dependencies beyond cleverfx
        report["scene"] = str(package)
        seen, queue = {package, ROOT}, [(name, dep, None) for name, dep in read_deps(package).items()]
        while queue:
            name, dep, via = queue.pop(0)
            if dep["dir"] in seen:
                continue
            seen.add(dep["dir"])
            if not (dep["dir"] / "clever.toml").is_file():
                report["errors"].append(f"dependency {name}: no clever.toml at {dep['dir']}")
                continue
            plugin = load_plugin(dep["dir"], verify)
            queue.extend((inner, spec, via or name) for inner, spec in read_deps(dep["dir"]).items())
            if plugin is None:
                continue
            plugin["dep"] = name
            if via:
                plugin["sandbox"] = f"inherits the budget of dependency {via}"
            elif dep["caps"] is None:
                plugin["sandbox"] = "none"
                plugin["warnings"].append(
                    f"dependency {name} has no capability budget: write `caps = {json.dumps(plugin['caps'])}` "
                    f"in the scene's clever.toml to sandbox it")
            else:
                plugin["sandbox"] = f"caps = {json.dumps(dep['caps'])}"
                extra = [cap for cap in dep["caps"] if cap not in plugin["caps"]]
                lacking = [cap for cap in plugin["caps"] if cap not in dep["caps"]]
                if extra:
                    plugin["warnings"].append(f"dependency {name} is granted {', '.join(map(str, extra))}, "
                                              f"which its manifest does not ask for")
                if lacking:
                    plugin["errors"].append(f"dependency {name} needs {', '.join(lacking)} in its `caps`")
            report["plugins"].append(plugin)
        if enforce and report["plugins"]:
            report["errors"].extend(budget_violations(package))
    names = {}
    for plugin in report["plugins"]:
        other = names.setdefault(plugin["name"], plugin)
        if other is not plugin:
            report["errors"].append(f"plugin name {plugin['name']} is declared by {other['dir']} and {plugin['dir']}")
    return report


def ok(report):
    return not report["errors"] and not any(plugin["errors"] for plugin in report["plugins"])


# ── Scene records ───────────────────────────────────────────────────────────

def plugin_records(ir):
    """The `#@cleverfx-plugin {json}` records of an evaluated scene's IR, in order."""
    records = []
    for line in ir.splitlines():
        if line.startswith(RECORD):
            try:
                record = json.loads(line[len(RECORD):])
            except ValueError as error:
                raise ValueError(f"malformed plugin record: {error}") from error
            if isinstance(record, dict) and record.get("v") == 1:
                records.append(record)
    return records


def record_summary(records):
    """{'plugins': [...], 'facts': {query: answer}, 'findings': [...]} from scene records."""
    plugins, facts, findings = {}, {}, []
    for record in records:
        name = record.get("plugin", "")
        entry = plugins.setdefault(name, {"name": name, "version": record.get("version", ""), "kinds": []})
        op = record.get("op")
        kind = {"use": record.get("kind"), "shader": "shader", "pass": "pass", "fact": "oracle",
                "lint": "oracle"}.get(op)
        if kind and kind not in entry["kinds"]:
            entry["kinds"].append(kind)
        if op == "fact":
            facts[record["query"]] = {"plugin": name, "doc": record.get("doc", ""),
                                      **({"answer": record["answer"]} if "answer" in record else {"unknown": True})}
        elif op == "lint":
            findings.extend({"plugin": name, **finding} for finding in record.get("findings", []))
    return {"plugins": list(plugins.values()), "facts": facts, "findings": findings}


def answer_query(records, name=None):
    """`ask SCENE "plugin [QUERY]"`: one baked answer, or every plugin fact of the scene."""
    summary = record_summary(records)
    if not name:
        return {"plugins": summary["plugins"], "facts": summary["facts"], "findings": summary["findings"]}
    fact = summary["facts"].get(name)
    if fact is None:
        known = ", ".join(sorted(summary["facts"])) or "none"
        raise ValueError(f"no plugin answers {name!r} in this scene (baked queries: {known}); "
                         f"bake one with askOracle(plugin, \"{name}\")")
    if fact.get("unknown"):
        raise ValueError(f"plugin {fact['plugin']} does not know the query {name!r}")
    return {"plugin": fact["plugin"], "answer": fact["answer"]}


# ── spec ────────────────────────────────────────────────────────────────────

def spec_section(report):
    if not report["plugins"]:
        return ""
    out = ["", "## Plugins of this scene", "",
           "Discovered from the scene's `clever.toml`. Import a plugin's package, build its value, and hand "
           "it to the hook for its kind."]
    for plugin in report["plugins"]:
        out += ["", f"### {plugin['name']} {plugin['version']} ({', '.join(plugin['kind'])})", ""]
        if plugin["doc"]:
            out.append(plugin["doc"])
        out.append(f"`import {plugin['package']}.*`. Hooks: " +
                   "; ".join(f"`{HOOKS[kind]}`" for kind in plugin["kind"]) + ".")
        facts = [f"sandbox {plugin['sandbox']}"]
        if plugin["gpu"]:
            facts.append("needs GPU " + ", ".join(plugin["gpu"]))
        if plugin["assets"]:
            facts.append("assets " + ", ".join(f"{pin['path']} ({pin['status'].split(':')[0]})"
                                              for pin in plugin["assets"]))
        out.append("Checks: " + "; ".join(facts) + ".")
        for problem in plugin["errors"]:
            out.append(f"ERROR: {problem}")
        for problem in plugin["warnings"]:
            out.append(f"WARNING: {problem}")
        if plugin["signatures"] or plugin["impls"]:
            out += ["", "```clvr"]
            for type_name, traits in plugin["impls"].items():
                shown = [trait for trait in traits if trait != "Plugin"]
                if shown:
                    out.append(f"impl {', '.join(shown)} for {type_name}")
            for item in plugin["signatures"]:
                if item["doc"]:
                    out.append(f"// {item['doc']}")
                out.append(item["sig"])
            out.append("```")
        if plugin["ask"]:
            out += ["", "Ask (`./cleverfx ask SCENE \"plugin QUERY\"`, MCP `ask` with "
                        "`{\"op\":\"plugin\",\"name\":QUERY}`):", ""]
            out += [f"- `{decl['query']}`: {decl['doc']}" if decl["doc"] else f"- `{decl['query']}`"
                    for decl in plugin["ask"]]
    for problem in report["errors"]:
        out.append(f"ERROR: {problem}")
    return "\n".join(out) + "\n"


def spec(scene=None):
    """SPEC.md, followed by the plugins `scene` depends on."""
    text = (ROOT / "SPEC.md").read_text(encoding="utf-8")
    if scene is None:
        return text
    return text + spec_section(discover(scene))


# ── init ────────────────────────────────────────────────────────────────────

TEMPLATES = {
    "geometry": ('''/// A four-sided pyramid, `size` metres across its base and `height` metres tall.
data {type}(val size: F32 = 1.0f32, val height: F32 = 1.2f32)

impl Plugin for {type} {{
  fun info(&this): PluginInfo = PluginInfo("{name}", "0.1.0", "{doc}")
}}

impl GeometryPlugin for {type} {{
  fun build(&this): TriMesh {{
    var m = TriMesh()
    val h = this.size * 0.5f32
    val a = m.addVertex(v3(0.0f32 - h, 0.0f32 - h, 0.0f32))
    val b = m.addVertex(v3(h, 0.0f32 - h, 0.0f32))
    val c = m.addVertex(v3(h, h, 0.0f32))
    val d = m.addVertex(v3(0.0f32 - h, h, 0.0f32))
    val top = m.addVertex(v3(0.0f32, 0.0f32, this.height))
    m.addTriangle(a, c, b); m.addTriangle(a, d, c)
    m.addTriangle(a, b, top); m.addTriangle(b, c, top); m.addTriangle(c, d, top); m.addTriangle(d, a, top)
    m.recomputeFlatNormals()
    m
  }}
}}
''', '''    val gold = metal(Metal(col = rgb(0.95f32, 0.78f32, 0.35f32), rough = 0.2f32))
    addGeometry({type}(size = 1.6f32), gold)
'''),
    "sim": ('''/// A ball of `radius` metres dropped from `height` metres that bounces on the floor,
/// keeping `bounce` of its speed at each impact.
data {type}(
  val height: F32 = 2.5f32,
  val radius: F32 = 0.3f32,
  val bounce: F32 = 0.8f32,
  val mat: Mat? = null,
  val state: Buf<F32> = Buf<F32>(), // [0] = centre height (m), [1] = vertical speed (m/s)
  val body: Buf<U32> = Buf<U32>()   // the sphere's object id
)

impl Plugin for {type} {{
  fun info(&this): PluginInfo = PluginInfo("{name}", "0.1.0", "{doc}")
}}

impl SimPlugin for {type} {{
  fun init(&mut this, sc: &mut Scene) {{
    this.state.clear(); this.body.clear()
    this.state.push(this.height); this.state.push(0.0f32)
    val ball = sc.sphere(Sphere(c = v3(0.0f32, 0.0f32, this.height), r = this.radius, mat = this.mat))
    this.body.push(ball.id)
  }}

  fun step(&mut this, dt: F32) {{
    var v = this.state[1u64] - 9.81f32 * dt
    var z = this.state[0u64] + v * dt
    if (z < this.radius) {{
      z = this.radius
      v = 0.0f32 - v * this.bounce
    }}
    this.state[0u64] = z
    this.state[1u64] = v
  }}

  fun syncAccel(&this, sc: &mut Scene) {{
    // A pose's position is an offset from where `init` placed the body.
    sc.set(Obj(this.body[0u64]), Pose(pos = v3(0.0f32, 0.0f32, this.state[0u64] - this.height)))
  }}

  fun substeps(&this): U32 = 8u32
}}
''', '''    val red = plastic(Plastic(col = rgb(0.85f32, 0.12f32, 0.10f32), rough = 0.3f32))
    var sim = {type}(mat = red)
    simulate(sim, 48u32, 24u32) {{ s, f, t -> }}
'''),
    "shader": ('''/// The stripe mask in [0, 1] at surface coordinate (`u`, `v`): the body of the GPU kernel.
kernel fun {lower}Mask(u: F32, v: F32, scale: F32): F32 {{
  val x = (u + v) * scale
  val f = x - x.floor()
  if (f < 0.5f32) 1.0f32 else 0.0f32
}}

/// Diagonal stripes of `a` and `b`, `scale` stripes per UV unit.
data {type}(val a: Vec3, val b: Vec3, val scale: F32 = 8.0f32, val rough: F32 = 0.35f32)

impl Plugin for {type} {{
  fun info(&this): PluginInfo = PluginInfo("{name}", "0.1.0", "{doc}")
}}

impl ShaderPlugin for {type} {{
  fun shaderKind(&this): U32 = SHADER_MATERIAL
  fun kernel(&this): String = "{lower}Mask"
  fun params(&this): ShaderParams = ShaderParams(p0 = this.scale, p1 = this.rough)
  fun fallback(&this, sc: &mut Scene): Mat =
    sc.plastic(Plastic(col = this.a, rough = this.rough, pattern = PAT_STRIPE, patScale = this.scale, patCol2 = this.b))
  fun evalMaterial(&this, x: ShadeIn): ShadeOut {{
    val m = {lower}Mask(x.u, x.v, x.p0)
    ShadeOut(this.b.lerp(this.a, m), v3(0.0f32, 0.0f32, 0.0f32), rough = x.p1)
  }}
}}
''', '''    val stripes = useMaterialShader({type}(rgb(0.95f32, 0.75f32, 0.10f32), rgb(0.05f32, 0.05f32, 0.06f32)))
    sphere(Sphere(c = v3(0.0f32, 0.0f32, 1.0f32), r = 0.8f32, mat = stripes))
'''),
    "pass": ('''/// The vignette gain in [0, 1] at frame coordinate (`u`, `v`): the body of the GPU kernel.
kernel fun {lower}Gain(u: F32, v: F32, strength: F32): F32 {{
  val dx = u - 0.5f32
  val dy = v - 0.5f32
  val g = 1.0f32 - strength * (dx * dx + dy * dy) * 2.0f32
  if (g < 0.0f32) 0.0f32 else g
}}

/// A vignette on scene-linear colour and a caption over the finished frame.
data {type}(val strength: F32 = 0.6f32, val caption: String = "")

impl Plugin for {type} {{
  fun info(&this): PluginInfo = PluginInfo("{name}", "0.1.0", "{doc}")
}}

impl PassPlugin for {type} {{
  fun beforeTonemap(&this, fg: &mut FrameGraph) {{
    fg.pass("vignette", "{lower}Gain", p0 = this.strength)
  }}

  fun onFrameReady(&this, frame: FrameInfo, ov: &mut Overlay) {{
    if (this.caption.utf8.len != 0u64) {{
      ov.label(this.caption.share(), x = 0.06f32, y = 0.08f32, size = 26.0f32)
    }}
  }}
}}
''', '''    val gold = metal(Metal(col = rgb(0.95f32, 0.78f32, 0.35f32), rough = 0.2f32))
    sphere(Sphere(c = v3(0.0f32, 0.0f32, 1.0f32), r = 0.8f32, mat = gold))
    addPostPass({type}(caption = "{name}"))
'''),
    "oracle": ('''/// A body budget: `bodies` rigid bodies planned against a `limit` the shot can afford.
data {type}(val bodies: U32, val limit: U32 = 550u32)

impl Plugin for {type} {{
  fun info(&this): PluginInfo = PluginInfo("{name}", "0.1.0", "{doc}")
}}

impl OraclePlugin for {type} {{
  fun queries(&this, out: &mut OracleSink) {{
    out.query("{name}.headroom", "bodies, limit, headroom = limit - bodies (negative when over)")
  }}

  fun ask(&this, q: &String, out: &mut OracleSink): Bool {{
    if (q == "{name}.headroom") {{
      out.num("bodies", this.bodies.toF32())
      out.num("limit", this.limit.toF32())
      out.num("headroom", this.limit.toF32() - this.bodies.toF32())
      return true
    }}
    false
  }}

  fun lint(&this, out: &mut OracleSink) {{
    if (this.bodies > this.limit) {{
      out.error("{name}-over-budget", "More bodies than the limit: lower `bodies` or raise `limit`.")
    }}
  }}
}}
''', '''    oracle({type}(bodies = 320u32))
'''),
}


def init(name, kinds, directory=None):
    """Write a plugin package `name` implementing `kinds`, with an example scene. Returns its path."""
    if not NAME.fullmatch(name):
        raise ValueError("a plugin name is [a-z][a-z0-9-]*, at most 64 bytes")
    kinds = sorted(dict.fromkeys(kinds), key=KINDS.index)
    if not kinds or any(kind not in KINDS for kind in kinds):
        raise ValueError(f"--kind is one or more of {', '.join(KINDS)}")
    target = Path(directory or Path.cwd()).resolve() / name
    if target.exists():
        raise ValueError(f"{target} already exists")
    package = name.replace("-", "_")
    base = "".join(part.capitalize() for part in name.split("-"))
    doc = f"{name}: describe what this plugin does in one line."
    (target / "src").mkdir(parents=True)
    (target / "example" / "src").mkdir(parents=True)
    root = os.path.relpath(ROOT, target)
    asks = ""
    if "oracle" in kinds:
        asks = (f'#:\n#: [[cleverfx.plugin.ask]]\n#: query = "{name}.headroom"\n'
                f'#: doc = "bodies, limit, headroom = limit - bodies (negative when over)"\n')
    (target / "clever.toml").write_text(
        f'[package]\nname = "{package}"\n\n[deps]\ncleverfx = {{ path = {json.dumps(root)} }}\n\n'
        f"# CleverFX plugin manifest (src/plugin/manifest.clvr documents every key). The block is written\n"
        f"# behind `#:` because the CleverLang compiler rejects sections it does not know.\n"
        f'#: [cleverfx.plugin]\n#: name = "{name}"\n#: version = "0.1.0"\n#: api = {API}\n'
        f"#: kind = {json.dumps(kinds)}\n#: doc = {json.dumps(doc)}\n"
        f'#: gpu = {json.dumps(["compute"] if set(kinds) & {"shader", "pass"} else [])}\n#: caps = []\n{asks}',
        encoding="utf-8")
    body, uses = [], []
    for kind in kinds:
        type_name = base if len(kinds) == 1 else base + kind.capitalize()
        fields = {"type": type_name, "name": name, "doc": doc, "lower": type_name[0].lower() + type_name[1:]}
        source, use = TEMPLATES[kind]
        body.append(source.format(**fields))
        # Each kind's demo sits in its own `at` block, 2.5 m apart, so several kinds share one scene.
        offset = (len(uses) - (len(kinds) - 1) / 2) * 2.5
        block = "".join("  " + line + "\n" for line in use.format(**fields).splitlines())
        uses.append(f"    at(v3({offset:.2f}f32, 0.0f32, 0.0f32)) {{\n{block}    }}\n")
    (target / "src" / f"{package}.clvr").write_text(
        f"package {package}\nimport std.*\nimport cleverfx.*\n\n" + "\n".join(body), encoding="utf-8")
    (target / "example" / "clever.toml").write_text(
        f'[package]\nname = "{package}_example"\n\n[deps]\n'
        f'cleverfx = {{ path = {json.dumps(os.path.relpath(ROOT, target / "example"))} }}\n'
        f"# `caps = []`: the plugin gets no capability (no files, network, clock or randomness).\n"
        f'{package} = {{ path = "..", caps = [] }}\n', encoding="utf-8")
    (target / "example" / "src" / "main.clvr").write_text(
        f"package {package}_example\nimport std.*\nimport cleverfx.*\nimport {package}.*\n\n"
        "fun main(io: Io): U8 {\n  val (sout, _, _, _, _, _, _, _) = io\n  var out = sout\n  runScene(out) {\n"
        "    sunSky(SunSky(clouds = 0.3f32))\n    darkStudioFloor()\n"
        "    camera(Cam(pos = v3(0.0f32, -6.0f32, 2.2f32), target = v3(0.0f32, 0.0f32, 0.9f32)))\n"
        + "".join(uses) + "  }\n}\n", encoding="utf-8")
    return target


# ── Command line ────────────────────────────────────────────────────────────

def public(plugin):
    return {key: plugin[key] for key in ("name", "version", "api", "kind", "gpu", "caps", "doc", "package", "dir",
                                         "sandbox", "assets", "ask", "errors", "warnings") if key in plugin}


def print_report(report, as_json):
    if as_json:
        print(json.dumps({"ok": ok(report), "scene": report["scene"],
                          "plugins": [public(plugin) for plugin in report["plugins"]],
                          "errors": report["errors"], "warnings": report["warnings"]}, separators=(",", ":")))
        return
    if not report["plugins"]:
        print("no plugins")
    for plugin in report["plugins"]:
        print(f"{plugin['name']} {plugin['version']}  kind {', '.join(plugin['kind'])}  "
              f"package {plugin['package']}  sandbox {plugin.get('sandbox', 'n/a')}")
        if plugin["gpu"]:
            print(f"  gpu {', '.join(plugin['gpu'])}")
        for pin in plugin["assets"]:
            print(f"  asset {pin['path']}: {pin['status']}")
        for decl in plugin["ask"]:
            print(f"  ask {decl['query']}")
        for problem in plugin["errors"]:
            print(f"  error: {problem}")
        for problem in plugin["warnings"]:
            print(f"  warning: {problem}")
    for problem in report["errors"]:
        print(f"error: {problem}")


def main(argv=None):
    parser = argparse.ArgumentParser(prog="cleverfx plugin", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    sub = commands.add_parser("spec")
    sub.add_argument("scene", nargs="?")
    sub = commands.add_parser("list")
    sub.add_argument("scene", nargs="?")
    sub.add_argument("--json", action="store_true")
    sub.add_argument("--strict", action="store_true", help="warnings fail too")
    sub.add_argument("--no-budget", action="store_true", help="skip the compiler's capability-budget check")
    sub = commands.add_parser("validate")
    sub.add_argument("dir")
    sub.add_argument("--json", action="store_true")
    sub = commands.add_parser("fetch")
    sub.add_argument("target")
    sub.add_argument("--force", action="store_true")
    sub = commands.add_parser("init")
    sub.add_argument("name")
    sub.add_argument("--kind", required=True, help="comma separated: " + ", ".join(KINDS))
    sub.add_argument("--dir", help="parent directory (default: the current one)")
    args = parser.parse_args(argv)
    try:
        if args.command == "spec":
            sys.stdout.write(spec(args.scene))
            return 0
        if args.command == "list":
            if args.scene is not None and not Path(args.scene).exists():
                raise ValueError(f"no such scene: {args.scene}")
            report = discover(args.scene, enforce=not args.no_budget)
            print_report(report, args.json)
            warned = report["warnings"] or any(plugin["warnings"] for plugin in report["plugins"])
            return int(not ok(report) or (args.strict and bool(warned)))
        if args.command == "validate":
            plugin = load_plugin(args.dir)
            if plugin is None:
                raise ValueError(f"{args.dir}/clever.toml has no [cleverfx.plugin] block")
            plugin["sandbox"] = "not a scene dependency"
            report = {"scene": None, "plugins": [plugin], "errors": [], "warnings": []}
            print_report(report, args.json)
            return int(not ok(report))
        if args.command == "fetch":
            target = Path(args.target)
            plugin = load_plugin(target, verify=False) if (target / "clever.toml").is_file() and \
                scene_package(target) and parse_manifest((target / "clever.toml").read_text())[0] else None
            plugins = [plugin] if plugin else discover(target, verify=False)["plugins"]
            if not plugins:
                raise ValueError(f"{target} is not a plugin and depends on none")
            for plugin in plugins:
                for pin in plugin["assets"]:
                    print(f"{plugin['name']}: {pin['path']} {fetch_asset(plugin['dir'], pin, args.force)}")
            return 0
        target = init(args.name, [kind.strip() for kind in args.kind.split(",") if kind.strip()], args.dir)
        print(f"created {target}\n  ./cleverfx plugin validate {target}\n  ./cleverfx spec {target / 'example'}\n"
              f"  ./cleverfx lint {target / 'example'}")
        return 0
    except (OSError, ValueError) as error:
        print(f"cleverfx: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
