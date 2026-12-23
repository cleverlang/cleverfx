#!/usr/bin/env python3
"""The CleverLang session daemon and MCP server, end to end through ./cleverfx.

  session: JSON-lines protocol, the four reuse tiers, scene cache, ask, stats, errors,
           a .clvr scene compiled through the launcher's helper
  mcp:     handshake, tools/list (byte-equal to tools/cleverfx_mcp.py), JSON-RPC errors,
           spec, inspect (path, package, inline source), ask, argument validation
  gpu:     render / render_view / pick through out/cleverfx-rt --session, when it is built

  python3 tests/host/test_session_mcp.py
"""
import json
import os
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from common import ROOT, close

import cleverfx_mcp  # noqa: E402  (tools/)
import lint  # noqa: E402

GPU = (ROOT / "out/cleverfx-rt").is_file() and (ROOT / "out/cleverfx_core").is_file()
BASE = """camera pos 0 -6 2 target 0 0 1 lens 50
sky zenith 0.2 0.3 0.6 nadir 0.9 0.9 0.9
material m plastic col 0.8 0.2 0.2
material g plastic col 0.5 0.5 0.5
box c 0 0 -0.05 size 10 10 0.1 mat g
sphere c 0 0 1 r 1 mat m # name: hero
cyl a 2 0 0 b 2 0 1.5 r 0.3 mat m
"""
SOURCE = """package mcp_smoke
import std.*
import cleverfx.*
fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    val m = metal(Metal())
    sphere(Sphere(mat = m))
    threePointRig(v3(0.0f32, 0.0f32, 0.0f32))
  }
}
"""
checks = 0


def check(cond, what):
    global checks
    checks += 1
    if not cond:
        raise AssertionError(what)


class Peer:
    def __init__(self, sub):
        self.errors = tempfile.TemporaryFile()
        self.proc = subprocess.Popen([ROOT / "cleverfx", sub], cwd=ROOT, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=self.errors)

    def send(self, obj):
        self.proc.stdin.write((obj if isinstance(obj, str) else json.dumps(obj)).encode() + b"\n")
        self.proc.stdin.flush()

    def read(self, timeout=240):
        if not select.select([self.proc.stdout], [], [], timeout)[0]:
            self.errors.seek(0)
            raise AssertionError("no reply: " + self.errors.read().decode(errors="replace")[-800:])
        line = self.proc.stdout.readline()
        check(line, "peer closed its output")
        return json.loads(line)

    def ask(self, obj, timeout=240):
        t0 = time.perf_counter()
        self.send(obj)
        reply = self.read(timeout)
        return reply, (time.perf_counter() - t0) * 1000

    def close(self):
        self.proc.stdin.close()
        status = self.proc.wait(timeout=20)
        rest = self.proc.stdout.read()
        return status, rest


def test_session(work):
    scene = work / "cur.cfx"
    scene.write_text(BASE)
    s = Peer("session")
    hello = s.read()
    check(hello.get("ready") is True, hello)
    rid = 0

    def plan(text=None):
        nonlocal rid
        rid += 1
        if text is not None:
            time.sleep(0.01)
            scene.write_text(text)
        reply, ms = s.ask({"id": rid, "op": "plan", "scene": str(scene)})
        check(reply["id"] == rid and reply["ok"], reply)
        return reply, ms

    first, _ = plan()
    check(first["tier"] == "reloaded" and first["blas_built"] == 3 and first["tlas_rebuilt"], first)
    same, ms = plan()
    check(same["tier"] == "reused" and not same["compiled"], same)
    print(f"session tier reused        {ms:6.2f} ms round trip (front {same['front_ms']} ms)")
    for name, text, tier, built in (
        ("camera only", BASE.replace("pos 0 -6 2", "pos 1 -7 3"), "reused", 0),
        ("material", BASE.replace("pos 0 -6 2", "pos 1 -7 3").replace("col 0.8 0.2 0.2", "col 0.1 0.9 0.2"), "updated", 0),
        ("moved object", BASE.replace("sphere c 0 0 1", "sphere c 1 1 1"), "rebuilt_tlas", 0),
        ("new shape", BASE.replace("r 1 mat m #", "r 1.25 mat m #"), "reloaded", 1),
        ("cached shape again", BASE, "rebuilt_tlas", 0),
        ("added object", BASE + "sphere c -2 0 0.5 r 0.5 mat m\n", "reloaded", 1),
        ("flags only", BASE.replace("mat g", "mat g noshadow") + "sphere c -2 0 0.5 r 0.5 mat m\n", "rebuilt_tlas", 0),
    ):
        reply, ms = plan(text)
        check(reply["tier"] == tier and reply["blas_built"] == built, f"{name}: {reply}")
        print(f"session tier {reply['tier']:<13} ({name}) {ms:6.2f} ms")
    scene.write_text(BASE)
    reply, _ = s.ask({"id": 50, "op": "ask", "scene": str(scene),
                      "queries": ["bounds hero", {"op": "contact", "a": "hero", "b": 0}, "ray '0 0 9' 0,0,-1"]})
    check(reply["ok"] and [a["ok"] for a in reply["answers"]] == [True] * 3, reply)
    check(reply["answers"][0]["max"] == [1.0, 1.0, 2.0] and reply["answers"][1]["status"] == "touching"
          and reply["answers"][2]["object"]["name"] == "hero" and reply["answers"][2]["distance"] == 7.0, reply)
    reply, ms = s.ask({"id": 51, "op": "ask", "queries": ["screen hero"], "view": {"pos": [0, -9, 1], "target": [0, 0, 1]}})
    check(reply["ok"] and reply["answers"][0]["visible"], reply)
    print(f"session ask (cached scene) {ms:6.2f} ms")
    for bad, fragment in (("garbage", "not valid JSON"), ("[1]", "must be a JSON object"),
                          ({"id": 60, "op": "nope"}, "unknown op"), ({"id": 61, "op": "plan", "scene": "nope.cfx"}, "no such scene"),
                          ({"id": 62, "op": "plan", "scene": str(work / "take.cfx")}, "take(...)")):
        (work / "take.cfx").write_text(BASE + "take prim 1 path x.cfxtake\n")
        reply, _ = s.ask(bad)
        check(reply["ok"] is False and fragment in reply["error"], reply)
    # a scene program: compiled by the launcher's helper, then a cache hit
    reply, ms = s.ask({"id": 70, "op": "plan", "scene": "examples/kinetic_vault"})
    check(reply["ok"] and reply["primitives"] == 25 and reply["tier"] == "reloaded", reply)
    again, ms2 = s.ask({"id": 71, "op": "plan", "scene": "examples/kinetic_vault"})
    check(again["ok"] and again["tier"] == "reused" and not again["compiled"], again)
    print(f"session .clvr scene        {ms:6.0f} ms first, {ms2:.1f} ms warm")
    if GPU:
        out = work / "shot.png"
        reply, ms = s.ask({"id": 80, "op": "render", "scene": "examples/kinetic_vault", "profile": "fast", "out": str(out)}, 600)
        check(reply["ok"] and out.read_bytes()[:4] == b"\x89PNG" and "front_tier" in reply, reply)
        view = {"pos": [-3.6, -6.3, 2.3], "target": [0.0, 0.0, 1.32], "lens": 62.0}
        warm, ms2 = s.ask({"id": 81, "op": "render", "scene": "examples/kinetic_vault", "profile": "fast", "view": view,
                           "out": str(out)}, 600)
        check(warm["ok"] and warm["tier"] == "reused" and warm["front_tier"] == "reused", warm)
        pick, _ = s.ask({"id": 82, "op": "pick", "x": 960, "y": 540})
        check(pick["ok"] and "hit" in pick and (not pick["hit"] or "object" in pick), pick)
        print(f"session GPU render         {ms:6.0f} ms cold, {ms2:.0f} ms warm camera tweak; pick {json.dumps(pick.get('object'))}")
    else:
        reply, _ = s.ask({"id": 80, "op": "render", "scene": str(scene)})
        check(reply["ok"] is False and reply["id"] == 80 and "front_tier" in reply and "not built" in reply["error"], reply)
    stats, _ = s.ask({"id": 90, "op": "stats"})
    check(stats["ok"] and stats["tiers"]["reloaded"] >= 3 and stats["blas_cached"] >= 5, stats)
    s.send({"id": 99, "op": "quit"})
    check(s.proc.wait(timeout=20) == 0, "session did not exit on quit")
    print(f"session PASS ({json.dumps(stats['tiers'])})")


def test_gpu_tiers(work):
    """The IR-level tier the front half plans must be the tier the GPU daemon then needs."""
    scene = work / "gpu.cfx"
    s = Peer("session")
    check(s.read().get("gpu") is True, "helper not offered")
    moved = BASE.replace("sphere c 0 0 1", "sphere c 1 1 1")
    steps = (("first load", BASE, "reloaded"), ("unchanged", BASE, "reused"),
             ("camera only", BASE.replace("pos 0 -6 2", "pos 1 -7 3"), "reused"),
             ("material", BASE.replace("col 0.8 0.2 0.2", "col 0.1 0.9 0.2"), "updated"),
             ("moved object", moved, "rebuilt_tlas"),
             ("new shape", moved.replace("r 1 mat m #", "r 1.25 mat m #"), "reloaded"),
             ("cached shapes", BASE, "rebuilt_tlas"))
    for rid, (name, text, tier) in enumerate(steps, 1):
        time.sleep(0.01)
        scene.write_text(text)
        reply, ms = s.ask({"id": rid, "op": "render", "scene": str(scene), "profile": "fast", "out": str(work / "tier.png")}, 600)
        check(reply.get("ok") and reply["tier"] == tier and reply["front_tier"] == tier, f"{name}: {reply}")
        print(f"gpu tier {tier:<13} ({name}): front plan agrees with the daemon; {ms:6.0f} ms, BLAS built {reply.get('blas_built', 0)}")
    stats, _ = s.ask({"id": 20, "op": "stats"}, 60)
    check(stats.get("ok") and stats.get("daemon", {}).get("blas_cached", 0) >= 4, f"stats without the daemon's counters: {stats}")
    # a daemon that dies is restarted by the helper, and the front half forgets what was built
    import os
    import signal
    import subprocess
    table = [line.split(None, 2) for line in subprocess.run(["ps", "-axo", "pid=,ppid=,command="], capture_output=True, text=True).stdout.splitlines()]
    family, grew = {str(s.proc.pid)}, True
    while grew:  # only this session's daemon: other checkouts may be running their own
        more = {row[0] for row in table if len(row) == 3 and row[1] in family} - family
        grew = bool(more)
        family |= more
    mine = [int(row[0]) for row in table if len(row) == 3 and row[0] in family and "cleverfx-rt --session" in row[2] and "bash" not in row[2].split()[0]]
    check(len(mine) >= 1, f"daemon process not found under the session: {mine}")
    for pid in mine:
        os.kill(pid, signal.SIGKILL)
    time.sleep(0.3)
    dead, _ = s.ask({"id": 21, "op": "render", "scene": str(scene), "profile": "fast", "out": str(work / "tier.png")}, 600)
    check(not dead.get("ok") and dead.get("daemon_restarted") is True, f"dead daemon not reported: {dead}")
    again, ms = s.ask({"id": 22, "op": "render", "scene": str(scene), "profile": "fast", "out": str(work / "tier.png")}, 600)
    check(again.get("ok") and again["tier"] == "reloaded" and again["front_tier"] == "reloaded", f"after a restart: {again}")
    print(f"gpu daemon killed: reported, restarted, next render is tier reloaded on both sides ({ms:.0f} ms); "
          f"stats carry the daemon's counters ({stats['daemon'].get('blas_cached')} BLAS cached)")
    s.send({"id": 99, "op": "quit"})
    check(s.proc.wait(timeout=30) == 0, "session did not exit on quit")


def test_mcp(work):
    m = Peer("mcp")
    rid = 0

    def request(method, params=None):
        nonlocal rid
        rid += 1
        msg = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            msg["params"] = params
        reply, ms = m.ask(msg)
        check(reply["jsonrpc"] == "2.0" and reply["id"] == rid, reply)
        return reply, ms

    def call(name, args=None):
        reply, ms = request("tools/call", {"name": name, "arguments": args or {}})
        check("error" not in reply, reply)
        return reply["result"], ms

    hello, ms = request("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                       "clientInfo": {"name": "host-test", "version": "1"}})
    check(hello["result"]["protocolVersion"] == "2025-11-25" and "tools" in hello["result"]["capabilities"]
          and hello["result"]["serverInfo"]["name"] == "cleverfx", hello)
    print(f"mcp initialize             {ms:6.2f} ms")
    old, _ = request("initialize", {"protocolVersion": "1999-01-01"})
    check(old["result"]["protocolVersion"] == "2025-11-25", old)
    m.send({"jsonrpc": "2.0", "method": "notifications/initialized"})  # no response
    listing, _ = request("tools/list")
    tools = {tool["name"]: tool["inputSchema"]["properties"] for tool in listing["result"]["tools"]}
    for tool in cleverfx_mcp.TOOLS:  # the first server's tools keep their names and arguments
        check(set(tool["inputSchema"]["properties"]) <= set(tools.get(tool["name"], {})), f"{tool['name']} lost an argument")
    size = len(json.dumps(listing["result"], separators=(",", ":")))
    check(size < 5600, size)  # why: tools/test_mcp.py
    check(request("ping")[0]["result"] == {}, "ping")
    for raw, code in (("{nope", -32700), ("[1,2]", -32600), ('{"jsonrpc":"1.0","id":1,"method":"ping"}', -32600),
                      ('{"jsonrpc":"2.0","id":1.5,"method":"ping"}', -32600), ('{"jsonrpc":"2.0","id":7,"method":"nope"}', -32601),
                      ('{"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"nope"}}', -32602),
                      ('{"jsonrpc":"2.0","id":9,"method":"ping","params":[1]}', -32602),
                      ('{"jsonrpc":"2.0","id":10,"method":"initialize","params":{}}', -32602)):
        reply, _ = m.ask(raw)
        want = cleverfx_mcp.dispatch(json.loads(raw)) if code != -32700 else cleverfx_mcp.error(None, -32700, "Parse error")
        check(reply == want and reply["error"]["code"] == code, f"{raw}: {reply} != {want}")
    spec, _ = call("spec")
    check(not spec["isError"] and spec["content"][0]["text"] == (ROOT / "SPEC.md").read_text(), "spec")
    cfx, ms = call("inspect", {"path": "benchmarks/door7_shot.cfx"})
    want = lint.inspect((ROOT / "benchmarks/door7_shot.cfx").read_text(), None, None, ROOT / "benchmarks")
    check(not cfx["isError"] and close(cfx["structuredContent"], want) and json.loads(cfx["content"][0]["text"]) == cfx["structuredContent"], cfx)
    print(f"mcp inspect .cfx           {ms:6.2f} ms")
    vault, ms = call("inspect", {"path": "examples/kinetic_vault"})
    stats = vault["structuredContent"]
    check(not vault["isError"] and (stats["primitives"], stats["materials"], stats["lights"], stats["frames"]) == (25, 14, 4, 72)
          and not stats["issues"], vault)
    print(f"mcp inspect package        {ms:6.0f} ms")
    inline, ms = call("inspect", {"source": SOURCE})
    check(not inline["isError"] and inline["structuredContent"]["primitives"] == 4, inline)
    print(f"mcp inspect inline source  {ms:6.0f} ms")
    for args, fragment in (({"path": "examples/kinetic_vault", "source": SOURCE}, "exactly one"), ({}, "exactly one"),
                           ({"path": ""}, "invalid string for path"), ({"wobble": 1}, "unknown argument 'wobble'"),
                           ({"source": "no package here"}, "package declaration"), ({"path": "nope.cfx"}, "does not exist")):
        bad, _ = call("inspect", args)
        check(bad["isError"] and fragment in bad["content"][0]["text"], bad)
    for name, args, fragment in (("pick", {"x": 99999999999, "y": 0}, "x is out of range"),
                                 ("pick", {"x": 1, "y": 1}, "pick needs a previous render_view"),
                                 ("render", {"path": "benchmarks/door7_shot.cfx", "grade": "sepia"}, "invalid grade"),
                                 ("render_view", {"path": "a.cfx", "view": 3}, "view must be an object"),
                                 ("render_view", {"path": "a.cfx", "continue": 1}, "continue must be boolean"),
                                 ("ask", {"path": "a.cfx", "queries": {}}, "queries must be an array")):
        bad, _ = call(name, args)
        check(bad["isError"] and fragment in bad["content"][0]["text"], bad)
    asked, ms = call("ask", {"path": "examples/kinetic_vault", "queries": [
        {"op": "bounds", "object": "all"}, {"op": "auto_frame", "object": "0", "fill": 0.5}]})
    answers = asked["structuredContent"]["answers"]
    check(not asked["isError"] and answers[0]["ok"] and answers[1]["ok"] and answers[1]["view"]["lens"] == 62.0, asked)
    print(f"mcp ask                    {ms:6.2f} ms")
    if GPU:
        first, ms = call("render_view", {"path": "examples/kinetic_vault", "profile": "fast"})
        check(not first["isError"], first)
        view = {"pos": [-3.6, -6.3, 2.3], "target": [0.0, 0.0, 1.32], "lens": 62.0}
        tweak, ms2 = call("render_view", {"path": "examples/kinetic_vault", "profile": "fast", "view": view})
        shot = tweak["structuredContent"]
        check(not tweak["isError"] and shot["tier"] == "reused" and Path(shot["out"]).read_bytes()[:4] == b"\x89PNG", tweak)
        more, _ = call("render_view", {"path": "examples/kinetic_vault", "profile": "fast", "view": view, "continue": True})
        check(not more["isError"] and more["structuredContent"]["spp_total"] == 2, more)
        picked, _ = call("pick", {"x": 960, "y": 540})
        check(not picked["isError"] and "hit" in picked["structuredContent"], picked)
        print(f"mcp render_view            {ms:6.0f} ms cold, {ms2:.0f} ms warm camera tweak; pick "
              f"{json.dumps(picked['structuredContent'].get('object'))}")
        preview, ms = call("preview", {"path": "examples/kinetic_vault"})
        shot = preview.get("structuredContent", {})
        check(not preview["isError"] and Path(shot["path"]).stat().st_size > 0, preview)
        print(f"mcp preview                {ms:6.0f} ms")
        preview_verdict = shot.get("oracle", {}).get("ok")
    status, rest = m.close()
    check(status == 0 and not rest, f"mcp exit {status}, trailing {rest!r}")
    if GPU:  # last, so that it hides nothing
        check(preview_verdict, "mcp preview returns no oracle verdict: strict sees clipping only, not a black picture")
    print("mcp PASS")


def main():
    with tempfile.TemporaryDirectory(dir=os.path.realpath(ROOT / "out")) as work:
        test_session(Path(work))
        if GPU:
            test_gpu_tiers(Path(work))
        test_mcp(Path(work))
    print(f"PASS: {checks} checks" + ("" if GPU else " (GPU daemon not built: render/pick paths skipped)"))


if __name__ == "__main__":
    main()
