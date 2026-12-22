# CleverFX live renderer in CleverLang

The host lives in the `cleverfx_live` package on `feat/astra-live-host`, based on `6591862`. The verified arm64 macOS executable is `out/cleverfx-live-clvr` (1,559,936 bytes). The binary, HAL objects, reflected kernels and font atlas are ignored build artifacts. The source changes leave the launcher, build scripts, original renderer, drivers and kernels untouched.

## Running the host

From the checkout root, the local executable finds the staged artifacts in `live/out`. It prefers `CFXR_SHADERS` when set and otherwise looks first in `out/build/live`. Use the directory containing both reflection files, the two kernel libraries and the matching atlas.

```text
out/cleverfx-live-clvr --serve
out/cleverfx-live-clvr SCENE.cfx OUT.png --w 640 --h 360 --spp 1 --no-denoise --linear OUT.pfm
```

The server accepts one JSON object per line. It echoes the optional request ID and replies with `ok`, elapsed `ms`, and either results or an error. `quit` closes the server without a reply. The same load and render handlers serve the single-shot command, which sends diagnostics to stderr.

```jsonl
{"op":"load","scene":"SCENE.cfx"}
{"op":"objects"}
{"op":"set","edits":[{"obj":0,"pos":[0.1,0,0]}]}
{"op":"render","id":1,"w":640,"h":360,"spp":1,"denoise":false,"out":"OUT.png"}
{"op":"stats"}
{"op":"reset"}
{"op":"quit"}
```

`vary` produces a contact sheet. `animate` reads a JSONL stream or a frame range and writes a movie, a numbered sequence or selected stills. `dump` writes scene metadata and packed geometry. Use `--asset-dir` or `load.asset_dir` for a separate asset root. The CLI path helpers apply `CLEVER_ROOT` and `CFX_CWD`. Without an explicit filesystem root the working directory bounds file access. Scene assets are confined by default, with explicit shared and work roots from `CFX_SANDBOX_SHARED` and `CFX_SANDBOX_WORK`. The filesystem capability rejects symlinks. The video writer receives an absolute output path through the HAL.

## Build and integration

I used Clever 0.4.0 at `/Users/betterclever/projects/clever/worktrees/clvr-gpu-rt-04/.lake/build/bin/clever`. This worktree did not have the HAL build products. I staged the existing `hal_common.o`, `hal_metal.o`, `movie.o`, `wavefront.metallib`, `present.metallib` and corresponding `.msl.json` files from `../cfx-rt-host/out/build/live` into `live/out`. The HAL and GPU source revisions matched the base. I regenerated the atlas with the existing CleverLang baker because the older staged atlas had different glyph coordinates.

```text
"$CLEVER_BIN" c tools/canvas2d_bake/src/main.clvr --exe -o live/out/canvas2d_bake
live/out/canvas2d_bake > live/out/canvas2d_atlas.bin
TMPDIR="$PWD/live/out" "$CLEVER_BIN" c live/src/main.clvr --caps=host --exe -o out/cleverfx-live-clvr --link live/out/hal_common.o --link live/out/hal_metal.o --link live/out/movie.o --link /opt/homebrew/lib/libjson-c.a --link -Wl,-framework,Metal,-framework,MetalFX,-framework,AVFoundation,-framework,CoreMedia,-framework,CoreVideo,-framework,Foundation,-framework,CoreGraphics,-framework,Accelerate
```

The compiler handles its own temporary native backend output. All authored host and loader code is safe CleverLang. The host capability mode resolves the existing HAL ABI. The link includes the three HAL and movie objects plus the JSON library and Apple frameworks. It omits the legacy renderer object. The GPU kernels remain separate runtime data.

For `tools/build.sh`, keep the existing kernel, atlas and three object build steps. Replace the legacy renderer compile and link steps with the following invocation from the repository root, using the build's existing variables. The normal launcher expects the installed name `out/cleverfx-live`. This integration command is for the build owner. I tested the preceding staged command and left the build script unchanged.

```text
"$CLEVER" c live/src/main.clvr --caps=host --exe -o out/cleverfx-live --link "$B/live/hal_common.o" --link "$B/live/hal_metal.o" --link "$B/live/movie.o" --link "$JSONC" --link -Wl,-framework,Metal,-framework,MetalFX,-framework,AVFoundation,-framework,CoreMedia,-framework,CoreVideo,-framework,Foundation,-framework,CoreGraphics,-framework,Accelerate
```

## Architecture

- `main.clvr` owns the request loop, session and lifetime of the device. `scene`, `edits` and `diagnostics` reuse the engine's `parsePen`, CLI JSON and path helpers. The host supplements the IR with live material, light, motion and overlay attributes.
- `gpu`, `render` and `history` manage reflected pipelines, a 24-entry specialization cache, growable resource slots, per-wave uniforms, indirect dispatch, photon passes, OIDN guides, motion history, shutter sampling and display grading. `CFXR_PATHS` sets the path budget and `CFXR_CAUSTIC=0` disables the photon pass.
- `geometry`, `assets`, `motion` and `instances` pack the GPU records explicitly in little-endian words. They share the existing OBJ, GLB, skin, take and CGEO loaders. Deform frames interpolate positions, weld normals and rebuild tangents. Animated vertex buffers and indices stay alive for BLAS refits. Selected GLB primitives keep their source vertex offsets.
- `refresh` skips clean tables. Eligible rigid edits patch 208-byte transform ranges. An unchanged instance list reuses the TLAS on ordinary shading edits. Changed instances and deforming geometry use `cfx_hal_tlas_build`. The public HAL exposes in-place refit only for BLAS. No new driver entry point was added.
- `lighting` and `tree` build a 12-bin surface-area orientation hierarchy over analytic and triangle lights. A reverse pass refits it and a cost increase above 20% triggers repartitioning. `volume` interpolates CFXVOL frames and builds packed densities and brick majorants, including procedural dust from inline puffs or impact tables.
- `textures` caches mip chains by content and interpretation. PNG and Radiance HDR use repository loaders. `jpeg.clvr` adds 8-bit sequential and progressive Huffman JPEG for grey and three-component images. `overlay` uses CleverFX Canvas2D and the baked font faces. `film` and `output` handle movie frames, stills, PNG, PPM and linear PFM. Repeated PNG renders reuse readback, filter, compression and output storage and discard alpha during filtering.
- The four new capability bindings are in `src/hal/gpu_hal.clvr`. `bufferCreateGpu`, `pipelineSpecialize`, `dispatchIndirect` and `copyBuffer` map to the four existing symbols. Clever reserves `copy` for record copying. The encoder therefore exposes `cfx_hal_copy` as `copyBuffer`. Specialization uses a fixed one-word array and a U32 count bounded to one, matching the live kernels and the pointer/count ABI.

## Verification on Apple M5 Max, Metal 4

The live regression driver calls the checkout launcher. For the test only, `out/cleverfx-live` pointed at `cleverfx-live-clvr`. A second temporary link, `out/cleverfx-cli`, pointed at the existing sibling CLI to satisfy the launcher's executable check. The launcher executes the live host directly. Both temporary links were removed after testing. No launcher, test file or wrapper script was written.

```text
"$CLEVER_BIN" check src/hal/gpu_hal.clvr
"$CLEVER_BIN" check live/src/main.clvr
CFXR_SHADERS="$PWD/live/out" python3 tools/test_live.py
TMPDIR="$PWD/live/out" PYTHONDONTWRITEBYTECODE=1 CFXR_SHADERS="$PWD/live/out" python3 tools/test_skinning.py --live
```

- The HAL, main entry, each host source and each modified loader passed individual checks. The executable exports all four added HAL symbols, OIDN and the video functions.
- All 72 assertions in `tools/test_live.py` passed, 36 in each of the `platform` and `portable` test configurations. Both use the portable CleverLang font path. The checks cover glTF alpha and emission, smoke, dust, physics takes, caustics, cloth, hair, lighting, object order, canvas, text and film stills.
- `tools/test_skinning.py --live` matched all 400 vertices at each of 0, 0.37 and 0.8 seconds against Blender. Maximum error was 0.0000138 m against a 0.0001 m tolerance.
- Each HAL law ran with `"$CLEVER_BIN" test src/hal/gpu_hal.clvr --law NAME --n 1000`. The runner included edge cases. All passed.

| Law | Inputs |
| --- | ---: |
| gpuOnlyBufferBalances | 1,218 |
| specializationBalances | 1,200 |
| indirectCountsAligned | 1,218 |
| copyNeedsWholeWords | 1,256 |

The single-case laws `boxLayout`, `treeRefits` and `displayEncoderReusesStorage` passed in `geometry.clvr`, `tree.clvr` and `output.clvr`, using the same test command with the corresponding path and `--n 1`. These are executable checks.

Additional smoke runs covered one-shot PNG and linear PFM, PPM, a two-cell material sheet, animation with shutter sampling and temporal filtering, streamed text, framing and visibility, 20 analytic lights with an external impact table, and error recovery followed by reset. Sequential and progressive JPEG versions of an 81×79 PPM with restart markers produced byte-identical textured renders. `ffprobe` confirmed a 64×64 H.264 MP4 containing three frames.

## Warm edit measurements

I loaded a red Lambertian unit-half-extent box under a uniform white sky, with the camera at (0, −20, 0), lens 180 mm. Each request set object 0's x translation in 0.05 increments cycling from 0 to 0.35, rendered at 640×360 with one sample per pixel and denoising disabled, and overwrote a PNG. The server's `ms` includes request parsing, edits, tracing, readback, PNG encoding, file write and diagnostics. It excludes transport and client time.

The final build's first frame took 30.15 ms. The following 30 frames took **2.31–4.23 ms, median 2.76 ms**. The server recorded 31 renders, one BLAS build and 31 TLAS builds. A subsequent material-only edit left both build counts unchanged. Earlier runs before reusing compression tables ranged from a seven-frame 2.66–4.06 ms run to a 30-frame median of 13.36 ms under concurrent machine load. These runs had different system loads. The sub-10 ms result applies to the measured warm scene and settings. No allocation profiler was used. Request parsing, compression output growth, complex scene refreshes, optional diagnostics and linear output can still allocate.

## Scope and remaining differences

- The executable consumes exported `.cfx` scenes. It does not spawn the launcher to compile a CleverLang source file or package. Scene export stays upstream.
- The public HAL supports integer video fps and codec flags. The host rounds movie fps and uses the HAL defaults for bitrate. It loads explicit lip curves or a matching `.curves.json` sidecar. The movie contains video only. The reply reports omitted character audio or unavailable automatic lip sync in `not_rendered`.
- The portable Sora and JetBrains Mono glyphs replace OS text shaping. Exact system typography and all platform font options are outside the verified coverage. JPEG chroma expansion uses nearest samples. The repository PNG decoder excludes Adam7.
- Hardware verification covers Metal on this Mac. The SPIR-V selection path has not been run on Vulkan. The regression suite does not establish pixel equivalence for every supported scene, option or error response.
