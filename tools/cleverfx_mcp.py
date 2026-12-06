"""CleverFX's four-tool local stdio MCP server."""

from contextlib import contextmanager
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from scene_input import ROOT, write_package


VERSIONS = ("2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05")
STRING = {"type": "string"}
INTEGER = {"type": "integer"}
BOOLEAN = {"type": "boolean"}
SCENE = {"path": STRING, "source": STRING}


def tool(name, description, properties=None):
    schema = {"type": "object"}
    if properties:
        schema["properties"] = properties
    return {"name": name, "description": description, "inputSchema": schema}


TOOLS = [
    tool("spec", "DSL and CLI reference"),
    tool("inspect", "Lint a repo-relative path or .clvr source", {**SCENE, "stream": STRING}),
    tool("preview", "720p preview and oracle (default one frame)", {**SCENE, "frames": INTEGER}),
    tool("render", "1080p MP4 or still with oracle", {
        **SCENE, "frames": INTEGER, "fps": INTEGER, "spp": INTEGER, "grade": {"enum": ["none", "film"]},
        "wavefront": BOOLEAN, "strict": BOOLEAN, "out": STRING,
    }),
]
BY_NAME = {item["name"]: item for item in TOOLS}


def compact(value):
    return json.dumps(value, separators=(",", ":"), allow_nan=False)


def result(value, error=False):
    if isinstance(value, str):
        return {"content": [{"type": "text", "text": value}], "isError": error}
    return {"content": [{"type": "text", "text": compact(value)}], "structuredContent": value, "isError": error}


@contextmanager
def scene_path(args):
    if ("source" in args) == ("path" in args):
        raise ValueError("provide exactly one of path or source")
    if "path" in args:
        yield (ROOT / args["path"]).resolve()
        return
    with tempfile.TemporaryDirectory(prefix="cleverfx-mcp-") as work:
        yield write_package(Path(work), args["source"])


def run_cli(*args, timeout):
    return subprocess.run([ROOT / "cleverfx", *args], cwd=ROOT, stdin=subprocess.DEVNULL,
                          capture_output=True, text=True, encoding="utf-8", timeout=timeout)


def render(name, path, args):
    output_dir = ROOT / "out" / "mcp"
    output_dir.mkdir(parents=True, exist_ok=True)
    output = (ROOT / args["out"]).resolve() if "out" in args else (
        Path(tempfile.mkdtemp(prefix=f"{name}-", dir=output_dir)) / f"{name}.mp4"
    )
    still = output.suffix.lower() in {".png", ".jpg", ".jpeg", ".ppm"}
    if not still and output.suffix.lower() != ".mp4":
        raise ValueError("out must end in .mp4, .png, .jpg, .jpeg or .ppm")
    flags = ["--strict"]
    frames = args.get("frames", 1 if name == "preview" or still else None)
    if frames is not None:
        flags.extend(["--frames", str(frames)])
    if name == "render":
        flags.extend(["--spp", str(args.get("spp", 64))])
    for key in ("fps", "grade"):
        if key in args:
            flags.extend([f"--{key}", str(args[key])])
    if args.get("wavefront"):
        flags.append("--wavefront")

    start = time.perf_counter()
    with tempfile.TemporaryDirectory(prefix="cleverfx-still-") as work:
        movie = Path(work) / "still.mp4" if still else output
        if still:
            flags.extend(["--dump-frame", "0", str(output)])
        completed = run_cli(name, path, "--out", movie, *flags, timeout=3600)
    try:
        oracle = json.loads(completed.stdout)
    except ValueError:
        return result(completed.stderr.strip()[-1800:] or "render did not return an oracle verdict", True)
    if completed.returncode not in (0, 1) or not output.is_file() or not output.stat().st_size:
        return result(completed.stderr.strip()[-1800:] or "render did not write an output", True)
    return result({"path": str(output), "oracle": oracle, "ms": round((time.perf_counter() - start) * 1000)},
                  args.get("strict", True) and not oracle["ok"])


def validate(name, args):
    properties = BY_NAME[name]["inputSchema"].get("properties", {})
    if not isinstance(args, dict):
        raise ValueError("arguments must be an object")
    for key, value in args.items():
        if key not in properties:
            raise ValueError(f"unknown argument '{key}'")
        schema = properties[key]
        if schema == STRING and (not isinstance(value, str) or not value.strip() or "\0" in value):
            raise ValueError(f"{key} must be a nonempty string")
        if schema == INTEGER and (type(value) is not int or not 1 <= value <= 2147483647):
            raise ValueError(f"{key} must be a positive 32-bit signed integer")
        if schema == BOOLEAN and type(value) is not bool:
            raise ValueError(f"{key} must be a boolean")
        if "enum" in schema and value not in schema["enum"]:
            raise ValueError(f"{key} must be one of {', '.join(schema['enum'])}")


def call_tool(name, args):
    try:
        validate(name, args)
        if name == "spec":
            return result((ROOT / "SPEC.md").read_text(encoding="utf-8"))
        with scene_path(args) as path:
            if name == "inspect":
                flags = []
                if "stream" in args:
                    flags.extend(["--stream", ROOT / args["stream"]])
                completed = run_cli("inspect", path, "--json", *flags, timeout=125)
                if completed.returncode:
                    return result(completed.stderr.strip()[-1800:] or "inspect failed", True)
                return result(json.loads(completed.stdout))
            return render(name, path, args)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        return result(str(error), True)


def error(request_id, code, message):
    return {"jsonrpc": "2.0", "id": request_id, "error": {"code": code, "message": message}}


def dispatch(msg):
    if (not isinstance(msg, dict) or msg.get("jsonrpc") != "2.0"
            or not isinstance(msg.get("method"), str)
            or ("id" in msg and type(msg["id"]) not in (int, str))):
        return error(None, -32600, "Invalid Request")
    if "id" not in msg:
        return None  # Notifications never receive a response.
    request_id = msg["id"]
    params = msg.get("params", {})
    if not isinstance(params, dict):
        return error(request_id, -32602, "Invalid params")
    method = msg["method"]
    if method == "initialize":
        version = params.get("protocolVersion")
        if not isinstance(version, str):
            return error(request_id, -32602, "protocolVersion must be a string")
        payload = {
            "protocolVersion": version if version in VERSIONS else VERSIONS[0],
            "serverInfo": {"name": "cleverfx", "version": "1.0.0"},
            "capabilities": {"tools": {}},
        }
    elif method == "ping":
        payload = {}
    elif method == "tools/list":
        payload = {"tools": TOOLS}
    elif method == "tools/call":
        name = params.get("name")
        if not isinstance(name, str) or name not in BY_NAME:
            return error(request_id, -32602, "Unknown tool")
        payload = call_tool(name, params.get("arguments", {}))
    else:
        return error(request_id, -32601, "Method not found")
    return {"jsonrpc": "2.0", "id": request_id, "result": payload}


def reject_constant(value):
    raise ValueError(f"not JSON: {value}")


def main():
    for line in sys.stdin.buffer:
        try:
            request = json.loads(line.decode("utf-8"), parse_constant=reject_constant)
        except ValueError:
            response = error(None, -32700, "Parse error")
        else:
            response = dispatch(request)
        if response is not None:
            print(compact(response), flush=True)


if __name__ == "__main__":
    main()
