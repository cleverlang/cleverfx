#!/usr/bin/env python3
"""A scene is compiled with only the part of the library that it can reach (`build_scene` in the launcher). What comes
out must be what the whole library gives: the same scene, and for a mistake the same message. Needs CLEVER_BIN."""
from common import *
import shutil

SOURCE = """package one
import std.*
import cleverfx.*
import near.*

fun spare(x: F32): F32 = x * 2.0f32

fun Scene.row(&mut this, n: U32, m: Mat) {
  for (i in 0u32 until n) { this.sphere(Sphere(c = v3(i.toF32() - 1.0f32, 1.2f32, 0.3f32), r = 0.25f32, mat = m)) }
}

fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    camera(Cam())
    sky(Sky())
    val grey = plastic(Plastic(col = rgb(0.5f32, 0.4f32, 0.3f32)))
    sphere(Sphere(c = v3(0.0f32, 0.0f32, 1.0f32), r = ball(), mat = grey))
    row(3u32, grey)
  }
}
"""


def put(at, name, deps, source):
    (at / "src").mkdir(parents=True)
    (at / "clever.toml").write_text(f'[package]\nname = "{name}"\n\n[deps]\n' + "".join(f'{k} = {{ path = "{v}" }}\n' for k, v in deps.items()))
    (at / "src/main.clvr").write_text(source)


def slicing(t):
    """An own copy of the library and the launcher in `t`, whose files a test may change; (scene, export)."""
    lib = t / "lib"; (lib / "out").mkdir(parents=True)
    for d in ("src", "cli", "vendor"): shutil.copytree(ROOT / d, lib / d, symlinks=True, ignore=shutil.ignore_patterns("out"))
    for f in ("clever.toml", "cleverfx"): shutil.copy2(ROOT / f, lib / f)
    for f in (ROOT / "out").iterdir(): (lib / "out" / f.name).symlink_to(f) if f.name in ("build", "cleverfx-live", "cleverfx-rt", "cleverfx_core", "cleverfx-import") else None
    shutil.copy2(CLI, lib / "out/cleverfx-cli")
    put(t / "near", "near", {}, "package near\nfun ball(): F32 = 1.25f32\nfun other(): F32 = 1.0f32\n")
    put(t / "one", "one", {"cleverfx": lib, "near": "../near"}, SOURCE)

    def export(cut):
        shutil.rmtree(lib / "out/scenes/live", ignore_errors=True)  # no answer from an earlier export
        r = subprocess.run([lib / "cleverfx", "export", str(t / "one")], capture_output=True, text=True, timeout=900, env={**os.environ, "CFX_CUT": cut})
        return re.sub("/new\\.\\w+", "", (Path(r.stdout.strip()) / "scene.cfx").read_text()) if r.returncode == 0 else "error\n" + r.stderr.replace(str(lib), "LIB")
    return lib, export


def test_the_same_as_with_the_whole_library():
    with scratch() as t:
        t = Path(t).resolve(); lib, export = slicing(t); one = t / "one/src/main.clvr"; near = t / "near/src/main.clvr"; city = lib / "src/lib/arch/city.clvr"
        first = export("1"); assert not first.startswith("error"), first[-500:]
        cut = next((lib / "out/scenes/cut").glob("*/cleverfx")); size = lambda d: sum(len(l.strip()) for f in d.rglob("*.clvr") for l in open(f))
        assert size(cut / "src") * 2 < size(lib / "src"), "the copy holds most of the library"
        wrong = []
        for name, file, old, new, fails in (
                ("colour", one, "0.5f32, 0.4f32", "0.1f32, 0.4f32", False),
                ("new kind of object", one, "    row(3u32, grey)\n", "    triMesh(boxMesh(v3(0.0f32, 0.0f32, 1.0f32), v3(0.2f32, 0.2f32, 0.2f32)), grey)\n", False),
                ("own package", near, "1.25f32", "2.25f32", False),
                ("library", lib / "src/scene/scene.clvr", "x.toFixed(5u32)", "x.toFixed(2u32)", False),
                ("wrong type", one, "r = 0.25f32", "r = 1u32", True),
                ("wrong type in an unused function", one, "x * 2.0f32", "x * true", True),
                ("unknown name", one, "row(3u32", "rows(3u32", True),
                # what a scene does not use of other packages is not checked by the compiler, but it must parse
                ("wrong type in an unused function of a package", near, "F32 = 1.0f32", "F32 = 1u32", False),
                ("wrong type in the library, where the scene does not reach", city, "private data Facade", "fun brokenThing(): F32 = 1u32\nprivate data Facade", False),
                ("syntax in the library, where the scene does not reach", city, "private data Facade", "fun brokenThing(): F32 = 1.0f32 +\nprivate data Facade", True),
                ("wrong type in the library, where the scene reaches", lib / "src/scene/scene.clvr", "x.toFixed(5u32)", "x.toFixed(5.0f32)", True)):
            before = file.read_text(); assert old in before, (name, old)
            file.write_text(before.replace(old, new, 1)); a, b = export("1"), export("0"); file.write_text(before)
            if a != b or a.startswith("error") != fails: wrong.append((name, a[-300:], b[-300:]))
        assert not wrong, wrong


main(globals())
