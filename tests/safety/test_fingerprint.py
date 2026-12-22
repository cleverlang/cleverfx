#!/usr/bin/env python3
"""A scene is compiled again when any source that its build reads has changed: an old picture is worse than a slow one.
Needs CLEVER_BIN. CFX_LAUNCHER_UNDER_TEST names an older launcher in the repo's root, to see a test fail on it."""
from common import *
import shutil


def package(at, name, deps, source):
    (at / "src").mkdir(parents=True)
    (at / "clever.toml").write_text(f'[package]\nname = "{name}"\n\n[deps]\n' + "".join(f'{k} = {{ path = "{v}" }}\n' for k, v in deps.items()))
    (at / "src/main.clvr").write_text(source)


def test_packages_of_packages():
    """A scene uses `near`, which uses `far`: an edit in either one shows in the next export."""
    with scratch() as t:
        t = Path(t).resolve()
        package(t / "far", "far", {}, "package far\nfun size(): F32 = 1.25f32\n")
        package(t / "lib/near", "near", {"far": "../../far"}, "package near\nimport far.*\nfun ball(): F32 = size() + 1.0f32\n")
        package(t / "shots/one", "one", {"cleverfx": ROOT, "near": "../../lib/near"},
                """package one
import std.*
import cleverfx.*
import near.*

@limits(heap = 64 MiB)
fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    camera(Cam())
    sky(Sky())
    val grey = plastic(Plastic())
    sphere(Sphere(c = v3(0.0f32, 0.0f32, 1.0f32), r = ball(), mat = grey))
  }
}
""")

        def export():
            r = subprocess.run([LAUNCHER, "export", str(t / "shots/one")], capture_output=True, text=True, timeout=900)
            assert r.returncode == 0, r.stderr[-800:]
            return Path(r.stdout.strip()) / "scene.cfx"
        first = export(); assert "2.25" in first.read_text(), first.read_text()[-500:]
        assert "./scene.cfx|" in (first.parent / ".cleverfx-export").read_text(), "the export is not marked as ours, and would stay for ever"
        assert export() == first, "nothing changed, and yet it was compiled again"
        for file, old, new, radius in (("far/src/main.clvr", "1.25", "3.25", "4.25"), ("lib/near/src/main.clvr", "+ 1.0", "+ 2.0", "5.25")):
            p = t / file; p.write_text(p.read_text().replace(old, new))
            assert radius in export().read_text(), f"{file} was changed, and the old scene came back"
        shutil.rmtree(first.parent.parent)  # the exports of this scene, whose name no other scene has


main(globals())
