# CleverFX v1.0.0 morning report

## Release

`main` contains all four feature tracks. Both flagship films were delivered at **1920 × 1080, 24 fps, 48 traced spp**, with wavefront hardware RT, OIDN High, Film grade, and the strict render oracle.

| Track | Merge | Delivered |
| --- | --- | --- |
| P0 Meshes | `bec62d8` | Smooth indexed OBJ and GLB meshes, shared BLAS, per-instance streaming, and PNG base-color, normal and roughness maps. |
| P2 Optics | `3d3574c` | Physical sun and sky, animated clouds, HDRI importance sampling, haze, surface patterns, and native Metal shutter motion. Combined mesh and optics pipelines render on both backends. |
| P1 Modeling | `6961002` | Pure CleverLang sweep, loft, lathe, extrusion, heightfield, metaballs, text, Loop subdivision, and spatial placement. `Scene.triMesh`, `sweep`, `metaballs`, and `text3d` feed the indexed renderer. |
| P3 Agent tools | `b46cb56` | CLI spec, inspector, geometry lint, nine-invariant render oracle, and four-tool MCP server. |

## Films and hero stills

| Output | Frames / duration | Strict result |
| --- | --- | --- |
| [Waterpark POV v2](out/waterpark_pov_v2.mp4) | 120 / 5.000 s | Pass · mean luma 0.634 |
| [CleverFX Studio](out/cleverfx_studio.mp4) | 72 / 3.000 s | Pass · mean luma 0.599 |

| Hero | Frame | Output |
| --- | ---: | --- |
| Waterpark launch | 0 | [out/v1_waterpark_launch.png](out/v1_waterpark_launch.png) |
| Acrylic tunnel | 46 | [out/v1_waterpark_tunnel.png](out/v1_waterpark_tunnel.png) |
| Banked helix | 79 | [out/v1_waterpark_helix.png](out/v1_waterpark_helix.png) |
| Splashdown | 116 | [out/v1_waterpark_splash.png](out/v1_waterpark_splash.png) |
| Studio opening | 0 | [out/v1_studio_f0.png](out/v1_studio_f0.png) |
| Studio mid-orbit | 36 | [out/v1_studio_f36.png](out/v1_studio_f36.png) |

All six hero PNGs were inspected at 1080p and passed the strict oracle individually. Splash frame 116 was selected from four pre-encode candidates for clearer refractive droplets. Each of the two procedural splash crowns has 24,604 triangles in one watertight component.

## Solo M5 Max measurements

Apple M5 Max, 40-core GPU, macOS 27.3, Metal compiler 32023.921, CleverLang `125afde7`, Blender Open Image Denoise High for film. The test jobs ran serially on battery power. Door 7 values are three interleaved warm-run medians of renderer `RENDER` ms/frame. Timing includes image finishing and encoder submission. Raw mode uses one frame with adaptive sampling, denoising, and film grade off. Film modes use eight frames with adaptive threshold 0.020 and the default megakernel. [Door 7 run data](out/v1_verification/bench/results.json)

| Door 7, 1080p | v0.1 `0db285e` | v0.2 `9b72e80` | v1.0 | v1 vs v0.2 | Blender Cycles, historical |
| --- | ---: | ---: | ---: | ---: | ---: |
| Raw 128 spp | 911.3 | 834.2 | 826.0 | -1.0% | 6,630 |
| Film 128 spp | 879.8 | 850.0 | 868.5 | +2.2% | 6,120 |
| Film 32 spp | 645.4 | 613.6 | 571.0 | -6.9% | — |

Six additional A/B pairs at 128 spp Film gave 1,078.5 ms/frame for v0.2 and 1,075.5 ms/frame for v1.0. The median paired delta was -0.6%. The two timing passes show the spread on battery power. [Paired runs](out/v1_verification/bench/paired-film128.json)

The initial v1 build showed a roughly 4% slowdown in the two film tests. The final build specializes the hardware shaders for scenes with plain glass, and the table uses the reruns. The Cycles values are the original v0.2 report’s Door 7 measurements. The fresh same-session comparison below uses a shared OBJ workload. [Initial v1 runs](out/v1_verification/bench-before-specialization/results.json), [v0.2 benchmark](benchmarks/V02_BENCHMARK.md)

| CleverFX wavefront, 1080p, 48 spp film | Full-film ms/frame | First 12 frames, ms/frame |
| --- | ---: | ---: |
| Waterpark POV v2 | 2,610.8 | 1,811.3 |
| CleverFX Studio | 1,347.3 | 1,135.1 |

| Shared 524,288-triangle OBJ, 1080p, 32 spp | Native timing, ms | Process wall, ms |
| --- | ---: | ---: |
| CleverFX megakernel | 112.5 | 756.0 |
| CleverFX wavefront | 127.8 | 732.4 |
| Blender Cycles Metal | 1,142.8 | 2,513.1 |
| Jolteon Metal | 146.2 | 475.3 |

The shared mesh test uses a 40 mm camera, the same flat HDRI, and a four-bounce cap. Each engine uses its own surface model. The table shows three warm-run medians. CleverFX reports render through encoder submission. Blender 5.3.0 Metal times the render operator through PNG write. Jolteon `446504e` Metal measures environment baking, scene upload, rendering, and postprocessing. Process wall includes startup and output for each command. [Scene generator](benchmarks/mesh_compare.py), [Shared mesh run data](out/v1_verification/mesh_compare/comparison.json)

For a matched 96-segment lathe profile and OBJ export, the compiled CleverLang process took 5.56 ms and Forma `089f2df` took 7.15 ms. Values are six process-wall runs after one warm-up. CleverLang writes smooth normals and UVs. Forma’s strict CLI runs its manifold validation. [Profile and fixture](out/v1_verification/forma_compare/vase.forma)

## Verification and limits

- `./cleverfx check`, `./cleverfx build`, six procedural OBJ checks, and the MCP end-to-end test passed. The default megakernel Door 7 raw PPM matched the fresh pre-merge frame byte for byte through P0 and P2. The final megakernel and wavefront each matched their own pre-merge raw PPM byte for byte. The optical mesh and mesh-guide Metal libraries used by the films matched the final build by SHA-256.
- Both flagships reported zero unsafe camera frames. Waterpark lint reported 176 potential assembly overlaps among the resort primitives. The linter verifies imported asset paths and checks analytic primitive clearance on each frame.
- The optics pipelines use a single sampled Fresnel branch. Hardware motion rays interpolate camera and instance transforms. The endpoint TLAS supplies OIDN guides.
- The four temporary worker worktrees were removed after their commits were reachable from `main`. The four branch refs are retained.
