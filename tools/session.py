"""cleverfx session: a warm render daemon for agents, JSON lines over stdin/stdout.

Wraps `out/cleverfx-rt --session` (which keeps the Metal device, pipelines, OIDN filters,
HDRIs and a BLAS cache alive) and adds what the GPU process should not do:

  * scenes may be a package directory, a .clvr program or .cfx IR; compiled IR is cached by a
    source fingerprint, and embedded meshes are written to a stable directory only when their
    bytes change, so unchanged geometry hits the daemon's BLAS cache;
  * `ask` queries run in-process against a cached parsed scene;
  * `pick` replies name the object (`kind#n`, IR line, material);
  * the daemon is respawned if it exits, and the error carries its stderr tail.

Requests (one JSON object per line; `id` is echoed):
  {"id":1,"op":"render","scene":"examples/cleverfx_studio","profile":"final","spp":4,
   "view":{"pos":[..],"target":[..],"lens":35},"out":"out/session/a.png"}
  {"id":2,"op":"render","profile":"final","spp":4,"continue_from":1}
  {"id":3,"op":"pick","x":960,"y":540}
  {"id":4,"op":"ask","scene":"examples/cleverfx_studio","queries":[{"op":"screen","object":"mesh#0"}]}
  {"id":5,"op":"stats"}
"""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mesh_assets import REFERENCE, split_assets  # noqa: E402
from scene_input import ROOT, asset_directory, read_scene  # noqa: E402
import ask as ask_mod  # noqa: E402


WORK = ROOT / "out" / "session"


def write_if_changed(path, data):
    data = data.encode("utf-8") if isinstance(data, str) else data
    try:
        if path.read_bytes() == data:
            return False
    except OSError:
        pass
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_bytes(data)
    os.replace(tmp, path)
    return True


def fingerprint(scene):
    """Cheap change detector: sizes and mtimes of every source that can change the IR."""
    scene = Path(scene).resolve()
    files = []
    if scene.is_dir():
        files += sorted(p for p in scene.rglob("*") if p.is_file() and p.suffix in {".clvr", ".toml", ".obj", ".glb"})
    else:
        files.append(scene)
        package = scene.parent.parent if scene.parent.name == "src" else scene.parent
        if scene.suffix == ".clvr" and (package / "clever.toml").is_file():
            files += sorted(p for p in package.rglob("*.clvr") if p.is_file())
    if scene.suffix != ".cfx":
        files += sorted((ROOT / "src").rglob("*.clvr"))
    h = hashlib.sha1(str(scene).encode())
    for f in files:
        st = f.stat()
        h.update(f"{f}|{st.st_size}|{st.st_mtime_ns}\n".encode())
    return h.hexdigest()


class SceneCache:
    """Compile once per source fingerprint; keep the IR and mesh paths byte-stable."""

    def __init__(self):
        self.entries = {}

    def resolve(self, scene):
        scene = Path(scene)
        if not scene.is_absolute():
            scene = (ROOT / scene).resolve()
        if not scene.exists():
            raise ValueError(f"no such scene: {scene}")
        key = str(scene)
        fp = fingerprint(scene)
        entry = self.entries.get(key)
        if entry and entry["fp"] == fp:
            entry["hit"] = True
            return entry
        t0 = time.perf_counter()
        ir, _ = read_scene(scene)
        work = WORK / hashlib.sha1(key.encode()).hexdigest()[:12]
        work.mkdir(parents=True, exist_ok=True)
        ir_text, assets = split_assets(ir)
        if assets:
            geometry = work / "geometry"
            geometry.mkdir(exist_ok=True)
            paths = {}
            for k, lines in assets.items():
                path = geometry / f"{k}.obj"
                write_if_changed(path, "".join(lines))
                paths[k] = str(path).replace("\\", "\\\\").replace('"', '\\"')
            ir_text = REFERENCE.sub(lambda m: f'{m.group(1)}"{paths[m.group(2)]}"', ir_text)
        cfx = work / "scene.cfx"
        write_if_changed(cfx, ir_text)
        entry = {"fp": fp, "cfx": str(cfx), "asset_dir": str(asset_directory(scene)), "ir": ir,
                 "compile_ms": round((time.perf_counter() - t0) * 1000, 1), "hit": False, "parsed": None}
        self.entries[key] = entry
        return entry

    def parsed(self, entry):
        if entry["parsed"] is None:
            entry["parsed"] = ask_mod.Scene(entry["ir"], entry["asset_dir"])
        return entry["parsed"]


class Daemon:
    """The GPU process. Replies are routed to waiters by request id."""

    def __init__(self):
        self.proc = None
        self.lock = threading.Lock()
        self.waiters = {}
        self.stderr = None
        self.ready = None
        self.next_id = 1 << 40

    def start(self):
        self.stderr = tempfile.TemporaryFile()
        env = dict(os.environ)
        self.proc = subprocess.Popen([str(ROOT / "out" / "cleverfx-rt"), "--session"], cwd=ROOT, env=env,
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.stderr)
        hello = self.proc.stdout.readline()
        if not hello:
            raise RuntimeError("session daemon failed to start: " + self.tail())
        self.ready = json.loads(hello)
        threading.Thread(target=self.pump, args=(self.proc,), daemon=True).start()

    def tail(self):
        if not self.stderr:
            return ""
        self.stderr.seek(0)
        return self.stderr.read().decode(errors="replace").strip()[-1500:]

    def pump(self, proc):
        for line in proc.stdout:
            reply = json.loads(line)
            with self.lock:
                waiter = self.waiters.pop(reply.get("id"), None)
            if waiter:
                waiter["reply"] = reply
                waiter["event"].set()
        # The daemon exited: fail every pending request with its stderr.
        error = "session daemon exited: " + (self.tail() or f"status {proc.poll()}")
        with self.lock:
            pending, self.waiters = self.waiters, {}
        for rid, waiter in pending.items():
            waiter["reply"] = {"id": rid, "ok": False, "error": error, "daemon_restarted": True}
            waiter["event"].set()

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def send(self, request):
        """Send without waiting; returns an event-backed waiter."""
        if not self.alive():
            self.start()
        if "id" not in request or not isinstance(request["id"], int):
            self.next_id += 1
            request = {**request, "id": self.next_id}
        waiter = {"event": threading.Event(), "reply": None}
        with self.lock:
            self.waiters[request["id"]] = waiter
        try:
            self.proc.stdin.write((json.dumps(request, separators=(",", ":")) + "\n").encode())
            self.proc.stdin.flush()
        except OSError:
            pass  # pump() reports the exit
        return waiter

    def request(self, request, timeout=3600):
        waiter = self.send(request)
        if not waiter["event"].wait(timeout):
            raise TimeoutError("session request timed out")
        return waiter["reply"]

    def close(self):
        if self.alive():
            try:
                self.proc.stdin.close()
                self.proc.wait(timeout=10)
            except (OSError, subprocess.TimeoutExpired):
                self.proc.kill()


class Session:
    """Scene cache + daemon + ask: the object both the CLI and MCP talk to."""

    def __init__(self):
        self.scenes = SceneCache()
        self.daemon = Daemon()
        self.current = None  # scene entry of the last render
        self.counter = 0

    def prepare(self, request):
        """Resolve the scene and output path; returns (daemon request, scene entry)."""
        req = dict(request)
        entry = None
        if "scene" in req:
            t0 = time.perf_counter()
            entry = self.scenes.resolve(req["scene"])
            req["scene"] = entry["cfx"]
            req.setdefault("asset_dir", entry["asset_dir"])
            req["_front_ms"] = round((time.perf_counter() - t0) * 1000, 2)
            if req.get("op") == "render":
                self.current = entry
        if req.get("op") == "render":
            self.counter += 1
            out = req.get("out") or str(WORK / "frames" / f"frame-{os.getpid()}-{self.counter}.png")
            out = Path(out)
            if not out.is_absolute():
                out = (ROOT / out).resolve()
            out.parent.mkdir(parents=True, exist_ok=True)
            req["out"] = str(out)
        return req, entry

    def finish(self, req, entry, reply):
        if reply.get("ok") and req.get("op") == "render":
            reply["front_ms"] = req.get("_front_ms", 0.0)
            if entry:
                reply["compiled"] = not entry["hit"]
                if not entry["hit"]:
                    reply["compile_ms"] = entry["compile_ms"]
        if reply.get("ok") and req.get("op") == "pick" and reply.get("hit") and self.current:
            scene = self.scenes.parsed(self.current)
            i = reply.get("object_index")
            if isinstance(i, int) and 0 <= i < len(scene.objects):
                reply["object"] = scene.objects[i].describe()
        return reply

    def ask(self, request):
        scene = request.get("scene")
        entry = self.scenes.resolve(scene) if scene else self.current
        if entry is None:
            raise ValueError("ask needs a scene (or a previous render)")
        parsed = self.scenes.parsed(entry)
        view = request.get("view")
        cam = parsed.make_camera(view, int(request.get("w", 1920)), int(request.get("h", 1080)))
        answers = []
        for q in request.get("queries") or [{"op": "objects"}]:
            if isinstance(q, str):
                q = ask_mod.parse_cli_query(q)
            try:
                answers.append({"query": q, "ok": True, **ask_mod.run_query(parsed, q, cam)})
            except (KeyError, ValueError, TypeError, OSError) as error:
                answers.append({"query": q, "ok": False, "error": str(error)})
        return {"id": request.get("id"), "ok": all(a["ok"] for a in answers), "answers": answers}

    def call(self, request, timeout=3600):
        """Synchronous request (MCP)."""
        try:
            if request.get("op") == "ask":
                return self.ask(request)
            req, entry = self.prepare(request)
            daemon_req = {k: v for k, v in req.items() if not k.startswith("_")}
            return self.finish(req, entry, self.daemon.request(daemon_req, timeout))
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
            return {"id": request.get("id"), "ok": False, "error": str(error)}

    def close(self):
        self.daemon.close()


def serve():
    """`./cleverfx session`: forward requests as they arrive, so `supersedes` can cancel work."""
    session = Session()
    out_lock = threading.Lock()
    pending = []

    def emit(reply):
        with out_lock:
            sys.stdout.write(json.dumps(reply, separators=(",", ":")) + "\n")
            sys.stdout.flush()

    def relay(req, entry, waiter):
        waiter["event"].wait()
        emit(session.finish(req, entry, waiter["reply"]))

    for line in sys.stdin:
        if not line.strip():
            continue
        try:
            request = json.loads(line)
            if not isinstance(request, dict):
                raise ValueError("request must be a JSON object")
            if request.get("op") == "ask":
                emit(session.ask(request))
                continue
            if request.get("op") == "quit":
                break
            req, entry = session.prepare(request)
            waiter = session.daemon.send({k: v for k, v in req.items() if not k.startswith("_")})
            thread = threading.Thread(target=relay, args=(req, entry, waiter), daemon=True)
            thread.start()
            pending.append(thread)
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
            rid = request.get("id") if isinstance(locals().get("request"), dict) else None
            emit({"id": rid, "ok": False, "error": str(error)})
    for thread in pending:
        thread.join()
    session.close()
    return 0


if __name__ == "__main__":
    sys.exit(serve())
