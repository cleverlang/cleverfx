# CleverFX v3 · Lane 3: pure-CleverLang GPU kernel suite

Branch `feat/cfx3-shaders-rt`. Every GPU kernel CleverFX v3 needs is now written in CleverLang
(`engine/src/gpu/*.clvr`, package `cleverfx_gpu`). No hand-written MSL and no Python MSL patching
is involved. The suite compiles with **0 errors and 0 warnings** to Metal (MSL → `metal -Werror`
→ AIR → metallib) and to Vulkan SPIR-V (validated with `spirv-val --target-env vulkan1.3`). Most
kernels have also **run on a GPU** (Apple M5 Max) against the legacy kernels they replace. The
table in §4 says which kernels ran and which only compiled.

> **Deliberate deviation from "eliminate":** the legacy `runtime/{wavefront,fx_bridge,cfxtake,hwrt_mesh,skinning}.metal`
> and `runtime/{hwrt_xform,mesh_variant}.py` are **still in the tree, and `tools/build.sh` is unchanged**.
> `cleverfx_rt.m` and the other v3 lanes still load them. This lane ships the replacement suite and
> the kernel-by-kernel parity map (§4). Deleting the old files is a separate change that has to land
> together with the host switch to these entry points (HAL lane). Deleting them now would break the
> v2 build for every other lane.

## 1. Reproduce

```sh
tools/gpu_gate.sh        # check + MSL + metal -Werror + metallib + SPIR-V + spirv-val + ABI check (~9 s)
tools/gpu_exec_test.sh   # runs the kernels on the local Metal GPU vs legacy kernels / CPU references
```

Toolchain: CleverLang `gpu-graphics-stages` @ `333b5b82` (`.lake/build/bin/clever`), Apple metal
32023.921, SPIRV-Tools v2025.1. Outputs go to `out/gpu/` (git-ignored): `<module>.{metal,msl.json,air,metallib,spv,spv.json}`,
`summary.json`, `gate.log`, `exec.log`, `exec_wavefront.ppm`.

`engine/src/gpu/clever.toml` makes this directory a separate package. The v2 host compiler
(`gpu-reg-lean`, `tools/build.sh` step 1) rejects `@gpu`, and the separate package keeps it out of
that build. I checked this: `clever build engine` stays "up to date" with the new directory present.
With the manifest removed, the host build fails on `@gpu`.

## 2. Modules, line counts, compiled sizes

| module | lines | code lines | entry points | MSL bytes | .air bytes | .metallib bytes | .spv bytes | ray query |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| types.clvr | 282 | 203 | 1 | 13,862 | 14,160 | 14,312 | 35,128 | no |
| adapters.clvr | 250 | 198 | 1 | 10,626 | 7,568 | 7,758 | 18,472 | yes |
| shading.clvr | 1003 | 891 | 1 | 66,236 | 67,136 | 67,102 | 104,604 | yes |
| dynamic_scene.clvr | 256 | 210 | 2 | 19,200 | 22,768 | 26,453 | 35,928 | no |
| post.clvr | 671 | 565 | 20 | 42,948 | 44,880 | 134,982 | 77,716 | yes |
| wavefront.clvr | 741 | 645 | 11 | 122,491 | 115,216 | 185,430 | 177,336 | yes |
| **total** | **3203** | | **36** | | | | | |

For comparison, the replaced legacy code is 2153 lines of `.metal` (wavefront 1038, fx_bridge 766,
cfxtake 150, hwrt_mesh 128, skinning 71), plus the two Python patchers and the MSL helpers they
generate.

Modules with ray queries also require `VK_KHR_ray_query` and `VK_KHR_acceleration_structure` in SPIR-V.

`types.clvr` and `adapters.clvr` define the shared records and helpers. Every module in the
directory sees them; the compiler emits only what each entry point uses. `types.clvr` has one
reflection-only entry point, `abiLayout`, which binds all 31 ABI records so they are always reflected.

## 3. Reflection manifest (entry points)

The full manifests are in `out/gpu/*.msl.json` / `*.spv.json`, and a digest is in `out/gpu/summary.json`.
Entry-point names in the emitted code are `cs_entry_<name>`.

| module | entry | workgroup | shared B | bindings |
|---|---|---|---:|---|
| dynamic_scene | `takeInstances` | 64 | 0 | 0 cur0, 1 cur1, 2 prev0, 3 prev1 (BodyPose48 blocks), 4 bodies, 5 meta (CfxtBody), 6 frame, 7 shutter, 8 instances, 9 shading, 10 motion, 11 motionKeys, 12 shade, 13 parts |
| dynamic_scene | `skinDeform` | 64 | 0 | 0 vin, 1 deltas, 2 palette, 3 weights, 4 out, 5 params |
| wavefront | `wfBegin` | 1 | 0 | 0 frame, 5 control, 20 adaptiveArgs |
| wavefront | `wfGenerate` | 128 | 0 | 0 frame, 2 paths, 3 queue, 5 control, 19 adaptiveTiles, 21 blueNoise |
| wavefront | `wfIntersect` @ray | 128 | 0 | 2 paths, 3 queue, 4 hits, 5 control, 11 accel, 12 instances |
| wavefront | `wfSortCount` | 128 | 2048 | 4 hits, 5 control, 6 ranks, 7 groupCounts |
| wavefront | `wfSortScan` | 256 | 1088 | 5 control, 7 groupCounts |
| wavefront | `wfSortScatter` | 128 | 0 | 3 queue, 4 hits, 5 control, 6 ranks, 7 groupCounts, 8 sortedQueue, 9 sortedHits |
| wavefront | `wfShade` | 128 | 0 | 0 frame, 1 sky, 2 paths, 5 control, 8 sortedQueue, 9 sortedHits, 10 shadows, 12 instances, 13 xforms, 14 tris, 15 smp, 16 materials, 17 lights, 21 blueNoise, 22–24 albedo/normal/ORM atlases, 25 hdri, 26 verts |
| wavefront | `wfTraceShadow` @ray | 128 | 0 | 1 sky, 2 paths, 5 control, 10 shadows, 11 accel |
| wavefront | `wfAdvance` | 1 | 0 | 5 control |
| wavefront | `wfResolve` | 64 | 0 | 0 frame, 2 paths, 5 control, 18 accum |
| wavefront | `wfPrimaryGbuf` @ray | 8×8 | 0 | 0 frame, 11 accel, 12–16, 22–24, 26 verts, 27 gbuf |
| post | 20 kernels | 8×8 / 32 / 64 / 256 | ≤1024 | see `out/gpu/post.msl.json` |
| shading | `shadingSelfTest` @ray | 1 | 0 | 0 out, 1 bn, 2 atlas, 3 smp, 4 materials, 5 lights, 6 sky, 7 frame, 8 scene |
| adapters | `adapterSelfTest` @ray | 64 | 0 | 0 out, 1 outU, 2 scene |

Every wavefront kernel uses one binding table, so the host binds each resource once.

`minBindingSize` in reflection equals `N × stride` of the declared `Array<T, N>`. These N are
**clamp capacities** (the dynamic-index clamp bound): 524,288 paths per wave, 65,536 instances,
4M triangles/vertices, 8M pixels. They are not allocation requirements. A host that binds smaller
buffers must keep every index it hands a kernel in range. Every kernel already guards with the
counts it receives.

ABI check (`tools/gpu_abi_check.py`): 53 records reflected. 25 wire layouts were asserted against
CLEVERFX_V3_CONTRACT.md, the clever-world SPEC and the legacy `*_shared.h` headers (sizes and key
offsets):
- CGEO0001 header, vertex, triangle, meshlet, part and bond
- CFXT0001 header, body and `BodyPose48`
- CFXV0001 `VolumeHeader`
- the Metal user-ID and motion instance descriptors, and `HwRtInstance`
- the take and skinning records, `MeshVert` / `MeshTri`, and the G-buffer texel

All 36 scalar-only records are tightly packed. MSL and SPIR-V layouts are identical for all 53. **0 errors.**

## 4. Parity checklist: legacy kernel → v3 entry point

Status key:
- **RAN=** executed on the GPU and matches the legacy kernel or a CPU reference (numbers in §5)
- **RAN~** executed, sanity checks only
- **COMPILED** gated (MSL, `-Werror`, AIR, SPIR-V, spirv-val) but not yet executed

| legacy | v3 | status |
|---|---|---|
| `cfxtake.metal` `cfx_take_instances` | `takeInstances` | **RAN=** bit-identical instance descriptors, shading transforms, motion descriptors and 24-float motion keys (Z-up, Y-up, motion on/off, teleports). New: per-body `material_id` → `InstanceShade.materialId = materialBase + min(id, count−1)`, mesh offsets from `CgeoPart`, sub-frame `TakeShutter.time` (time 0 = shutter-open key, verified) |
| `skinning.metal` `skin_deform` | `skinDeform` | **RAN=** bit-identical, 5000 verts with 7461 morph deltas, out-of-range morph slots, zero-w tangents |
| `wavefront.metal` `wf_begin` | `wfBegin` | **RAN=** adaptive mode, checked against the CPU (path and resolve counts); the wave is capped at whole tiles with all their samples (≤ 524,288 paths) |
| `wf_generate_primary` | `wfGenerate` | **RAN=** adaptive: the generated pixels are exactly the active tiles × samples, with correct sample indices. 8×4 Morton tiles, lens and shutter jitter |
| `wf_intersect` | `wfIntersect` | RAN~ |
| *(new: material-ID sort/compaction)* | `wfSortCount` → `wfSortScan` → `wfSortScatter` | **RAN=** identical to a CPU stable counting sort: 300,001 paths in 2,344 groups, 16 buckets, dead paths dropped, bucket table and shade dispatch arguments |
| `wf_prepare_shade` | `wfSortScan` (writes the shade dispatch arguments) | **RAN=** |
| `wf_shade_emit` + `wf_shade_glass` + `wf_shade_opaque` | `wfShade` (one kernel over the material-sorted queue) | RAN~ plus an **energy check**: the area light's contribution estimated by NEE+MIS and by BSDF sampling alone agree within 1.5% (32 spp) |
| `wf_trace_shadow` | `wfTraceShadow` | RAN~ |
| `wf_prepare_next` | `wfAdvance` | RAN~ |
| `wf_resolve` | `wfResolve` | RAN~ |
| `hwrt_mesh.metal` (`mesh_surface`, `mesh_face_normal`, `mesh_albedo`) | `resolveSurface`, `faceNormal`, `InstanceShade.tintRgba` + `matTextured` | RAN~ (via `wfShade`) |
| `hwrt_xform.py` / `mesh_variant.py` (patch generated MSL into HWRT / mesh variants) | native `@ray` `traceScene` in every kernel; `wfPrimaryGbuf` replaces the `gbuf` variant | RAN~ |
| `fx_bridge.metal` `cleverfx_unpack_oidn` | `packOidn` (xyz = 0) | **RAN=** bit-identical |
| `cleverfx_unpack_oidn_xyz` | `packOidn` (xyz = 1) | **RAN=** max rel 1.1e-5 (matrix operation order) |
| `cleverfx_tonemap_buf_bgra` | `tonemapBgra` | **RAN=** ≤ 1 LSB |
| `cleverfx_tonemap_bgra` | `tonemapTexBgra` | **RAN=** ≤ 1 LSB |
| `cleverfx_grade_film` | `gradeFilm` | **RAN=** ≤ 1 LSB on all 32,768 bytes |
| `cleverfx_adapt_eval_tiles` | `adaptEvalTiles` | **RAN=** 256/256 tile flags identical (121 active, non-degenerate case) |
| `cleverfx_pack_mfx` | `packMetalFx` (writes float staging buffers; the host blits them into the MetalFX textures) | COMPILED |
| `cleverfx_temporal_tonemap` | `temporalTonemap` | COMPILED |
| `cleverfx_adapt_init` | `adaptInit` | COMPILED |
| `cleverfx_adapt_compact_tiles` | `adaptDilateTiles` + `adaptCompactTiles` (ordered scan, no atomics) | **RAN=** the same tile set as legacy (the legacy order depends on atomics; v3 is sorted and matches the CPU), identical `bufCounts`, correct indirect arguments |
| `cleverfx_adapt_set_indirect` | `adaptSetIndirect` | COMPILED |
| `cleverfx_adapt_resolve` | `adaptResolve` + `adaptSumSamples` (per-group partials, no atomics) | COMPILED |
| `cleverfx_glare_down` / `cleverfx_box_blur` | `glareDown` / `boxBlur` | COMPILED |
| `cleverfx_pick_ids` | `pickIds` @ray | COMPILED |
| `cleverfx_firefly_excess` / `cleverfx_atrous_exchange` | `fireflyExcess` / `atrousExchange` | COMPILED |
| `cleverfx_sum_rgb` | `sumRgb` (per-group partials) | COMPILED |
| `cleverfx_xyz_to_rec709` | `xyzToRec709` | COMPILED |

Shading library (`shading.clvr`) feature checklist. Every item below is reached from `wfShade`, and
each one compiled:

- [x] GGX microfacet (D, Smith Λ, VNDF-style half-vector sampling, eval + pdf), plastic + clear coat, metal, metallic-roughness PBR
- [x] AgX and ACES display transforms (AgX RAN: black → 0, monotonic over 2^-12..2^6, neutral greys)
- [x] Hero-wavelength spectral dispersion: Cauchy from `abbe` (n_d check: 1.5168 exact), sech² wavelength sampling, CMF weights
- [x] Belcour–Barla Airy thin films with spatially varying thickness: on glass (lossless coating) and on opaque surfaces (conductor film replaces a metal's F0; a dielectric film tints other bases), as in `optics_msl.h`. Compiled; no film material is in the execution scenes yet
- [x] Thin-sheet backlit foliage `M_LEAF` (reflect / diffuse transmit lobes, per-leaf variation)
- [x] Animated dielectric water (wave-slope normals, flow, Beer absorption, rough/frosted glass)
- [x] **Triplanar PBR terrain** (`terrainSurface`): whiteout-blended normals; rock/grass layers by slope and height. Atlas rects, so steep cliffs never stretch UVs (RAN: cliff block in the wavefront scene)
- [x] Mesh PBR (albedo/normal/ORM atlases with per-material rects, tangent-space normal maps)
- [x] Clay, brand emitter, area lights (RIS over ≤16 lights, power-heuristic MIS), sun NEE, physical sun-sky + clouds, HDRI lookup, height haze
- [x] Thin-lens camera with lens shift and continuous shutter time

## 5. Execution results (`tools/gpu_exec_test.sh`, Apple M5 Max)

```
adapters   max |cos err| 8.1e-07  |sin err| 7.7e-07  |atan2 err| 1.7e-06  |acos err| 1.9e-06
           exp/ln/tanh/atanh within 2e-6 of libm; f16 decode exact
           udiv/umod exact on 2048 cases: full-range dividends, divisors 1 .. 2^31-1 incl. 2^16, 2^24 edges
take       instance xform / words / shading xform / motion keys / motion descriptors: identical (3 configs)
           material_id lookups wrong: 0; shutter time 0 vs shutter-open transform: 2.3e-06
skin       max rel diff vs skinning.metal 0.0
sort       300001 paths: live 270140 (ref 270140), order/hit/bucket-table mismatches 0
post       packOidn 0 / XYZ 1.1e-5; tonemapBgra, tonemapTexBgra, gradeFilm <= 1 LSB; adaptEvalTiles 0/256 differ
agx        grey ramp: black -> 0, 0.18 -> 125, 2^6 -> 255, monotonic, channel spread <= 1
adaptive   74/256 tiles kept: ordered list = CPU, tile set = legacy, bufCounts identical, indirect (37,1,1,2368);
           adaptive wfBegin/wfGenerate: 7104 paths = 74 tiles x 32 x 3 spp, 0 outside the active set
shading    closed forms (cos, sin, atan2, e, ln10, udiv, f16, Cauchy n_d, acos) max rel err 1.6e-06;
           40/40 outputs finite; Airy R in [0,1]; lightSample pdf == lightPdf (9.1882)
wavefront  64x64x4spp, 6 bounces: mean radiance 0.519, 0 non-finite, bit-identical across two runs;
           primary G-buffer hits 2780/4096 pixels
           energy (32 spp): area-light contribution 0.0910 via NEE+MIS vs 0.0924 via BSDF sampling only (1.5%)
```

The wavefront scene is a ground plane, a one-sided area light, a triplanar cliff block and the
sun-sky with haze. The render (`out/gpu/exec_wavefront.ppm`) shows sky with clouds, lit ground, the
textured cliff, and the area light's sun shadow offset along −sun.

This is a sanity render. **It has not been compared pixel-for-pixel with the legacy wavefront
renderer.** That comparison needs the host switch, because the legacy renderer depends on the
`build.sh` generated helpers.

## 6. Lane 1 adapters (`adapters.clvr`)

| adapter | replaces (pending intrinsic) | tag | measured |
|---|---|---|---|
| `cosF`, `sinF`, `cosSin2Pi` | `cos`, `sin` | APPROX | ≤ 8.1e-7 abs over ±8π |
| `atan2F`, `acosF` | `atan2`, `acos` | APPROX | ≤ 1.9e-6 |
| `expF`, `lnF`, `tanhF`, `atanhF`, `coshF`, `finiteF` | `exp`, `log`, `tanh`, `atanh`, `cosh`, `isfinite` | EXACT (via `exp2`/`log2`) | ≤ 2e-6 |
| `cross3`, `len3`, `reflect3`, `selF`/`sel3`/`selU`, `minU`/`maxU` | `cross`, `length`, `reflect`, `select`, integer min/max | EXACT | |
| `udiv`, `umod` | U32 `/`, `%` | EXACT for every `a` and every `0 < b < 2^31` | exact on GPU, 2048 full-range cases |
| `f16ToF32`, `packBgra8`, `unpackRgba8Linear` | `as_type`/bitcast, `pack_unorm4x8` | EXACT | exact on GPU |
| `traceScene(…, time, mask)` | `rayQueryTraceMotion` with time and mask | **NO-OP time, NO-OP mask** | functional gap (§7) |
| `occluded` | any-hit / terminate-on-first-hit | EXACT result, slower (closest hit) | |

## 7. Functional gaps (known, tracked)

1. **Per-ray motion time is ignored** (`traceScene` time NO-OP). Paths carry a continuous shutter
   time, and `takeInstances` still writes the two-key motion descriptors and keys. But traversal
   uses the TLAS built at `TakeShutter.time`, so motion blur is **per wave** (the host renders waves
   at stratified shutter times), not per ray. It becomes per ray once Lane 1 lands motion ray queries.
2. **Ray masks are ignored** (mask NO-OP). Instances flagged `F_NOCAM` (mask `0xB` for camera rays)
   are visible to camera rays until masked queries land.
3. **No atomics.** Compaction (wavefront sort, adaptive tiles) and reductions (sample sums, energy
   audit) are deterministic multi-pass scans and per-group partials. They need one extra dispatch
   each, and the results are reproducible.
4. **No texture writes.** MetalFX inputs and BGRA output go to buffers (`packMetalFx`, `Bgra8`
   words); the host blits them into textures.
5. **No texture arrays or 3D textures.** Materials use albedo/normal/ORM atlases with per-material
   UV rects. CFXV volume sampling is not part of this suite.
6. HDRI **importance sampling** (CDF tables) is not ported. The HDRI is looked up on escape, with
   BSDF-only MIS.
7. Analytic primitives (spheres, boxes in the v2 `rt.clvr` scenes) are assumed to be **tessellated**
   by the host; the suite traces triangle BLASes only.
8. Take files with 32-byte poses must be **widened to `BodyPose48` by the host** (the pose blocks are
   four bindings that the host offsets to cur0/cur1/prev0/prev1).

## 8. Notes for other lanes

- **Lane 1 (compiler), emitter issues found:**
  - (a) `if (a == b)` is emitted as `if ((a == b))`. Under `metal -Werror` that is `-Wparentheses-equality`.
    The workaround used throughout is to bind the test first: `val leader = lane == 0u32; if (leader)`.
  - (b) A user record named `Sampler` silently resolves to the builtin sampler type, which gives a
    confusing "expected a shader record or vector" error. This suite uses `PathRng` instead.
  - (c) Missing features that the adapters cover: everything in §6, plus vec/scalar `/`, vec + scalar,
    `else if`, early return and `break`.
- **HAL lane:**
  - The instance descriptors written by `takeInstances` (`CfxUserIDInstance`, `CfxMotionInstance`)
    use the **Metal** layout. Vulkan's `VkAccelerationStructureInstanceKHR` differs: 64 bytes, a
    row-major 3×4 matrix, a 24-bit custom index with an 8-bit mask, and a 64-bit BLAS address. The
    Vulkan path needs a small conversion kernel or a second writer.
  - Wavefront dispatch is indirect through `control` words: 4..7 for the active set, 8..11 for shade
    and shadow, 12..15 for resolve. Byte offsets are 16, 32 and 48.
  - The host ping-pongs `queue` and `sortedQueue` after every `wfAdvance`.
  - **Which TLAS to bind.** While the trace adapter ignores time, every query in this suite is a
    plain (non-motion) ray query. The TLAS bound at binding 11 must therefore be built from the
    **user-ID descriptors** (`takeInstances` binding 8, posed at `TakeShutter.time`), not from the
    motion descriptors and keys (bindings 10 and 11). Those exist for the motion TLAS that per-ray
    time will use later.
  - **Emitter ownership.** `takeInstances` writes `InstanceShade.lightIndex = 0x00ffffff`, meaning
    the body is not in the light list. An emissive body like that gets full emission on BSDF hits and
    no NEE, which is correct. If the host also registers an emissive body as an area light, the host
    must patch that body's `lightIndex` to the light's slot. Otherwise the emission is counted twice
    (once by NEE, once at weight 1).

## 9. Files

- `engine/src/gpu/{clever.toml,types,adapters,shading,dynamic_scene,post,wavefront}.clvr`
- `tools/gpu_gate.sh`: compile/validate gate and summary
- `tools/gpu_abi_check.py`: wire-ABI assertions from reflection
- `tools/gpu_exec_test.{m,sh}`: GPU execution against the legacy kernels
