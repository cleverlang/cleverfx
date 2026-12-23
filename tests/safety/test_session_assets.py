#!/usr/bin/env python3
"""A warm session reads the meshes that the engine made for the loaded scene, and nothing else outside the scene's
own folder: not another scene's working folder, not through `..`, not through a link.
CFX_LIVE names an older renderer and CFX_LAUNCHER_UNDER_TEST an older launcher in the repo's root."""
from common import *
OBJ = "v 0 0 0\nv 1 0 0\nv 0 0 1\nf 1 2 3\n"


def scene(path):
    return HEAD + f"mesh path {path} pos 0 0 0 rot 0 0 0 scale 1 1 1 mat m1\n"


def test_only_the_scenes_own_folder():
    with scratch() as t:
        t = Path(t).resolve(); work = t / "work"; mine = work / "session/a"; other = work / "session/b"; assets = t / "assets"
        for d in (mine / "geometry", other / "geometry", assets, t / "private"): d.mkdir(parents=True)
        for f in (mine / "geometry/m.obj", other / "geometry/m.obj", work / "m.obj", assets / "m.obj", t / "private/m.obj"): f.write_text(OBJ)
        (assets / "link.obj").symlink_to(t / "private/m.obj"); (assets / "dir").symlink_to(t / "private")
        (mine / "geometry/link.obj").symlink_to(t / "private/m.obj")
        e = Live(CFX_SANDBOX="1", CFX_SANDBOX_WORK=str(work)); wrong = []
        for path, good in ((mine / "geometry/m.obj", True), ("m.obj", True), (assets / "m.obj", True),
                           (other / "geometry/m.obj", False), (work / "m.obj", False), (t / "private/m.obj", False),
                           (f"{mine}/../b/geometry/m.obj", False), ("../private/m.obj", False), ("../work/session/b/geometry/m.obj", False),
                           ("link.obj", False), ("dir/m.obj", False), (mine / "geometry/link.obj", False)):
            (mine / "scene.cfx").write_text(scene(path))
            r = e.ask(op="load", scene=str(mine / "scene.cfx"), asset_dir=str(assets))
            if r["ok"] != good: wrong.append((str(path).replace(str(t), "T"), r.get("error", "accepted")))
        # A scene that the engine did not prepare gets no working folder at all.
        (t / "stranger").mkdir(); (t / "stranger/m.obj").write_text(OBJ); (t / "stranger/scene.cfx").write_text(scene(t / "stranger/m.obj"))
        r = e.ask(op="load", scene=str(t / "stranger/scene.cfx"), asset_dir=str(assets))
        if r["ok"]: wrong.append(("a stranger's scene", "accepted"))
        e.close(); assert not wrong, wrong


def test_generated_meshes_in_a_session():
    """The example whose meshes the engine generates. Needs CLEVER_BIN."""
    with scratch() as t:
        out = Path(t) / "new.png"
        lines = [dict(op="load", scene="examples/openpbr_restir_showcase"), dict(op="render", out=str(out), w=64, h=64, spp=1, denoise=False)]
        call = [dict(jsonrpc="2.0", id=0, method="initialize", params=dict(protocolVersion="2025-06-18", capabilities={}, clientInfo=dict(name="t", version="1"))),
                dict(jsonrpc="2.0", id=1, method="tools/call", params=dict(name="live", arguments=dict(requests=lines)))]
        r = subprocess.run([LAUNCHER, "mcp"], input="".join(json.dumps(x) + "\n" for x in call), capture_output=True, text=True, timeout=900, cwd=ROOT)
        got = {x["id"]: x for x in map(json.loads, r.stdout.splitlines())}
        assert not got[1]["result"]["isError"] and out.stat().st_size > 100, str(got[1])[:600]


main(globals())
