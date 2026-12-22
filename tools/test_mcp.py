#!/usr/bin/env python3
"""End-to-end CleverFX MCP smoke test. Run after ./cleverfx build."""

import json
from pathlib import Path
import select
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
VAULT = {"path": "examples/kinetic_vault"}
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


class Client:
    def __init__(self, process):
        self.process = process
        self.request_id = 0

    def send(self, method, params=None, request_id=None):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        if request_id is not None:
            msg["id"] = request_id
        self.process.stdin.write(json.dumps(msg).encode() + b"\n")
        self.process.stdin.flush()

    def request(self, method, params=None):
        self.request_id += 1
        self.send(method, params, self.request_id)
        assert select.select([self.process.stdout], [], [], 180)[0], f"{method} timed out"
        reply = json.loads(self.process.stdout.readline())
        assert reply["jsonrpc"] == "2.0" and reply["id"] == self.request_id, reply
        assert "error" not in reply, reply
        return reply["result"]

    def call(self, name, args=None):
        return self.request("tools/call", {"name": name, "arguments": args or {}})


def check_tools(client):
    hello = client.request("initialize", {
        "protocolVersion": "2025-11-25", "capabilities": {},
        "clientInfo": {"name": "cleverfx-smoke", "version": "1"},
    })
    assert hello["protocolVersion"] == "2025-11-25" and "tools" in hello["capabilities"], hello
    client.send("notifications/initialized")

    listing = client.request("tools/list")
    assert [tool["name"] for tool in listing["tools"]] == [
        "load", "edit", "render", "vary", "see", "ask", "inspect", "lint", "animate", "import", "spec",
        "preview", "render_view", "pick", "live"]
    # An agent pays for this list in every conversation: the budget is 2250 tokens. 864 bytes of it once
    # measured 212 tokens (BENCH_P3_AGENT.md), so 5600 bytes are about 1400.
    size = len(json.dumps(listing, separators=(",", ":")).encode("utf-8"))
    assert size < 5600, f"tool schema is over its budget: {size}"
    print(f"tools/list PASS ({size} bytes, <5600)")

    spec = client.call("spec")
    assert not spec["isError"] and spec["content"][0]["text"] == (ROOT / "SPEC.md").read_text(), spec
    print("spec PASS")

    start = time.perf_counter()
    inspection = client.call("inspect", VAULT)
    assert not inspection["isError"], inspection
    stats = inspection["structuredContent"]
    assert (stats["primitives"], stats["materials"], stats["lights"], stats["frames"]) == (25, 14, 4, 72), stats
    assert stats["headroom"] > 0 and not stats["camera_unsafe"] and not stats["issues"], stats
    print(f"inspect PASS ({(time.perf_counter() - start) * 1000:.0f} ms)")

    inline = client.call("inspect", {"source": SOURCE})
    assert not inline["isError"] and inline["structuredContent"]["primitives"] == 4, inline
    bad = client.call("inspect", {**VAULT, "source": SOURCE})
    assert bad["isError"] and "exactly one" in bad["content"][0]["text"], bad
    print("inspect source and invalid arguments PASS")

    preview = client.call("preview", VAULT)
    assert not preview["isError"], preview
    shot = preview["structuredContent"]
    path = Path(shot["path"])
    try:
        assert path.stat().st_size > 0 and shot["ms"] > 0, shot
    finally:
        path.unlink(missing_ok=True)
    oracle = shot.get("oracle")  # judged last, so that it hides nothing
    print(f"preview PASS ({shot['ms']} ms)")

    # Strict, the default of `preview`, refuses what is beyond doubt. Dark is not black: one bright dot, or dusk, passes.
    scene = "camera pos 0 -4 1 target {to} lens 50\nsky zenith {sky} nadir {sky}\nmaterial m plastic col 0.5 0.3 0.2\nmaterial e emit emit 5 5 5\nsphere c 0 0 0 r {r} mat {m}\n"
    dark, inside = dict(sky="0 0 0", to="0 0 0", r=1, m="m"), dict(w=640, h=360, spp=4)
    with tempfile.TemporaryDirectory(prefix="cfx-mcp-test-") as work:
        work = Path(work).resolve()
        for name, change, args, fault in (("unlit", {}, {}, "is black"), ("night", {"sky": ".002 .002 .002"}, {}, "is black"),
                                          ("dusk", {"sky": ".02 .02 .03"}, {}, None), ("one bright dot", {"m": "e", "r": .02}, {}, None),
                                          ("nothing in view", {"sky": ".3 .3 .3", "to": "0 -9 1"}, {}, "is empty"),
                                          ("overexposed", {"m": "e"}, {"exposure": 4}, "is overexposed"),
                                          ("unlit, not strict", {}, {"strict": False}, None), ("unlit film", {}, {"out": str(work / "f.mp4"), "frames": 3}, "is black")):
            (work / "s.cfx").write_text(scene.format(**{**dark, **change}))
            got = client.call("preview", {"path": str(work / "s.cfx"), "out": str(work / "o.png"), **inside, **args})
            said = got["structuredContent"].get("error", "")
            assert got["isError"] == bool(fault) and (fault or "") in said and ('"strict": false' in said) == bool(fault), (name, got)
            assert set(got["structuredContent"]["oracle"]) >= {"ok", "issues", "luma", "edge"}, (name, got)
        assert not list((ROOT / "out/mcp").glob("*-middle.png"))
    print("strict PASS (black, empty and overexposed refused; dusk and one bright dot pass)")

    # v2: warm session tools
    first = client.call("render_view", {**VAULT, "profile": "fast"})
    assert not first["isError"], first
    view = {"pos": [-3.6, -6.3, 2.3], "target": [0.0, 0.0, 1.32], "lens": 62.0}
    start = time.perf_counter()
    tweak = client.call("render_view", {**VAULT, "profile": "fast", "view": view})
    wall = (time.perf_counter() - start) * 1000
    shot = tweak["structuredContent"]
    assert not tweak["isError"] and shot["tier"] == "reused" and Path(shot["out"]).read_bytes()[:4] == b"\x89PNG", tweak
    print(f"render_view PASS (warm camera tweak {wall:.0f} ms over MCP, daemon {shot['ms']['total']} ms)")
    more = client.call("render_view", {**VAULT, "profile": "fast", "view": view, "continue": True})
    assert not more["isError"] and more["structuredContent"]["spp_total"] == 2, more
    picked = client.call("pick", {"x": 960, "y": 540})
    assert not picked["isError"] and "hit" in picked["structuredContent"], picked
    print(f"pick PASS ({json.dumps(picked['structuredContent'].get('object'), separators=(',', ':'))})")
    asked = client.call("ask", {**VAULT, "queries": [{"op": "bounds", "object": "all"},
                                                     {"op": "auto_frame", "object": "0", "fill": 0.5}]})
    answers = asked["structuredContent"]["answers"]
    assert not asked["isError"] and answers[0]["ok"] and answers[1]["view"]["lens"] == 62.0, asked
    bad = client.call("pick", {"x": 99999, "y": 0})
    assert bad["isError"], bad
    print("ask PASS")

    # v3: the live renderer. Edits are absolute, `reset` undoes them, a bad request stops the batch.
    small = {"op": "render", "w": 320, "h": 180, "spp": 4, "see": 3}
    batch = client.call("live", {"show": True, "requests": [
        {"op": "load", "scene": "examples/kinetic_vault"}, small, {"op": "set", "edits": [{"obj": 0, "visible": False}]},
        small, {"op": "reset"}, small]})
    assert not batch["isError"], batch
    replies = json.loads(batch["content"][0]["text"])["replies"]
    before, hidden, after = replies[1], replies[3], replies[5]
    assert [r["ok"] for r in replies] == [True] * 6 and len(before["visible"]) == 3, replies
    assert all(o["obj"] != 0 for o in hidden["visible"]) and after["visible"] == before["visible"], replies
    assert batch["content"][1]["mimeType"] == "image/png" and batch["content"][1]["data"].startswith("iVBOR"), "no picture"
    sheet = client.call("live", {"requests": [{"op": "vary", "w": 160, "h": 88, "spp": 1, "variants": [{}, {}, {}]}]})
    sheet = json.loads(sheet["content"][0]["text"])["replies"][0]
    assert sheet["ok"] and (sheet["w"], sheet["h"]) == (320, 176), sheet
    Path(sheet["out"]).unlink()
    bad = client.call("live", {"requests": [{"op": "set", "edits": [{"obj": 9999}]}, small]})
    assert bad["isError"] and len(json.loads(bad["content"][0]["text"])["replies"]) == 1, bad
    for r in (before, hidden, after):
        Path(r["out"]).unlink()
    print(f"live PASS (edited frame {hidden['ms']:.0f} ms)")
    assert oracle and oracle["ok"] and oracle["issues"] == [] and oracle["edge"] > 0 and oracle["p05"] < oracle["p95"], \
        f"preview returns no oracle verdict (strict sees clipping only, not a black picture): {oracle}"


def main():
    with tempfile.TemporaryFile() as errors:
        with subprocess.Popen(
            [ROOT / "cleverfx", "mcp"], cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors,
        ) as process:
            try:
                check_tools(Client(process))
                process.stdin.close()
                assert process.wait(timeout=10) == 0, "MCP did not exit cleanly on EOF"
                assert not process.stdout.read(), "unexpected output after last response"
            except BaseException:
                process.kill()
                errors.seek(0)
                print(errors.read().decode(errors="replace"))
                raise
    print("MCP end-to-end PASS")


if __name__ == "__main__":
    main()
