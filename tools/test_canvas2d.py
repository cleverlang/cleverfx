#!/usr/bin/env python3
"""canvas2d: CPU reference tests, then GPU parity.

1. Builds and runs the CleverLang unit tests (examples/cad_canvas2d_showcase/canvas_tests):
   analytic shape areas, MSDF sharpness, springs, image layers. They run `canvasPass`
   compiled to C, and leave the demo canvas as item words plus its CPU-shaded layer.
2. Renders one frame of an empty scene carrying those item words through out/cleverfx-rt, so
   the same kernel runs as Metal, and compares the GPU layer with the CPU layer byte by byte.
3. Checks that the WGSL emitted for Vulkan/WebGPU hosts exists and declares the same bindings.
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
CLEVER = os.environ.get("CLEVER_BIN", "/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever")
SCENE = """package canvas_parity
import std.*
import cleverfx.*
fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    sky(Sky())
    camera(Cam(pos = v3(0.0f32, -4.0f32, 1.0f32), target = v3(0.0f32, 0.0f32, 0.5f32)))
    val grey = clay(Clay(col = rgb(0.5f32, 0.5f32, 0.5f32), rough = 0.8f32))
    sphere(Sphere(c = v3(0.0f32, 0.0f32, 0.5f32), r = 0.5f32, mat = grey))
  }
}
"""


def run(cmd, **kw):
    return subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True, **kw)


def main():
    failed = 0
    out = ROOT / "out"
    out.mkdir(exist_ok=True)
    exe = out / "canvas-unit"
    build = run([CLEVER, "c", "examples/cad_canvas2d_showcase/canvas_tests/src/main.clvr", "--exe", "-o", str(exe)])
    if build.returncode or not exe.exists():
        print(build.stdout + build.stderr)
        return 1
    unit = run([str(exe)], stdin=subprocess.DEVNULL)
    print(unit.stdout, end="")
    failed += unit.returncode != 0

    print("gpu parity")
    words = (out / "canvas_demo_t300.canvas").read_text()
    cpu = (out / "canvas_demo_t300.bgra").read_bytes()
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        tmp = Path(tmp)
        (tmp / "scene.clvr").write_text(SCENE)
        made = run([sys.executable, "tools/scene_input.py", str(tmp / "scene.clvr"), str(tmp)])
        if made.returncode:
            print(made.stdout + made.stderr)
            return 1
        cfx = tmp / "scene.cfx"
        cfx.write_text(cfx.read_text() + words)
        dump = tmp / "gpu.bgra"
        env = dict(os.environ, CFX_CANVAS_DUMP=str(dump))
        render = run([str(out / "cleverfx-rt"), "--scene", str(cfx), "--asset-dir", str(tmp), "--out", str(tmp / "f.mp4"),
                      "--frames", "1", "--spp", "1", "--w", "1920", "--h", "1080"], env=env)
        shaded = "canvas2d: 1 frames shaded on the GPU" in render.stderr
        gpu = dump.read_bytes() if dump.exists() else b""
        if not shaded or not gpu:
            print((render.stdout + render.stderr)[-1500:])
    ok = shaded and len(gpu) == len(cpu) == 1920 * 1080 * 4
    print(f"  {'ok  ' if ok else 'FAIL'} the Metal kernel shaded the frame ({len(gpu)} layer bytes)")
    failed += not ok
    if ok:
        differing = worst = 0
        for a, b in zip(gpu, cpu):
            if a != b:
                differing += 1
                worst = max(worst, abs(a - b))
        covered = sum(1 for i in range(3, len(cpu), 4) if cpu[i])
        print(f"       {covered} covered pixels; {differing} of {len(cpu)} channel bytes differ, largest difference {worst}/255")
        same = worst <= 1 and differing < len(cpu) // 200
        print(f"  {'ok  ' if same else 'FAIL'} GPU layer matches the CPU reference to within one 8-bit step")
        failed += not same

    print("wgsl")
    wgsl = out / "build" / "canvas2d.wgsl"
    text = wgsl.read_text() if wgsl.exists() else ""
    has = all(s in text for s in ("@compute", "var<storage, read_write> k0_b0: array<u32>", "var<storage, read> k0_b1: array<u32>"))
    print(f"  {'ok  ' if has else 'FAIL'} out/build/canvas2d.wgsl emitted with a compute entry and the layer/list bindings ({len(text)} bytes)")
    failed += not has
    print("canvas2d tests " + ("FAILED" if failed else "passed"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
