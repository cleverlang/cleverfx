# CleverFX v3 lane 5: volumes, multi-material takes, triplanar terrain

> **One deviation from the brief.** It asked for `take(..., materials = [mat0, mat1, ...])`.
> CleverLang has neither varargs nor coercion from an array literal to `Buf<Mat>` (`[a, b]` is an
> `Array<Mat, N>`, and a `Buf<Mat>?` parameter rejects it). The material table is therefore built
> with the free function **`mats(m0, m1, ..., m15)`**: `take(..., materials = mats(granite, moss,
> timber, concrete))`. Everything else follows the brief and `CLEVERFX_V3_CONTRACT.md`.

The lane adds three features:

1. **Heterogeneous volumes.**
   - CFXV0001 `.cfxvol` f16 density grids, memory-mapped, blitted into `MTLTextureType3D`
     R16Float textures and interpolated between frames at film time.
   - Procedural FBM impact-dust puffs, baked on the GPU each frame.
   - Both are delta-tracked through the path tracer in the megakernel, wavefront and optics
     backends. Lighting is two-lobe Henyey-Greenstein sun and HDRI in-scatter with shadow rays
     (sunbeams), a multi-scatter approximation and sky fill. Surfaces receive volumetric shadows.
2. **Per-body textured PBR materials on takes.** CFXT0001 `material_id` picks a body's entry in the
   take's material table: granite, mossy rock, fence timber or concrete Jersey barriers, all in
   one take. Each entry can carry albedo, normal and roughness maps.
3. **Triplanar PBR shading** (`triplanar = true` on `Plastic`, `Metal` and `Clay`): albedo,
   roughness and normal maps are projected along X, Y and Z and blended by pow(|n|, 4), so steep
   cliffs show no UV stretching.

Machine: Apple M5 Max (40-core GPU, 48 GB). Every number below was measured on this branch.

## DSL for cfx-alpine-director

```kotlin
import cleverfx.*

runScene(out) {
  // ── Texture-mapped materials (PNG or JPEG; Poly Haven nor_gl normals) ─────────────────
  // Maps shade every mesh / heightfield / triMesh / take body using the material.
  // texScale = repeats per UV unit, or per metre with triplanar.
  val granite = clay(Clay(col = rgb(1f32, 1f32, 1f32), rough = 1f32, sss = 0f32, bump = 0f32,
    tex = "assets/rock_boulder_dry_diff_1k.jpg", normalMap = "assets/rock_boulder_dry_nor_gl_1k.jpg",
    roughMap = "assets/rock_boulder_dry_rough_1k.jpg", triplanar = true, texScale = 0.9f32))
  val moss = clay(Clay(col = rgb(1f32, 1f32, 1f32), rough = 1f32, sss = 0f32, bump = 0f32,
    tex = "assets/mossy_rock_diff_1k.jpg", normalMap = "assets/mossy_rock_nor_gl_1k.jpg",
    roughMap = "assets/mossy_rock_rough_1k.jpg", triplanar = true, texScale = 0.8f32))
  val timber = plastic(Plastic(col = rgb(1f32, 1f32, 1f32), rough = 1f32,
    tex = "assets/old_planks_02_diff_1k.jpg", normalMap = "assets/old_planks_02_nor_gl_1k.jpg",
    roughMap = "assets/old_planks_02_rough_1k.jpg", texScale = 0.45f32))          // UV-mapped
  val concrete = plastic(Plastic(col = rgb(1f32, 1f32, 1f32), rough = 1f32,
    tex = "assets/concrete_wall_001_diff_1k.jpg", normalMap = "assets/concrete_wall_001_nor_gl_1k.jpg",
    roughMap = "assets/concrete_wall_001_rough_1k.jpg", texScale = 0.5f32))

  // ── Triplanar terrain: steep heightfield cliffs without UV stretching ─────────────────
  val cliff = clay(Clay(col = rgb(0.78f32, 0.84f32, 0.95f32), rough = 1f32, sss = 0f32, bump = 0f32,
    tex = "assets/rock_face_diff_2k.jpg", normalMap = "assets/rock_face_nor_gl_2k.jpg",
    roughMap = "assets/rock_face_rough_2k.jpg", triplanar = true, texScale = 0.2f32)) // 5 m tiles
  var wall = heightfield(241u32, 161u32, 12f32, 20f32, { x, y -> cliffHeight(x, y) })
  triMesh(wall, cliff)

  // ── One take, four materials: CFXT0001 material_id indexes the table ──────────────────
  // 0 granite, 1 mossy rock, 2 fence timber, 3 concrete barriers, 4 cairn stones (contract).
  // Up to 16 entries; ids past the table use entry 0. Without `materials` every body uses the
  // single `material`, as before; with it, `materials` supersedes `material`.
  take("sim/rockfall.cfxtake", geometry = "sim/rockfall.cgeo", upAxis = "y",
    materials = mats(granite, moss, timber, concrete))

  // ── Heterogeneous smoke/dust from clever-sim-fluid ────────────────────────────────────
  volume(Volume(path = "dust/impact_plume.cfxvol",
    density = 1f32,                              // scales the file's m^-1
    albedo = v3(0.80f32, 0.70f32, 0.57f32),      // single-scattering albedo (dust: tan)
    g = 0.62f32,                                 // forward lobe; 22% back lobe at -0.4 g is built in
    multiScatter = 0.65f32,                      // weight of the multi-scatter octaves (0 = single)
    pos = v3(0f32, 2.5f32, 0f32),                // world offset of the file's AABB
    start = 0f32, speed = 0.4f32,                // film time -> volume time
    fallback = "dust/plume_test.cfxvol"))        // used when path is missing
  // upAxis is optional: the file's flags bit 2 says Z-up; unset = +Y up (remapped to Z-up).

  // ── Procedural impact dust (GPU-baked FBM puffs) ──────────────────────────────────────
  dustPuffs(DustPuffs(density = 0.45f32, albedo = v3(0.78f32, 0.69f32, 0.58f32), g = 0.6f32,
    res = 128u32,                                // voxels along the field's longest axis
    table = "sim/impacts.json"))                 // {"impacts":[{"pos":[x,y,z],"time":t,"impulse":N}]}
  dustPuff(DustPuff(pos = v3(-4.2f32, 7.2f32, 0.2f32), time = 0.3f32, radius = 1.6f32,
    density = 1.2f32, rise = 0.6f32, drift = v3(0.4f32, -0.3f32, 0f32), growth = 1.6f32, life = 4f32))
}
```

Field reference:

- **Material map fields.** `tex`, `normalMap`, `roughMap`, `texScale = 1`, `triplanar = false` are
  available on `Plastic`, `Metal` and `Clay`. `col` multiplies the albedo map and `rough`
  multiplies the roughness map.
  - Maps apply to mesh-backed geometry only: `mesh`, `triMesh`, `heightfield` and take bodies.
    Analytic `box`, `sphere` and `floor` ignore them.
  - Triplanar runs in world space on static meshes. On take bodies it runs in object space, so the
    texture rides with a tumbling rock.
  - Meshes without tangents, including every CGEO take body, get per-triangle UV tangents on the
    fly, so normal maps work on them.
- **`Volume`.** Fields: `path, density = 1, albedo = (0.78, 0.70, 0.60), g = 0.55,
  multiScatter = 0.6, pos, start = 0, speed = 1, upAxis, fallback`.
  - Frames past the end hold the last frame. A 2-channel file (flags bit 1, temperature) is
    accepted; only density is used.
  - Lighting comes from the sun, the HDRI and the sky. `pointLight`/`spotLight`/area lights do not
    scatter in volumes (they still light surfaces behind and inside them).
  - **Not exercised by the verification scene:** 2-channel files, the `fallback` path, an explicit
    `upAxis` override, and HDRI-lit volumes (the test scene uses the analytic sky). The take
    material table is exercised with ids 0 to 3 only: a fifth entry (cairn stones, id 4), an
    out-of-range `material_id` and maps on `Metal` have not been rendered. The code paths exist and
    parse; treat them as unverified until a scene uses them.
- **`DustPuffs` / `DustPuff`.** `DustPuffs` fields: `density = 1, albedo, g = 0.6,
  multiScatter = 0.6, res = 128, noiseFreq = 1.1, table`. `DustPuff` fields: `pos, time = 0,
  radius = 1.2, density = 1, rise = 0.5, drift, growth = 1.6, life = 3.5`.
  - A JSON table entry may give `radius` or an `impulse` (radius = 0.7 + 0.45·log10(1 + J/400)),
    plus `density`, `rise`, `drift [x, y]`, `growth` and `life`.
  - There is one dust field per scene and at most 512 puffs. At most 4 volumes per scene, counting
    the dust field.

Scene IR emitted, for agents writing `.cfx` directly:

```
material m0 clay col 1 1 1 rough 1 albedomap "assets/a.jpg" normalmap "assets/n.jpg" roughmap "assets/r.jpg" texscale 0.9 triplanar 1
take path "a.cfxtake" geometry "a.cgeo" prim 4 prims 4,5,6,7 start 0 speed 1 up y
volume path "plume.cfxvol" density 1 albedo 0.8 0.7 0.57 g 0.62 ms 0.65 pos 0 2.5 0 start 0 speed 0.4 [up y|z] [fallback "f.cfxvol"]
dustpuffs density 0.45 albedo 0.78 0.69 0.58 g 0.6 ms 0.6 res 128 freq 1.1 [path "impacts.json"]
dustpuff pos -4.2 7.2 0.2 time 0.3 radius 1.6 density 1.2 rise 0.6 drift 0.4 -0.3 growth 1.6 life 4
```

`prims` lists the take's hidden template primitives, one per material entry, and must start with
`prim`. `tools/lint.py` and `tools/ask.py` understand all of the above.

## Verification scene: `examples/volume_dust_test/`

```
examples/volume_dust_test/make_assets.sh        # CC0 Poly Haven maps, 128^3 plume, take (gitignored)
./cleverfx render examples/volume_dust_test --w 1920 --h 1080 --spp 48 --frames 113 \
  --dump-frame 50 shotA.png --dump-frame 80 shotB.png --dump-frame 112 shotC.png --out film.mp4
```

The assets:

| Asset | What it is |
|---|---|
| `plume_128.cfxvol` | Real CFXV0001 written by `tools/gen_cfxvol_plume.c`: 128³, 48 frames at 24 fps, f16, **+Y up** (the contract default, so the Y-up → Z-up remap is exercised), peak 3 m⁻¹, 201 MB. It is a rising column of eroded billows plus a ground-rolling skirt. The density field is synthetic, not a fluid solve. |
| `alpine_props.cgeo` + `alpine_mixed.cfxtake` | From `tools/gen_material_take.py`. 30 bodies with real UVs and smooth normals: 8 granite boulders (id 0), 4 mossy (id 1), 13 fence posts and rails (id 2), 5 Jersey barriers (id 3). The runtime reports `4-material table, bodies per material: 8 4 13 5`. |
| `alpine_impacts.json` | 24 world-space dust impacts (landing and stopping points, impulse-sized), written by the same tool. |
| Textures | CC0 Poly Haven: `rock_boulder_dry`, `mossy_rock`, `old_planks_02`, `concrete_wall_001`, `rock_face` (2k), `rock_ground`. |

The film has three shots (1080p PNGs in `out/volume_dust_test/final/`, each inspected):

- **Shot A (frame 50)** is wide and backlit. The low sun is in frame and the plume glows along its
  rims through forward scattering. Dust shadows fall on the gravel under the plume and the impact
  puffs. The timber fence casts long shadows toward camera, and the concrete barrier row is
  textured.
- **Shot B (frame 80)** looks along the cliff face. One heightfield wall carries the same `rock_face`
  maps twice. The near half is UV-mapped, and the heightfield's footprint UVs smear into vertical
  streaks down the 80° face. The far half is triplanar and keeps crisp, isotropic rock detail. The
  seam between them runs vertically through the middle of the frame.
- **Shot C (frame 112)** looks down over the settled boulders through the drifting plume and impact
  dust, so the frame is hazy and warm. One take shows pale granite, lichen-green mossy rock,
  wood-grain fence timber and cast-concrete barriers with formwork joints, which read beige through
  the dust.
- **Wavefront** (`--wavefront`, take-free variant: takes are megakernel-only): the same plume, puffs
  and triplanar cliff. At 960×540, 32 spp (adaptive, OIDN), frame 40, it matches the megakernel at
  **PSNR 68.1 dB, SSIM 0.99992**.
- **Order independence.** With several volumes, each segment tracks every volume, keeps the nearest
  collision and multiplies the transmittances, so the result does not depend on statement order.
  (An earlier version composited volumes in declaration order; swapping `volume` and `dustPuffs`
  changed the image by 30.9 dB and darkened the plume in shot C. On the final binary, at shot C,
  960×540, 64 spp, the two orders agree at 50.7 dB / SSIM 0.992. The difference is structureless
  grain inside the region where both volumes are tracked, because the random numbers are consumed
  in a different order.)

Gate:

- `./cleverfx build` and `./cleverfx check` give 0 errors. All 12 packages pass, including
  `examples/volume_dust_test` (696 functions, 78 laws).
- `tools/lint.py examples/volume_dust_test` reports no issues.

## Backwards compatibility

The four required scenes were rendered before any change on this branch and again with the final
binary (960×540, 16 spp, OIDN; frame 64 for the take scenes, frame 0 otherwise):

| Scene | PSNR vs pre-change | SSIM |
|---|---|---|
| `cleverfx_studio` | ∞ (bit-identical) | 1.000000 |
| `botanical_hero` | ∞ (bit-identical) | 1.000000 |
| `rockfall_avalanche` | ∞ (bit-identical) | 1.000000 |
| `domino_sunrise_10k` | ∞ (bit-identical) | 1.000000 |

The pre-change build (`aeb79a1`) renders the take scenes bit-identically run to run, and so does
this branch. An intermediate version did not: once the textured and triplanar paths were added to
`mesh_surface`, the G-buffer kernel (`cleverfx_gbuf_mesh`) produced different depth and motion
vectors for some SIMD groups on identical inputs. Dispatching it twice in one frame gave different
results, in scenes that never take the new paths. The OIDN guides changed with them, about 53 dB run
to run. Bisecting by metallib, then by code block, showed that the kernel's own code shape triggers
it, not any uninitialized input; it looks like a GPU compiler problem. Building that one kernel with
`mesh_surface` as a real call (`-DMESH_SURFACE_NOINLINE=1` in `tools/build.sh`) makes it
deterministic in all five scenes (0 differing words in 30 frames each). The beauty kernels keep
the inlined function and were deterministic throughout.

Scenes without the new statements take the old code paths:
- `OPT_VOLUME` is unset, so tracking and shadow transmittance return early.
- A 1³ dummy 3D texture is bound.
- `texScale ≤ 0` reads as 1.
- A single-material take has `prims = {prim}` and every body gets `userID = prim`, as before.

## Performance (Apple M5 Max)

> The machine was shared during every measurement session (other lanes' simulations and builds),
> and single runs varied by up to 2×, even within a round. Read the numbers as a range, not a point.
> Each round renders all four configurations back to back. Two statistics are reported: the
> difference of the per-configuration minima (the least-contended runs) and the median of the
> per-round paired differences. `gpu_frame_ms` (first GPU start to last GPU end of the trace command
> buffers, opt-in with `CFX_GPU_TIMER=1`) tracked wall time within 1% in every run, because the
> renders are GPU-bound.
>
> Determinism: two renders with `--denoiser none --adaptive 0` of `volume_dust_test` (megakernel,
> frame 112) and of its wavefront variant (frame 40) are bit-identical, so the textured, triplanar
> and volume paths in the beauty kernels are reproducible.

Conditions: 1920×1080, 16 spp, `--adaptive 0 --denoiser none`, 60 frames (t = 0 to 2 s, both
volumes live, the plume covering roughly a quarter of the frame). Final binary, 4 rounds, lightest
load of the sessions. Round 4 was disturbed: its megakernel volumes-off run (473.0 ms) was slower
than its volumes-on run (409.9 ms), which is also the volumes-on minimum. Without round 4 the
megakernel overhead is +186 ms/frame by both statistics.

| Backend / scene | Volumes off (min / median) | Volumes on (min / median) | Overhead (min-based / paired median) |
|---|---|---|---|
| Megakernel, full scene (take + 18 maps + triplanar) | 270.6 / 381.0 ms | 409.9 / 478.2 ms | **+139 / +169 ms/frame** (+51% / +44%) |
| Wavefront, take-free variant | 145.4 / 170.3 ms | 273.2 / 334.5 ms | **+128 / +164 ms/frame** (+88% / +96%) |

Earlier sessions on intermediate builds, under heavier contention, measured +161 to +350 ms/frame
for the megakernel and +171 to +184 ms/frame for the wavefront. Those builds had the same volume
code except the order-independent compositing, which adds no tracking work. A fair summary is
**about +130 to +200 ms/frame at 1080p/16 spp for a quarter-frame plume plus a dust field**, roughly
+40 to +100% of the volume-free frame.

Breakdown and per-frame preparation:

- **Volume preparation** (`CFX_VOLUME_BENCH=1`, GPU time over 120 frames): **median 0.32 ms/frame**,
  mean 0.41, p95 0.83, max 1.63. This covers two f16 frame blits from the mmapped file into 3D
  textures (only when the frame pair changes; 48 blits in 120 film frames at speed 0.4), the
  128×120×74 puff bake every frame, and the 8³ majorant rebuild.
- **Volumetric shadows on surface shadow rays** were the largest single cost. Before this lane
  shipped, a profile with them disabled removed about half the overhead. The march now uses
  3-voxel jittered steps with a 24-step budget (it was 1.5 voxels and 48 steps). In an A/B at
  128 spp the two settings agree at 65.9 dB / SSIM 0.99991, and the new setting was faster in 2 of 3
  timing runs and tied in the third.
- **The rest** is the camera/bounce segment estimator. Each segment runs ratio and delta tracking
  over the majorant DDA. At the collision it adds sun/HDRI in-scatter, which costs one BVH
  visibility ray and a 40-step optical-depth march at depth 0 (20 steps deeper), plus a 16-step
  sky-fill up-march.
- **Memory**: two 128³ R16Float textures per `.cfxvol` grid (8 MB), plus the dust field's baked
  grid at `res`. The `.cfxvol` stays memory-mapped and is never copied on the CPU.
- **Setup**: renderer setup for the full scene was about 11 s, of which `hwrt_build` was 1.6 s. Most
  of the rest is loading the 18 maps, including one 2k set; texture decode was not timed on its own.

## Implementation map

| Area | Files |
|---|---|
| CFXV0001 loader | `runtime/volume.h`: header validation, `cfx_map` + `newBufferWithBytesNoCopy`, Y-up → Z-up grid map, ping-pong 3D textures, blits only on frame change. |
| Dust puffs | Parse, JSON tables and impulse sizing are in `runtime/volume.h`. `runtime/volume.metal` holds `cfx_volume_bake_puffs` (4-octave billow FBM, blast growth, rise, drift, decay) and `cfx_volume_majorant` (8³ cells with a 1-voxel apron over both frames). |
| Tracking | `runtime/volume_msl.h`: 3D-DDA over majorant cells, ratio plus delta tracking with roulette, jittered optical-depth march, two-lobe HG. |
| Path tracer | `runtime/optics_msl.h`: `volume_segment` and `volume_inscatter` (sunbeams via `optics_visibility`, 3 Wrenninge octaves, sky fill and ground bounce). Call sites: `optics_mega.h` (camera, bounce, shadow), `optics_nee.h` (sun NEE), `wavefront.metal` (`wf_intersect`, `wf_trace_shadow`). |
| Uniforms / binding | `runtime/volume_shared.h`; `OPT_VOLUME = 64`, buffers 20 and 21, textures 8 to 15; `runtime/optics.h`; `runtime/cleverfx_rt.m`. |
| Material maps | `runtime/material_maps.h`: JPEG/PNG loader, per-material table, `mesh_apply_material_maps`, used by `hwrt_accel.h`, `session.h` and `cfxtake_rt.h`. |
| Triplanar / tangents | `runtime/hwrt_mesh.metal` `mesh_surface`: `MESH_TRIPLANAR`, `MESH_OBJECT_SPACE`, whiteout normal blend, `texScale` in `MeshInfo.reserved`, on-the-fly UV tangents. |
| Take materials | `runtime/cfxtake_rt.h` parses `prims`, sets per-body `CfxTakeBody.userID` from `material_id` (out of range → entry 0), and builds per-body MeshInfo with object-space maps. `runtime/cfxtake.metal` writes the instance and motion userID per body. `hwrt_accel.h` hides every template. |
| DSL | `src/types/types.clvr` (`Volume`, `DustPuffs`, `DustPuff`, material map fields) and `src/scene/scene.clvr` (`volume`, `dustPuffs`, `dustPuff`, `mats`, `take(materials)`). `engine/src/scene/ir/ir.clvr` whitelists the renderer-owned statements. |
| Tools | `tools/gen_cfxvol_plume.c`, `tools/gen_material_take.py`, `tools/fetch_polyhaven.py`, `tools/lint.py`, `tools/ask.py`. |
| Diagnostics | `cleverfx-rt` prints `volumes: N (...) / frame blits / puff bakes`, the per-take `N-material table, bodies per material`, and, with `CFX_GPU_TIMER=1`, a `gpu_frame_ms` line. `CFX_VOLUME_BENCH=1` times volume preparation. |

## Known limits

- **OIDN guides do not see the volumes.** Albedo and normal guides come from the first surface, so
  dense dust is denoised from colour alone. At 16 spp the dust reads slightly soft; at 48 spp it is
  clean. A volume-aware guide pass, blending albedo and normal by (1 − T), is the next step if a
  shot shows blotches.
- **Multiple scattering is approximated.** It uses single in-scatter at the first collision plus 3
  Wrenninge octaves, not path-traced volume bounces. Dense plumes in the shadow of other dust come
  out somewhat darker than a brute-force reference would.
- **Volumes scatter only sun, HDRI and sky light.** Local lights are not in-scattered.
- **Shadow transmittance is a jittered ray march.** It is unbiased only in the limit of step size.
  Camera rays use unbiased ratio and delta tracking.
- **Takes are megakernel-only.** That was already the case before this lane.
- **Analytic primitives ignore texture maps.** Use `heightfield`, `triMesh` or a `.cgeo` for
  textured terrain.
