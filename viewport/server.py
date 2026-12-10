#!/usr/bin/env python3
"""cleverfx viewport: a live, bi-directional viewport over one warm render session.

    ./cleverfx viewport examples/cleverfx_studio [--port 8765]

Serves viewport/index.html on 127.0.0.1 and owns one tools/session.py `Session` (the warm GPU
daemon) for one scene. The page orbits, picks and drags; a drag that is released becomes a
verified source edit through viewport/diffwriter.py, and the diff is shown.

  GET  /                    the page
  GET  /api/state           scene, source file, camera, timeline, objects with bounds, last diff
  GET  /api/objects         objects with world bounds (?frame=N for a timeline frame)
  GET  /api/object?id=K#N   one object: bounds and whether its source can be edited
  POST /api/render          {view:{pos,target,lens}, frame, quality:"draft"|"final", spp, w, h,
                             continue_from, nudge:{object,delta}, scene_camera} -> frame metadata
  POST /api/pick            {u,v} (fractions of the frame) or {x,y} (frame pixels) -> object
  POST /api/move            {object:"kind#n", delta:[x,y,z]} -> {ok, diff} or {refused, reason}
  POST /api/camera          {pos, target} -> written back to camera(Cam(..)) -> {ok, diff}
  POST /api/undo            restore the bytes before the last write, if the file is still ours
  GET  /frame/<id>.png      a rendered frame; /frame/latest.png is the newest

The session daemon is a still renderer: it has no notion of a timeline frame (its `t` only times
the 2D overlay). To scrub `animate(frames, fps)` the server folds the scene's frame stream up to
the requested frame and renders a baked copy of the IR: the frame's camera and exposure go in as
the request's `view`/`exposure`, and each object's `pos` offset is added to its IR line (a TLAS
rebuild for the daemon). Stream `rot`, `scale`, `col`, `em`, `rough` and `vis` keys and per-frame
overlays are not applied; replies list them under `frame_info.not_applied`.
"""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import threading
import time
from urllib.parse import parse_qs, urlparse

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(HERE))
import ask as ask_mod  # noqa: E402
import diffwriter  # noqa: E402
from lint import PRIMITIVES  # noqa: E402
from scene_input import asset_directory, read_scene  # noqa: E402
from session import Session, fingerprint, write_if_changed  # noqa: E402

IR_TOKEN = re.compile(r'"(?:[^"\\]|\\.)*"|\S+')
# IR fields that translate an object, per kind (rect and arealight included for timeline poses)
SHIFT_KEYS = {"box": ("lo", "hi"), "rbox": ("c",), "sphere": ("c",), "torus": ("c",), "cyl": ("a", "b"),
              "mesh": ("pos",), "rect": ("c",), "arealight": ("loc", "target")}
UNBAKED = ("rot", "scale", "col", "em", "aux", "rough", "vis")
QUALITY = {"draft": ("fast", 1), "final": ("final", 4)}


def shift_ir_line(line, delta):
    """Translate one primitive's IR line by `delta` (the IR writes positions with 5 decimals)."""
    tokens = list(IR_TOKEN.finditer(line))
    if not tokens:
        return line
    keys = SHIFT_KEYS.get(tokens[0].group(), ())
    out, last, seen = [], 0, set()
    for n, tok in enumerate(tokens):
        if tok.group() in keys and tok.group() not in seen and 0 < n < len(tokens) - 3:
            seen.add(tok.group())
            for axis in range(3):
                value = tokens[n + 1 + axis]
                try:
                    moved = f"{float(value.group()) + delta[axis]:.5f}"
                except ValueError:
                    return line
                out.append(line[last:value.start()] + moved)
                last = value.end()
    if tokens[0].group() == "mesh" and "pos" not in seen and any(delta):
        return line.rstrip("\n") + " pos " + " ".join(f"{d:.5f}" for d in delta) + ("\n" if line.endswith("\n") else "")
    return "".join(out) + line[last:]


class Viewport:
    """One scene, one warm session, and the state the page needs."""

    def __init__(self, scene, width=960, height=540):
        self.scene = Path(scene).resolve()
        if not self.scene.exists():
            raise ValueError(f"no such scene: {self.scene}")
        self.asset_dir = str(asset_directory(self.scene))
        try:
            self.source = diffwriter.source_file(self.scene)
        except diffwriter.Refusal:
            self.source = None
        self.size = (width, height)
        self.work = ROOT / "out" / "viewport" / hashlib.sha1(str(self.scene).encode()).hexdigest()[:12]
        (self.work / "frames").mkdir(parents=True, exist_ok=True)
        self.session = Session()
        self.lock = threading.RLock()
        self.write_lock = threading.Lock()
        self.fp = None
        self.ir = self.stream = None
        self.parsed = None
        self.lines = self.prims = None
        self.bounds_cache = None
        self.compile_error = None
        self.compile_ms = 0.0
        self.version = 0          # bumps whenever the compiled scene changes
        self.fold = (-1, None)    # (frame index, folded stream state)
        self.next_id = 0
        self.inflight = None
        self.frames = {}          # render id -> PNG bytes (the newest few)
        self.latest = None
        self.last = None          # metadata of the newest finished render
        self.last_diff = None
        self.undo = None

    # -------------------------------------------------------------- compile

    def adopt(self, ir, stream):
        self.ir, self.stream = ir, [line for line in stream.splitlines() if line.strip()]
        self.parsed = ask_mod.Scene(ir, self.asset_dir)
        self.lines = ir.splitlines(keepends=True)
        self.prims = [n for n, line in enumerate(self.lines)
                      if not line.startswith("#") and line.split(None, 1)[:1] and line.split(None, 1)[0] in PRIMITIVES]
        if len(self.prims) != len(self.parsed.objects):
            raise ValueError("internal: primitive index does not match the ask scene")
        self.bounds_cache = None
        self.fold = (-1, None)
        self.fps = 24.0
        if len(self.stream) > 1:
            try:
                step = float(json.loads(self.stream[1]).get("time", 0)) - float(json.loads(self.stream[0]).get("time", 0))
                if step > 0:
                    fps = 1.0 / step  # times are written with 5 decimals
                    self.fps = round(fps) if abs(fps - round(fps)) < 0.05 else round(fps, 3)
            except (ValueError, TypeError):
                pass
        self.version += 1

    def ensure_compiled(self):
        """Recompile when a source that can change the IR changed (also edits made in an editor)."""
        fp = fingerprint(self.scene)
        if fp == self.fp:
            return
        t0 = time.perf_counter()
        try:
            ir, stream = read_scene(self.scene)
            self.adopt(ir, stream)
            self.compile_error = None
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            # keep the last good scene on screen; the page shows the error
            self.compile_error = f"the scene does not compile right now: {error}"
            if self.ir is None:
                raise ValueError(self.compile_error)
        self.fp = fp
        self.compile_ms = round((time.perf_counter() - t0) * 1000, 1)

    # -------------------------------------------------------------- timeline

    def frame_state(self, frame):
        """Fold stream records 0..frame: omitted keys keep their previous value."""
        if frame is None or frame < 0 or not self.stream:
            return None
        frame = min(int(frame), len(self.stream) - 1)
        at, state = self.fold
        if state is None or at > frame:
            at, state = -1, {"cam": {}, "exposure": None, "pos": {}, "not_applied": set(), "time": 0.0}
        for n in range(at + 1, frame + 1):
            record = json.loads(self.stream[n])
            state["cam"].update(record.get("cam") or {})
            state["time"] = record.get("time", state["time"])
            if "exposure" in record:
                state["exposure"] = record["exposure"]
            if record.get("overlay"):
                state["not_applied"].add("overlay")
            for obj in record.get("objs") or []:
                if "pos" in obj:
                    state["pos"][int(obj["i"])] = obj["pos"]
                state["not_applied"].update(k for k in UNBAKED if k in obj)
        self.fold = (frame, state)
        return {"frame": frame, **state}

    def offsets(self, frame, nudge):
        """Object index -> translation applied on top of the compiled scene."""
        state = self.frame_state(frame)
        offsets = {i: list(p) for i, p in (state["pos"].items() if state else [])}
        if nudge:
            obj = self.find(nudge["object"])
            base = offsets.get(obj.index, [0.0, 0.0, 0.0])
            offsets[obj.index] = [b + float(d) for b, d in zip(base, nudge["delta"])]
        return state, {i: v for i, v in offsets.items() if any(v) and 0 <= i < len(self.prims)}

    def baked(self, offsets):
        """Write the IR with `offsets` applied to a stable path, so unchanged geometry stays cached."""
        if offsets:
            lines = list(self.lines)
            for i, delta in offsets.items():
                lines[self.prims[i]] = shift_ir_line(lines[self.prims[i]], delta)
            text = "".join(lines)
        else:
            text = self.ir
        cfx = self.work / "view.cfx"
        write_if_changed(cfx, text)
        return cfx

    # -------------------------------------------------------------- objects

    def find(self, object_id):
        found = self.parsed.select(object_id)
        if len(found) != 1:
            raise ValueError(f"{object_id!r} names {len(found)} objects")
        return found[0]

    def base_bounds(self):
        if self.bounds_cache is None:
            cache = []
            for obj in self.parsed.objects:
                try:
                    lo, hi = obj.shape.aabb()
                    cache.append((list(lo), list(hi)))
                except (ValueError, OSError, KeyError) as error:
                    cache.append(str(error))
            self.bounds_cache = cache
        return self.bounds_cache

    def describe(self, obj, offsets=None):
        out = obj.describe()
        box = self.base_bounds()[obj.index]
        if isinstance(box, str):
            out["bounds_error"] = box
            return out
        off = (offsets or {}).get(obj.index, [0.0, 0.0, 0.0])
        lo = [round(a + d, 5) for a, d in zip(box[0], off)]
        hi = [round(a + d, 5) for a, d in zip(box[1], off)]
        out.update({"min": lo, "max": hi, "center": [round((a + b) / 2, 5) for a, b in zip(lo, hi)]})
        if obj.flags:
            out["flags"] = obj.flags
        return out

    def objects(self, frame=None):
        with self.lock:
            self.ensure_compiled()
            _, offsets = self.offsets(frame, None)
            return [self.describe(o, offsets) for o in self.parsed.objects]

    def object(self, object_id, frame=None):
        with self.lock:
            self.ensure_compiled()
            obj = self.find(object_id)
            _, offsets = self.offsets(frame, None)
            out = self.describe(obj, offsets)
            out["editable"] = self.editable(out["id"])
            return out

    def editable(self, object_id):
        if self.source is None:
            return {"editable": False, "reason": "the scene is .cfx IR; there is no source to write to"}
        return diffwriter.explain(self.scene, self.ir, object_id)

    def camera(self):
        cam = self.parsed.camera
        return {"pos": list(cam["pos"]), "target": list(cam["target"]), "lens": cam.get("lens", 50.0),
                "shift": list(cam.get("shift", (0.0, 0.0))), "roll": cam.get("roll", 0.0)}

    def state(self):
        with self.lock:
            self.ensure_compiled()
            return {"ok": True, "scene": str(self.scene), "source": str(self.source) if self.source else None,
                    "version": self.version, "size": list(self.size), "camera": self.camera(),
                    "timeline": {"frames": len(self.stream), "fps": self.fps,
                                 "animates_camera": any('"cam"' in line for line in self.stream[:2])},
                    "objects": [self.describe(o) for o in self.parsed.objects],
                    "compile_error": self.compile_error, "compile_ms": self.compile_ms,
                    "last_diff": self.last_diff, "can_undo": self.undo is not None}

    def poll(self):
        """Cheap change check for the page: has the source changed under the viewport?"""
        with self.lock:
            try:
                self.ensure_compiled()
            except ValueError:
                pass
            return {"ok": True, "version": self.version, "compile_error": self.compile_error}

    # -------------------------------------------------------------- render + pick

    def render(self, params):
        quality = params.get("quality", "draft")
        if quality not in QUALITY:
            raise ValueError("quality must be draft or final")
        profile, spp = QUALITY[quality]
        frame = params.get("frame")
        with self.lock:
            self.ensure_compiled()
            state, offsets = self.offsets(frame, params.get("nudge"))
            cfx = self.baked(offsets)
            view = dict(params.get("view") or {})
            if state and state["cam"] and (params.get("scene_camera") or not view):
                view = {k: state["cam"][k] for k in ("pos", "target", "lens", "focus", "fstop", "shift", "bokeh", "roll")
                        if k in state["cam"]}
            self.next_id += 1
            rid = self.next_id
            width, height = int(params.get("w") or self.size[0]), int(params.get("h") or self.size[1])
            request = {"op": "render", "id": rid, "scene": str(cfx), "asset_dir": self.asset_dir,
                       "out": str(self.work / "frames" / f"f{rid % 4}.png"), "w": width, "h": height,
                       "profile": profile, "spp": int(params.get("spp") or spp)}
            if view:
                request["view"] = {k: v for k, v in view.items() if v is not None}
            if state and state["exposure"]:
                request["exposure"] = state["exposure"]
            if state:
                request["t"] = state["time"]
            if params.get("continue_from"):
                request["continue_from"] = int(params["continue_from"])
            if self.inflight is not None:
                request["supersedes"] = self.inflight  # a newer request cancels the one in flight
            prepared, entry = self.session.prepare(request)
            entry["asset_dir"] = self.asset_dir  # the baked .cfx lives in out/, its assets do not
            waiter = self.session.daemon.send({k: v for k, v in prepared.items() if not k.startswith("_")})
            self.inflight = rid
            version = self.version
        if not waiter["event"].wait(600):
            raise ValueError("render timed out")
        with self.lock:
            reply = self.session.finish(prepared, entry, waiter["reply"])
            if self.inflight == rid:
                self.inflight = None
            if not reply.get("ok") or reply.get("cancelled"):
                return {"ok": False, "id": rid, "cancelled": bool(reply.get("cancelled")),
                        "error": reply.get("error", "cancelled")}
            cam = self.parsed.make_camera(request.get("view"), width, height)
            used = {"pos": list(cam.pos), "target": list(cam.target), "lens": cam.lens, "shift": list(cam.shift),
                    "roll": cam.roll}
            self.frames[rid] = Path(reply["out"]).read_bytes()
            for old in sorted(self.frames)[:-6]:
                del self.frames[old]
            self.latest = rid
            info = None
            if state:
                info = {"frame": state["frame"], "time": state["time"], "moved_objects": len(state["pos"]),
                        "has_camera": bool(state["cam"]), "not_applied": sorted(state["not_applied"])}
            self.last = {"id": rid, "w": width, "h": height, "view": used, "frame": frame, "version": version}
            return {"ok": True, "id": rid, "image": f"/frame/{rid}.png", "w": width, "h": height, "view": used,
                    "quality": quality, "profile": reply.get("profile"), "spp_total": reply.get("spp_total"),
                    "tier": reply.get("tier"), "ms": reply.get("ms", {}).get("total"), "frame_info": info,
                    "version": version, "compile_error": self.compile_error}

    def pick(self, params):
        with self.lock:
            if self.last is None:
                raise ValueError("pick needs a rendered frame")
            if "u" in params:
                x, y = int(float(params["u"]) * self.last["w"]), int(float(params["v"]) * self.last["h"])
            else:
                x, y = int(params["x"]), int(params["y"])
            x, y = min(max(x, 0), self.last["w"] - 1), min(max(y, 0), self.last["h"] - 1)
            reply = self.session.call({"op": "pick", "x": x, "y": y})
            if not reply.get("ok"):
                raise ValueError(reply.get("error", "pick failed"))
            out = {"ok": True, "hit": bool(reply.get("hit")), "x": x, "y": y}
            if out["hit"] and "object" in reply:
                _, offsets = self.offsets(self.last["frame"], None)
                obj = self.parsed.objects[reply["object"]["index"]]
                out["object"] = self.describe(obj, offsets)
                out["object"]["editable"] = self.editable(out["object"]["id"])
                out["bbox_px"] = reply.get("bbox_px")
            return out

    # -------------------------------------------------------------- write-back

    def written(self, kind, result):
        """Record a verified write and adopt the IR it was verified against (no second compile)."""
        with self.lock:
            if result.get("written"):
                self.undo = {"before": result["before"], "after": result["after"], "what": kind}
                self.adopt(result["ir"], result["stream"])
                self.fp = fingerprint(self.scene)
            self.last_diff = {"kind": kind, "diff": result["diff"], "file": result["file"],
                              "line": result.get("line"), "written": bool(result.get("written")),
                              "at": time.strftime("%H:%M:%S")}
            return {**diffwriter.public(result), "version": self.version, "can_undo": self.undo is not None}

    def edit(self, kind, action):
        if self.source is None:
            return {"ok": False, "refused": True, "reason": "the scene is .cfx IR; there is no source to write to"}
        with self.write_lock:
            try:
                return self.written(kind, action())
            except diffwriter.Refusal as refusal:
                return refusal.as_dict()

    def move(self, params):
        delta = [float(x) for x in params["delta"]]
        out = self.edit(f"move {params['object']}", lambda: diffwriter.move_object(self.scene, params["object"], delta))
        if out.get("ok"):
            out["bounds"] = self.object(out["object"])
        return out

    def save_camera(self, params):
        return self.edit("camera", lambda: diffwriter.set_camera(self.scene, params["pos"], params["target"]))

    def undo_last(self):
        with self.write_lock, self.lock:
            if self.undo is None:
                return {"ok": False, "refused": True, "reason": "nothing to undo"}
            try:
                diffwriter.write_atomic(self.source, self.undo["after"], self.undo["before"])
            except diffwriter.Refusal as refusal:
                return refusal.as_dict()
            diff = diffwriter.unified(self.undo["after"].decode("utf-8"), self.undo["before"].decode("utf-8"), self.source)
            self.last_diff = {"kind": "undo " + self.undo["what"], "diff": diff, "file": str(self.source),
                              "written": True, "at": time.strftime("%H:%M:%S")}
            self.undo = None
            self.ensure_compiled()
            return {"ok": True, "diff": diff, "file": str(self.source), "version": self.version, "can_undo": False}

    def close(self):
        self.session.close()


def make_handler(viewport):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def send(self, status, body, content_type="application/json"):
            if not isinstance(body, bytes):
                body = json.dumps(body, separators=(",", ":")).encode()
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass

        def guarded(self, action):
            try:
                self.send(200, action())
            except (ValueError, KeyError, TypeError, OSError, RuntimeError, subprocess.SubprocessError) as error:
                message = f"missing {error.args[0]!r}" if isinstance(error, KeyError) else str(error)
                self.send(400, {"ok": False, "error": message})

        def do_GET(self):
            url = urlparse(self.path)
            query = {k: v[0] for k, v in parse_qs(url.query).items()}
            frame = int(query["frame"]) if query.get("frame", "").lstrip("-").isdigit() else None
            if url.path in ("/", "/index.html"):
                return self.send(200, (HERE / "index.html").read_bytes(), "text/html; charset=utf-8")
            if url.path == "/api/state":
                return self.guarded(viewport.state)
            if url.path == "/api/poll":
                return self.guarded(viewport.poll)
            if url.path == "/api/objects":
                return self.guarded(lambda: {"ok": True, "objects": viewport.objects(frame)})
            if url.path == "/api/object":
                return self.guarded(lambda: {"ok": True, "object": viewport.object(query["id"], frame)})
            match = re.fullmatch(r"/frame/(latest|\d+)\.png", url.path)
            if match:
                rid = viewport.latest if match[1] == "latest" else int(match[1])
                data = viewport.frames.get(rid)
                if data is None:
                    return self.send(404, {"ok": False, "error": "no such frame"})
                return self.send(200, data, "image/png")
            self.send(404, {"ok": False, "error": "not found"})

        def do_POST(self):
            try:
                length = int(self.headers.get("Content-Length") or 0)
                params = json.loads(self.rfile.read(length) or b"{}")
                if not isinstance(params, dict):
                    raise ValueError("the body must be a JSON object")
            except ValueError as error:
                return self.send(400, {"ok": False, "error": f"bad JSON body: {error}"})
            routes = {"/api/render": viewport.render, "/api/pick": viewport.pick, "/api/move": viewport.move,
                      "/api/camera": viewport.save_camera, "/api/undo": lambda _: viewport.undo_last()}
            action = routes.get(urlparse(self.path).path)
            if action is None:
                return self.send(404, {"ok": False, "error": "not found"})
            self.guarded(lambda: action(params))

    return Handler


def main():
    parser = argparse.ArgumentParser(description="CleverFX live viewport (127.0.0.1 only)")
    parser.add_argument("scene", help="scene package directory, .clvr program or .cfx IR")
    parser.add_argument("--port", type=int, default=8765, help="port (0 picks a free one)")
    parser.add_argument("--w", type=int, default=960)
    parser.add_argument("--h", type=int, default=540)
    args = parser.parse_args()
    if not (ROOT / "out" / "cleverfx-rt").is_file():
        print("cleverfx viewport: renderer not built: run ./cleverfx build", file=sys.stderr)
        return 1
    try:
        viewport = Viewport(args.scene, args.w, args.h)
        httpd = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(viewport))
    except (OSError, ValueError) as error:
        print(f"cleverfx viewport: {error}", file=sys.stderr)
        return 1
    httpd.daemon_threads = True

    def stop(*_):
        threading.Thread(target=httpd.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)
    print(f"cleverfx viewport: http://127.0.0.1:{httpd.server_address[1]}/  scene {viewport.scene}", flush=True)
    try:
        httpd.serve_forever()
    finally:
        httpd.server_close()
        viewport.close()
    print("cleverfx viewport: stopped", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
