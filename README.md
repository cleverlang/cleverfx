# CleverFX

CleverFX is a code-first 3D creation suite, procedural world engine, and hardware-accelerated GPU path tracer written in safe [CleverLang](https://github.com/cleverlang/cleverlang). A CleverLang program can construct procedural meshes, simulate cloth/smoke/water/fracture on the GPU, import `.blend`/glTF/USD assets natively, light and animate a set, and render graded stills or films directly from the command line.

## Quickstart

Requires **CleverLang 0.4.1+** (`clever` on `PATH` or via `CLEVER_BIN`), Apple Silicon macOS with Xcode's Metal toolchain (or Vulkan 1.3 via `hal/`), and optionally Open Image Denoise (`OIDN_LIB`) + FFmpeg for denoised video delivery.

```bash
# 1. Install CleverLang 0.4.1+
curl -fsSL https://cleverlang.org/install.sh | sh

# 2. Check environment and build CleverFX
./cleverfx check
./cleverfx build

# 3. Render a 15-line DSL showcase on the pure-CleverLang GPU live renderer
./cleverfx render examples/dsl_showcase/studio_monolith --engine live --frames 1 --w 1280 --h 720 --spp 32 --out out/studio_monolith.png

# 4. Preview an animated studio scene
./cleverfx lint examples/cleverfx_studio
./cleverfx preview examples/cleverfx_studio --frames 1 --strict --out out/studio-preview.mp4
```

### Writing a Scene (`cleverfx_dsl`)

With CleverLang 0.4.1's unsuffixed numeric literal inference and `cleverfx_dsl`, a complete hero shot takes 15 lines with zero numeric suffixes:

```clvr
package studio_monolith
import std.*
import cleverfx.*
import cleverfx_dsl.*

fun main(io: Io): U8 = scene(io.out) {
  bounces(Bounces(diffuse = 4, glossy = 6, trans = 10, total = 12, clamp = 12))
  sky(Sky(zenith = hex(0x090C14), nadir = hex(0x040508)))
  orbitCam(v3(0.05, 0, 1.26), dist = 7.6, azDeg = -28, elDeg = 16, lens = 42, fstop = 2.8)
  studioRig(v3(0.15, 0, 1.25), keyKelvin = 3800, rimKelvin = 8600, scale = 1.15)
  val obsidian = matteObsidian()
  val gold = brushedGold()
  val titanium = brushedTitanium()
  val crystal = crystalGlass()
  val lamp = glow(kelvin(2600), 14)
  ground(obsidian)
  block(v3z(0.14), v3(3.1, 2.4, 0.28), obsidian)
  block(v3(-0.36, 0.16, 1.38), v3(0.96, 0.42, 2.2), gold)
  ball(v3(0.76, -0.34, 0.8), 0.52, crystal)
  torus(Torus(c = v3(-0.36, 0.72, 1.48), axis = 121, major = 1.08, minor = 0.038, mat = titanium))
  ball(v3(-1.12, 0.58, 0.46), 0.18, lamp)
}
```

See [examples/dsl_showcase/](examples/dsl_showcase/) for more suffix-free showcases (`studio_monolith`, `glass_prism`, `arch_courtyard`).

## Architecture

CleverFX runs its entire scene DSL, shader compilation, wavefront path tracer, live host, native `.blend`/glTF/USD importer, GPU physics, procedural modeling, and CLI in **safe CleverLang** on top of a thin Metal 4 / Vulkan 1.3 hardware abstraction layer (`hal/`):

| Layer | Responsibility |
| --- | --- |
| `src/dsl/` | Suffix-free scene DSL (`cleverfx_dsl`): cameras, lighting rigs, materials, staging, curves, animation |
| `src/lib/` | Named procedural libraries: `nature` (10 tree species, terrains, coastlines, flowers), `materials` (60+ OpenPBR shaders), `studio` (12 lighting rigs), `motion`, `arch`, `props`, and `sci` (34 architectural/prop/science generators) |
| `src/physics/` & `src/modeling/` | GPU kernels (Metal + SPIR-V) for XPBD cloth/hair/rigid/tets, sparse smoke/fire, FFT ocean, Voronoi fracture, 14-node `GeoNode` graphs, and SDF/CSG modeling |
| `src/importer/` | Native pure-CleverLang `.blend` (SDNA + raw/gzip/zstd), glTF 2.0, and USD importer — no Blender binary required |
| `engine/src/gpu/` | Pure-CleverLang wavefront path tracer compiled to Metal 4 and Vulkan SPIR-V 1.5: hardware RT queries, ReSTIR DI, compiled shader graphs, AOVs, and stream compaction |
| `live/` | Safe CleverLang warm live renderer (`out/cleverfx-live`) over `hal/` |
| `cli/` | Native CleverLang CLI and stdio MCP server (`out/cleverfx-cli`) |
| `hal/` | Thin Metal 4 / Vulkan 1.3 / AVFoundation hardware layer (`libcfx_hal_metal.a`, `libcfx_hal_vulkan.a`) |
| `plugins/` | Sandboxed CleverLang Plugin SDK (`GeometryPlugin`, `SimPlugin`, `ShaderPlugin`, `PassPlugin`, `OraclePlugin`) |

## Flagship Scenes & Showcases

| Scene | What to look for | Path |
| --- | --- | --- |
| **DSL Showcases** | 15-line suffix-free hero shots: studio monolith, dispersive glass prism, architectural courtyard | [examples/dsl_showcase/](examples/dsl_showcase/) |
| **Library Showcases** | Nature biomes, 60+ studio materials, architectural/horology/orbital-lab worlds | [examples/lib_nature_showcase/](examples/lib_nature_showcase/), [examples/lib_materials_showcase/](examples/lib_materials_showcase/), [examples/lib_worlds_showcase/](examples/lib_worlds_showcase/) |
| **Waterpark POV v2** | Banked swept flume under moving clouds, acrylic tunnel, rippling ocean, splashdown crowns (120 frames) | [examples/waterpark_pov_v2/src/main.clvr](examples/waterpark_pov_v2/src/main.clvr) |
| **CleverFX Studio** | Beveled brass type on wet stone, glass ribbon, jade subdivision geometry, lathed vessels (72 frames) | [examples/cleverfx_studio/src/main.clvr](examples/cleverfx_studio/src/main.clvr) |
| **Confession Room** | Rigged glTF 2.0 character with GPU skinning, ARKit lipsync to speech audio, two camera cuts (408 frames) | [examples/confession_room_tv/src/main.clvr](examples/confession_room_tv/src/main.clvr) |

```bash
./cleverfx render examples/waterpark_pov_v2 --wavefront --w 1920 --h 1080 --frames 120 --fps 24 \
  --spp 48 --adaptive 0 --denoiser oidn --oidn-q high --grade film --temporal 0.34 --strict \
  --out out/waterpark_pov_v2.mp4
./cleverfx render examples/cleverfx_studio --wavefront --w 1920 --h 1080 --frames 72 --fps 24 \
  --spp 48 --adaptive 0 --denoiser oidn --oidn-q high --grade film --temporal 0.34 --strict \
  --out out/cleverfx_studio.mp4
examples/confession_room_tv/demo.sh
```

## Capabilities

- **Modeling & GeoNodes** · Indexed OBJ, glTF/GLB, USD, and native `.blend` import; procedural `sweep`, `loft`, `lathe`, `extrude`, `heightfield`, `metaballMesh`, `text3d`, `loopSubdiv`, Catmull-Clark cages, 14-node `GeoNode` graphs, SDF/CSG, and spatial `placeOn` / `alignTo` layout.
- **GPU Physics & Simulation** · XPBD cloth, hair, rigid bodies, and tetrahedral soft bodies; sparse smoke/fire; FFT ocean waves; Voronoi fracture; and GPU-baked NeDO cloth (`plugins/cfx-nedo`).
- **Characters & Foliage** · GPU linear-blend skinning + morph targets with in-place BLAS refit, audio-driven ARKit lipsync, Principled Hair fibre shading, and thin-sheet chlorophyll/cuticle/transmission `foliage(Foliage(...))` ([BENCH_FOLIAGE_OPTICS.md](BENCH_FOLIAGE_OPTICS.md)).
- **Optics, Materials & Grading** · OpenPBR materials, dispersive glass (`abbe`), thin-film interference, physical `sunSky` with clouds, HDRI, analytic haze, ReSTIR DI, CIE XYZ spectral denoising, OIDN / MetalFX, and AgX / film grading.
- **Warm Sessions, `ask` & MCP** · `./cleverfx session` keeps GPU pipelines, HDRIs, and BLASes warm across edits; `./cleverfx ask` answers geometric queries (`bounds`, `screen`, `ray`, `contact`, `auto_frame`) directly from IR without rendering; `./cleverfx mcp` exposes the full workflow over stdio MCP.

See [SPEC.md](SPEC.md) for API signatures and [SKILL.md](SKILL.md) for the agent workflow.

## Warm Session, `ask` and MCP

```bash
# Persistent warm renderer session
echo '{"id":1,"op":"render","scene":"examples/kinetic_vault","profile":"fast","out":"out/a.png"}' | ./cleverfx session

# Zero-render geometric queries
./cleverfx ask examples/cleverfx_studio "bounds mesh#0" "screen mesh#0" "contact mesh#0 box#0" "auto_frame mesh#0 0.6"
```

Add CleverFX to an MCP client's stdio config:

```json
{
  "mcpServers": {
    "cleverfx": {
      "command": "/absolute/path/to/cleverfx/cleverfx",
      "args": ["mcp"]
    }
  }
}
```

## Plugins

A plugin is a sandboxed CleverLang package (`caps = []`) implementing `GeometryPlugin`, `SimPlugin`, `ShaderPlugin`, `PassPlugin`, or `OraclePlugin`:

```bash
./cleverfx plugin init my-solver --kind sim            # scaffold a plugin and example scene
./cleverfx plugin list plugins/cfx-example-wave/example # manifest, asset pins, sandbox
./cleverfx spec plugins/cfx-example-wave/example        # agent spec with plugin appended
./cleverfx ask plugins/cfx-example-wave/example "plugin wave.energy"
```

See `plugins/cfx-example-wave` and [src/plugin/DONE.md](src/plugin/DONE.md) for the Plugin SDK guide.

## Benchmarks

See [MORNING_REPORT.md](MORNING_REPORT.md) for 1080p Apple M5 Max release measurements, [engine/src/gpu/PERF_DONE.md](engine/src/gpu/PERF_DONE.md) for wavefront GPU optimization receipts, and [benchmarks/V02_BENCHMARK.md](benchmarks/V02_BENCHMARK.md) for Door 7 Cycles comparisons.

On a shared 524,288-triangle OBJ at 1080p and 32 spp on Apple M5 Max:
- **CleverFX megakernel:** `112.5 ms`
- **CleverFX wavefront:** `127.8 ms`
- **Jolteon Metal:** `146.2 ms`
- **Blender Cycles Metal:** `1,142.8 ms`

A separate 96-segment procedural vase generated and exported to OBJ in `5.56 ms` in compiled CleverLang vs `7.15 ms` through Forma's strict OBJ export CLI ([benchmarks/mesh_compare.py](benchmarks/mesh_compare.py)).

## Verification

```bash
python3 tools/test_live.py         # Pure-CleverLang live renderer suite
out/cleverfx-import --test         # Native .blend / glTF / USD importer self-tests
python3 tools/test_plugin_sdk.py   # Plugin SDK tests (no GPU needed)
python3 tools/test_session.py      # Warm session, ask, and profile tests
python3 tools/test_mcp.py          # Stdio MCP workflow tests
```

## License

CleverFX is licensed under the [Apache License v2.0 with LLVM Exceptions](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for bundled third-party notices.
