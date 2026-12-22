# CleverFX

CleverFX is a code-first path tracer for Apple Silicon. A CleverLang scene can build indexed geometry, animate a camera and objects, light the set, and render a graded film from the command line.

## Quickstart

Requires macOS with Apple Silicon hardware ray tracing, Xcode's Metal toolchain, Python 3, a compatible CleverLang compiler, and Open Image Denoise for `oidn` output. Install FFmpeg to use the strict video oracle.

```bash
export CLEVER_BIN=/path/to/clever
export OIDN_LIB=/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib
./cleverfx check
./cleverfx build
./cleverfx spec
./cleverfx lint examples/cleverfx_studio
./cleverfx preview examples/cleverfx_studio --frames 1 --strict --out out/studio-preview.mp4
```

A scene is a CleverLang program. Block bodies are receiver lambdas, so builder calls need no qualifier:

```clvr
runScene(out) {
  sunSky(SunSky(clouds = 0.35f32))
  darkStudioFloor()
  camera(Cam(pos = v3(0.0f32, -6.0f32, 2.0f32), target = v3(0.0f32, 0.0f32, 1.0f32)))
  val gold = metal(Metal(col = rgb(0.95f32, 0.78f32, 0.35f32), rough = 0.16f32))
  at(v3(0.0f32, 0.0f32, 1.0f32)) {
    triMesh(text3d("CLEVERFX", size = 0.6f32), gold)
  }
}
```

`render` accepts a scene package, a `.clvr` program, or `.cfx` IR. Use `--spp`, `--fps`, `--frames`, `--w` and `--h` for delivery settings. Repeat `--dump-frame N FILE.png` to capture pre-encode stills. `--adaptive 0` traces the full requested sample count. `--wavefront` selects the compact hardware ray-tracing backend. `out/cleverfx-rt --help` lists runtime options.

## Flagship scenes

| Scene | What to look for | Delivery |
| --- | --- | --- |
| [Waterpark POV v2](examples/waterpark_pov_v2/src/main.clvr) | A banked, swept flume under moving clouds, an acrylic tunnel, a rippling ocean, and connected water crowns at splashdown | 120 frames · 5 seconds |
| [CleverFX Studio](examples/cleverfx_studio/src/main.clvr) | Beveled brass type on wet stone, a glass ribbon, jade subdivision geometry, and lathed vessels under HDRI and softboxes | 72 frames · 3 seconds |
| [Confession Room](examples/confession_room_tv/src/main.clvr) | A rigged character in a velvet wingback, talking, blinking and gesturing to a synthesized speech track (muxed in), under a warm key with magenta and cyan neon rims, with two camera cuts | 408 frames · 17 seconds |

```bash
./cleverfx render examples/waterpark_pov_v2 --wavefront --w 1920 --h 1080 --frames 120 --fps 24 \
  --spp 48 --adaptive 0 --denoiser oidn --oidn-q high --grade film --temporal 0.34 --strict \
  --out out/waterpark_pov_v2.mp4
./cleverfx render examples/cleverfx_studio --wavefront --w 1920 --h 1080 --frames 72 --fps 24 \
  --spp 48 --adaptive 0 --denoiser oidn --oidn-q high --grade film --temporal 0.34 --strict \
  --out out/cleverfx_studio.mp4
examples/confession_room_tv/demo.sh   # assets (rigged .glb, speech .wav), then 1080p video with audio + stills
```

## Thin-sheet foliage

`foliage(Foliage(...))` shades leaves as a two-sided thin sheet, with three components:

- chlorophyll diffuse reflectance;
- a waxy GGX cuticle;
- energy-limited diffuse transmission.

Backlit leaves glow yellow-green, sun glints catch on the cuticle, and per-leaf variation keeps neighbouring leaves from looking cloned. `Mesh(part = "*-leaf")` applies it to the leaf triangles of a GLB tree while its bark keeps another material. See [examples/botanical_hero](examples/botanical_hero/src/main.clvr) and [BENCH_FOLIAGE_OPTICS.md](BENCH_FOLIAGE_OPTICS.md). Run `python3 tools/test_foliage.py` for the furnace and mesh-part tests.

## Scene architecture

| Layer | Responsibility |
| --- | --- |
| `src/` | CleverLang scene DSL, materials, spatial constraints, procedural mesh operators, animation, and scene presets |
| `engine/` | Scene IR parser, packed scene export, software SAH BVH, blue-noise sampling, and CleverLang tracing kernels |
| `runtime/` | Objective-C Metal host, indexed mesh BLAS and animated TLAS, shading and optics, megakernel and wavefront dispatch, OIDN and MetalFX, film grade, VideoToolbox HEVC/H.264 |
| `tools/` | Compiler and Metal build, scene evaluation and lint, render oracle, and stdio MCP |

`runScene(out)` emits a static scene plus an optional NDJSON animation stream. Render evaluates the program, resolves assets, packs the scene and builds acceleration structures. Hardware rays use the mesh hit's triangle ID and barycentrics to interpolate normals and UVs. The default hardware megakernel selects a specialized plain-glass shader when the scene uses neither mesh geometry nor water waves. Ray tracing and the denoise/grade pipeline can overlap while the encoder preserves frame order.

- **Modeling** · Indexed OBJ and GLB assets, PNG base-color, normal and roughness maps, and `TriMesh` procedural geometry. `sweep`, `loft`, `lathe`, `extrude`, `heightfield`, `metaballMesh`, `text3d` and `loopSubdiv` generate meshes. `placeOn` and `alignTo` use bounds for relative placement.
- **Polygon modelling, hair and fur** · Cages with extrude, inset, crease, mirror, array, solidify, displace and Catmull-Clark subdivision, checked against Blender's modifiers; box, round or custom texture coordinates; strands grown on any surface, groomed by rule, and shaded with the fibre model of Blender's Principled Hair.
- **Characters** · Rigged glTF 2.0 characters (skins, morph targets, clips) skinned on the GPU each frame with an in-place BLAS refit; `character(..., audio, lipsync = true)` lipsyncs ARKit blendshapes and head nods to a speech track and muxes it into the video. `tools/gen_rigged_character.py` builds a test humanoid; `tools/test_skinning.py` checks deformation against Blender's importer. [Bench](BENCH_SKINNING.md)
- **Lighting and materials** · Physical `sunSky` with clouds, Radiance `hdri`, analytic `haze`, softboxes, procedural tile, concrete, wood, checker and stripe patterns, and animated dielectric `water`.
- **Camera and delivery** · Thin-lens depth of field, banked camera `roll`, `shutter` motion blur, OIDN or MetalFX, and the film grade. `inspect` and `lint` report scene and animation geometry. `--strict` runs the pixel oracle after rendering.

See [SPEC.md](SPEC.md) for signatures and [SKILL.md](SKILL.md) for the agent workflow.

## Profiles, warm session and ask (v2)

`render --profile fast|final|path` picks a preset:

- `fast` is 1 spp with bounces capped to 1 diffuse, 1 glossy and 4 transmission, plus fast OIDN.
- `final` is 4 spp (try 8) of the full path tracer with high-quality OIDN.
- `path` is the unchanged path tracer.

Two stages of the hybrid design are implemented but opt-in, because they lowered PSNR against 128-spp references (see [BENCH_SESSION_FINAL.md](BENCH_SESSION_FINAL.md)):

- `--bounce-cap D,G` caps secondary bounces.
- `--atrous N` runs the symmetric, exactly energy-conserving firefly-excess exchange. It is gated by object ID, roughness, `dot(n, n_tap)^32`, plane distance and albedo.

`./cleverfx session` starts a persistent daemon that reads JSON lines on stdin. It keeps the Metal device, pipelines, OIDN filters, HDRI textures and BLASes warm. Every render reports a tier:

| Tier | Trigger |
| --- | --- |
| `reused` | Unchanged scene, or only the camera changed |
| `updated` | Words such as materials or lights changed |
| `rebuilt_tlas` | Objects moved, so only the TLAS is rebuilt |
| `reloaded` | New shapes |

Render requests can also carry a request-local `view`, `continue_from` (progressive samples) and `supersedes` (cancels a queued or running render). A separate `pick` op returns the 16-bit object ID under a pixel.

Spectral scenes (glass with `abbe` or a thin film) denoise in CIE XYZ by default; set `"oidn_space": "rgb"` or `"xyz"` to force a space, and the reply reports the one used. The scene's `overlay { }` layer is composited after tonemapping: `"t"` (seconds) and `"duration"` set the time the layer is drawn at and the length that auto-progress bars use, and `"overlay": false` skips it. Scenes with `take(...)` are refused; render them with `./cleverfx render`.

```bash
echo '{"id":1,"op":"render","scene":"examples/kinetic_vault","profile":"fast","out":"out/a.png"}' | ./cleverfx session
```

`./cleverfx ask SCENE QUERY...` answers geometric questions from the scene IR without rendering:

```bash
./cleverfx ask examples/cleverfx_studio "bounds mesh#0" "screen mesh#0" "contact mesh#0 box#0" "auto_frame mesh#0 0.6"
```

The queries are:

- `bounds` returns world AABBs.
- `screen` returns the bbox in pixels, coverage %, fill, `inside_fraction` and cropping.
- `ray` returns the first hit.
- `contact` returns a signed gap, with touching, floating or penetrating.
- `auto_frame` returns a view that fills a target fraction.

## MCP

Add the following to a client's stdio MCP configuration, with the absolute path to this checkout. The tools are `spec`, `inspect`, `preview`, and `render`. In v2 three more run against the warm session: `render_view`, `pick`, and `ask`.

```json
{
  "mcpServers": {
    "cleverfx": {
      "command": "/absolute/path/to/cleverfx/cleverfx",
      "args": ["mcp"],
      "env": {
        "CLEVER_BIN": "/path/to/clever",
        "OIDN_LIB": "/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib"
      }
    }
  }
}
```

Run `python3 tools/test_mcp.py` to check the stdio workflow after building. Run `python3 tools/test_session.py` for the session, ask and profile tests, and `python3 tools/test_live.py` for the live renderer: glTF transparency and emission, smoke, dust, caustics, cloth, 2D layers and simulation takes.

## Plugins

A plugin is a CleverLang package that implements one of five traits (`GeometryPlugin`, `SimPlugin`, `ShaderPlugin`, `PassPlugin`, `OraclePlugin`) and declares itself in a `[cleverfx.plugin]` block of its `clever.toml`. A scene lists it under `[deps]` with `caps = []` and hands its value to a hook such as `simulate(sim, frames, fps) { s, f, t -> .. }`.

```sh
./cleverfx plugin init my-solver --kind sim            # scaffold a plugin and an example scene
./cleverfx plugin list plugins/cfx-example-wave/example # manifest, asset pins, sandbox
./cleverfx spec plugins/cfx-example-wave/example        # the agent reference with the plugin appended
./cleverfx ask plugins/cfx-example-wave/example "plugin wave.energy"
```

`plugins/cfx-example-wave` is the reference plugin. [Plugin SDK](src/plugin/DONE.md) has the five-minute guide, the trait signatures and what each kind does today. Run `python3 tools/test_plugin_sdk.py` for its tests (no GPU needed).

## Benchmarks

See [MORNING_REPORT.md](MORNING_REPORT.md) for the 1080p M5 Max release measurements, and [the v0.2 comparison](benchmarks/V02_BENCHMARK.md) for the original Door 7 Cycles figures and timing context.

On a shared 524,288-triangle OBJ at 1080p and 32 spp on the M5 Max, native timings were **112.5 ms** for CleverFX megakernel, **127.8 ms** for CleverFX wavefront, **1,142.8 ms** for Blender Cycles Metal, and **146.2 ms** for Jolteon Metal. The report gives process wall times and the timing boundaries for each engine. A separate 96-segment vase took 5.56 ms to generate and export to OBJ with compiled CleverLang and 7.15 ms through Forma's strict OBJ export CLI. [Shared benchmark generator](benchmarks/mesh_compare.py)

| Project-reported workload | Project time | Blender time |
| --- | ---: | ---: |
| Forma eight-model cold evaluation and GLB export | 15.3 ms | 1,306.8 ms |
| Jolteon Metal Studio path trace, Apple M1, 512² at 32 spp | 725 ms | 5,116 ms |

Forma measures geometry evaluation and export. Jolteon measures a smaller studio scene on an Apple M1. CleverFX measures path-traced 1080p film delivery on an M5 Max. Each row describes its own workload. [Forma benchmarks](https://github.com/wrong-nebula/forma#forma), [Jolteon benchmarks](https://github.com/wrong-nebula/jolteon#benchmarks).
