# CleverFX

A GPU path tracer and a declarative 3D scene DSL, written in [CleverLang](../cleverlang). Scenes are
CleverLang programs. The engine runs a CleverLang megakernel or a compact Metal wavefront pipeline
on Apple Silicon hardware ray tracing. Output is denoised with OIDN or MetalFX and encoded to HEVC/H.264 with VideoToolbox.

```
./cleverfx build                                   # out/cleverfx_core, Metal libraries, out/cleverfx-rt
./cleverfx check                                   # type-check DSL, engine and examples
./cleverfx preview examples/kinetic_vault          # 1280x720, 16 spp, fast OIDN, film grade
./cleverfx render  examples/kinetic_vault --spp 64 --out out/kinetic_vault.mp4
./cleverfx render  benchmarks/door7_shot.cfx --spp 128 --frames 1 --grade film --out out/door7.mp4
```

`render` accepts a scene package directory, a `.clvr` file, or a raw `.cfx` scene. It forwards renderer
options to `out/cleverfx-rt`: `--out`, `--spp`, `--fps`, `--frames`, `--w`/`--h`, `--grade none|film`,
`--denoiser oidn|metalfx|none`, `--oidn-q`, `--dump-frame N FILE` (`.ppm`, or `.png`/`.jpg` converted
with `sips`), `--wavefront`, `--swrt`, and the rest. Run `out/cleverfx-rt --help` for the full list.

`--wavefront` enables the compact hardware RT backend. It uses the same scene, glass splitting,
adaptive sampler, and finishing passes. See [BENCH_WAVEFRONT.md](BENCH_WAVEFRONT.md) for measurements.

Run `./cleverfx spec` for the compact DSL reference, or load [SKILL.md](SKILL.md) in an agent.
`./cleverfx inspect <scene> --json` reports the scene budget, assembly contacts, and camera clearance
across the entire animation. `./cleverfx lint <scene> --strict` exits nonzero on warnings. For
finished pixels, add `--strict` to `preview` or `render` to check the encoded frames with FFmpeg
and emit a JSON verdict. Register `./cleverfx mcp` as a local stdio server for all four agent tools.

The compiler defaults to `/Users/betterclever/projects/clever/worktrees/gpu-reg-lean/.lake/build/bin/clever`.
Set `CLEVER_BIN` to override it.

## Layout

| path | what |
|------|------|
| `src/` | `cleverfx` package: the scene DSL (`math`, `types`, `scene`, `presets`) |
| `engine/` | `cleverfx_rt` package: scene IR parser, SAH BVH, STBN blue-noise sampler, path-tracing kernels |
| `runtime/` | Objective-C/Metal host: `cleverfx_rt.m`, HW-RT acceleration (`hwrt_accel.h`, `hwrt_xform.py`), frame streaming (`stream.h`), fx bridge kernels |
| `tools/build.sh` | full build (called by `./cleverfx build`) |
| `examples/` | scene packages, including `kinetic_vault` (the flagship) |
| `benchmarks/` | fixed scenes (`door7_shot.cfx`) and `BASELINE.md` timings |

## How a scene renders

1. The scene package (`examples/<name>`, which depends on `cleverfx = { path = "../.." }`) is compiled
   with `clever c --exe` and run. It writes the static scene IR to stdout. If it animates, it then writes
   `===CLEVERFX_STREAM===` and one NDJSON record per frame with camera and object poses.
2. `./cleverfx` splits that output into `scene.cfx` and `stream.jsonl` in a per-render working
   directory under `out/scenes/`.
3. `out/cleverfx-rt` calls `out/cleverfx_core --dump-gpu-scene` to parse the `.cfx`, build the SAH BVH,
   and pack the blue-noise tables. It then builds per-primitive Metal acceleration structures, renders
   with the selected hardware RT backend, runs the adaptive sampler, denoises, grades, and encodes.

## Writing a scene

```clvr
package my_scene
import std.*
import cleverfx.*

fun main(io: Io): U8 {
  val (sout, _, _, _, _, _, _, _) = io
  var out = sout
  runScene(out) {
    val center = v3(0.0f32, 0.0f32, 1.2f32)
    it.camera(Cam(pos = v3(0.0f32, -6.0f32, 2.0f32), target = center, lens = 55.0f32))
    it.threePointRig(center)
    it.darkStudioFloor()
    val gold = it.metal(Metal(col = rgb(0.9f32, 0.7f32, 0.35f32), rough = 0.2f32))
    val ball = it.sphere(Sphere(c = center, r = 0.6f32, mat = gold))
    it.animate(48u32, 24u32) { sc, f, t ->
      sc.set(ball, Pose(pos = v3(0.0f32, 0.0f32, 1.2f32 + 0.2f32 * (t * TAU).sin())))
    }
  }
}
```

See `examples/kinetic_vault/src/main.clvr` for the full set of materials, presets and animation.
