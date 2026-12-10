# CleverFX v3.0 release integration

The local `feat/cfx-v3-release` branch builds and renders the MONSOON integration scene on Apple M5 Max hardware. Run `./cleverfx` from this worktree to use the matched `out/cleverfx-rt`, `out/cleverfx_core` and Metal libraries in `out/build/`. The Lane 6 handoff in `monsoon-shared/v3/V3_READY.json` records the release commit, binary paths, SHA-256 digests and scene DSL signatures.

## Merge record

The release started at `aeb79a1`. Each row passed both `./cleverfx build` and `./cleverfx check` before the next merge. The build still reports compiler warnings. The first director handoff was published at `930a2af`, after the first three branches rendered together.

| Step | Branch | Branch tip | Merge |
| --- | --- | --- | --- |
| 1 | `feat/cfx3-volumes-dust` | `26dca09` | `e48cc7c` |
| 2 | `feat/cfx3-restir-openpbr` | `50055ca` | `aa2668b` |
| 3 | `feat/cfx3-nedo-plugin` | `328e2b9` | `ecce896` |
| 4 | `feat/cfx3-plugin-sdk` | `e337ef5` | `4b8f5cb` |
| 5 | `feat/cfx3-2d-viewport-cad` | `41e0a2b` | `425abaf` |
| 6 | `feat/cfx3-gpu-hal` | `37de4ff` | `f826730` |
| 7 | `feat/cfx3-shaders-rt` | `4977fa7` | `3851dee` |
| 8 | `feat/cfx3-host-loaders` | `d2effd2` | `690cfae` |

## Combined scene

[Scene source](examples/monsoon_smoke/src/main.clvr) and [verification script](examples/monsoon_smoke/verify.py). Both the raw and OIDN High runs used Metal API validation, 320 × 180, 24 fps, 3 frames, 16 spp and AgX.

| Feature | Evidence from the same render |
| --- | --- |
| Many-Light Tree and ReSTIR DI | 208 moving emissive lanterns, 416 triangles plus one analytic source, 833 tree nodes. The tree rebuilt on both animated transitions. DI used four candidates and four spatial neighbours. |
| Spectral caustics | A flagged strip lit an extruded flint prism with IOR 1.72 and Abbe number 26. The light tracer reported two glass targets and dispatched 57,600 photons per sample. |
| OpenPBR, foliage and water | The scene compiled jade subsurface scattering, directionally brushed brass, cloth sheen, a translucent backlit leaf and a time-driven water material. |
| Heterogeneous mist | One animated 128³ `CFXV0001` grid with a GPU upload on each frame. |
| NeDO | The Metal baker simulated a 64-vertex silk sheet with zero reported self-intersections. The renderer played its `CFXD0001` cache and rebuilt its BLAS on all three frames. |
| Compositing | Three GPU canvas frames and three CoreText overlay composites. The HEVC contains three frames at 24 fps. |
| Numerical verification | All 518,400 path accumulator values per run were finite before postprocessing. All 518,400 linear RGB values per run were also finite before the view transform. The three captures in each run were distinct. |

The combined render uses the Metal hardware optical megakernel. For this combination use `Cam(shutter = 0f32)` and a heterogeneous `Volume`. ReSTIR DI and forced caustic light tracing require zero shutter motion blur. Forced light tracing also excludes homogeneous `haze`. The director's authored 0.45 shutter needs adjustment for this release. Film-time animation of meshes, water, mist and cloth is verified. The footage here is a release smoke test covering three frames of animation.

## Reproduce

From the release worktree on the test Mac, run the following commands. The script generates the mist asset if needed, invokes the NeDO bake through the launcher, and checks the Metal log, scene-linear files and path accumulator.

```sh
export OIDN_LIB=/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib
./cleverfx build
./cleverfx check
python3 examples/monsoon_smoke/verify.py
python3 examples/monsoon_smoke/verify.py --denoiser oidn --out out/integration/oidn
```

The verified local renders are in `out/integration/final/` and `out/integration/oidn/`. Each directory contains the movie, a PNG, three float PFM frames and a renderer log. Per-merge build and check logs are in `out/integration/{1..8}.{build,check}.log`.

## Additional verification

- A static scene containing 65,536 mesh emitters built 131,071 tree nodes and rendered with ReSTIR DI and Metal validation. This exercised the optical pipeline with plain materials and no shutter. Log in `out/integration/many/render.log`.
- The textured take and triplanar example rendered two frames with 30 bodies using four material IDs, 18 textures, a 128³ volume and two procedural puff bakes. Log in `out/integration/textured.log`.
- All six pure-CleverLang GPU modules passed MSL/AIR compilation and SPIR-V validation. ABI reflection matched 53 records across both targets, and the GPU execution parity suite passed on the M5 Max. Both take implementations preserve per-body material selection and instance IDs.
- The HAL passed native Metal and software Vulkan (Lavapipe) tests, both CleverLang ABI smoke tests and all 82 laws. The renderer uses Metal for the film path.
- The native CLI passed scene lint and all 1,580 ask checks, 24 launcher checks and 199 session/MCP checks. The host loaders passed 1,649 binary format checks, 2,096 image I/O checks including EXR, and 606,295 OBJ/GLB checks.
- Plugin SDK discovery, scaffolding, capability checks and plugin-specific inspect/ask/spec passed over the native MCP server. NeDO network and solver parity passed against the upstream December 5 checkpoint.
- Canvas GPU output matched all 8,294,400 reference bytes. The CAD, constraint and viewport suites passed. The AgX chart differed from Blender OCIO by at most 0.066 of one 8-bit code value.
