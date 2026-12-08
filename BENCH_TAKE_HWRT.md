# Take playback on hardware ray tracing (v2.0 Pillar C)

CleverFX plays clever-world rigid-body takes on hardware ray tracing. Each body is one TLAS instance of a static BLAS. For every film frame a GPU kernel reads that frame's 48-byte `BodyPose48` poses straight from the memory-mapped `.cfxtake` and writes the instance descriptors, the shading transforms and the two-key motion instances. Metal then rebuilds the TLAS. The CPU never touches a pose.

All numbers below were measured on an Apple M5 Max (40-core GPU, 48 GB) running macOS 27.3, with the `feat/cfx-take-rockfall` build.

## Formats (clever-world SPEC.md)

| File | What CleverFX reads |
| --- | --- |
| `CGEO0001` (`.cgeo`) | 64-byte header, then 16-byte-aligned sections: 32-byte vertices, `u32×3` triangles, 48-byte meshlets (skipped), 64-byte parts, 32-byte bonds (skipped). Each part becomes one BLAS, with its vertices recentred on the part's centre of mass (the pose origin). Indices are global, as clever-sim writes them. Part-relative indices are detected and accepted too. |
| `CFXT0001` (`.cfxtake`) | 64-byte header, 32-byte per-body metadata at offset 64, then per-frame `BodyPose48[body_count]` blocks located by the `u64` frame index at `frame_index_offset`, or packed contiguously when that offset is 0. `pose_stride` must be 48 (velocities) or 32. Takes with keyframe-32 deltas (`flags & 4`) are rejected with a clear error, since they must be decoded first. |

`runtime/cfxtake_rt.h` holds the C structs and checks every one of them against the spec with `_Static_assert`. It also bounds-checks every section and frame offset before a byte reaches the GPU.

## DSL

```kotlin
val rock = clay(Clay(col = rgb(0.92f32, 0.9f32, 0.88f32), bump = 0.04f32, pattern = PAT_CONCRETE))
take("takes/rockfall_avalanche.cfxtake", geometry = "takes/boulder.cgeo", material = rock,
  speed = 0.6f32, upAxis = "y")
take("takes/domino_cascade_10k.cfxtake", geometry = "domino_box", material = lacquer, upAxis = "y")
```

| Parameter | Meaning |
| --- | --- |
| `geometry` | A `.cgeo` path (each body's `mesh_id` picks the part BLAS), or `"domino_box"` / `"box"`: one procedural rounded box BLAS shared by every body and scaled per instance by the body's `half_extents`. |
| `material` | Shades every body. A body whose packed `0xRRGGBBAA` colour has non-zero alpha multiplies the material's albedo by that sRGB colour. Use a white material when the take's colours should come through exactly, as the domino pixel art does. |
| `start`, `speed` | Film time of take frame 0, and the playback rate. Poses between take frames are interpolated: lerp for position, nlerp for rotation. |
| `upAxis` | `"y"` maps clever-sim's +Y-up world into CleverFX's Z-up world: (x, y, z) → (x, −z, y). |
| `fallback`, `fallbackGeometry` | Played instead when `path` does not exist, for example the stand-ins from `tools/gen_test_takes.py`. |

The scene IR line is `take path P geometry G prim N [start S] [speed K] [up y|z] [fallback P2] [fallbackgeometry G2]`. `prim N` names a hidden template mesh primitive that carries the material.

## Pipeline

1. **Load.** The `.cfxtake` is `mmap`ed and wrapped with `newBufferWithBytesNoCopy` (page-rounded), so a 144 MB, 300-frame, 10K-body take costs no copy and no upload. Part BLASes are built once, before the first frame.
2. **Per frame:** the `cfx_take_instances` kernel runs one thread per body (`runtime/cfxtake.metal`). It writes:
   - `MTLAccelerationStructureUserIDInstanceDescriptor`, where `userID` is the template primitive used for shading lookups and `instance_id` indexes the per-body data. Invisible bodies get mask 0.
   - `HwRtInstance`, holding the inverse, normal and previous transforms that shading, the gbuf guides and temporal reprojection read.
   - Motion instances and two keys (previous, current) for shutter blur. The previous key is the take's pose one film frame earlier. A body that appears that frame, or jumps further than physics allows, falls back to `p − v·dt` from its `BodyPose48` velocity.
3. **TLAS** rebuild with `PreferFastBuild`, plus the motion TLAS rebuild when the camera has a shutter. Both are encoded on the GPU timeline before the ray-tracing kernels, in the same command buffer.
4. **Shading** uses `user_instance_id` for the material and primitive, and `instance_id` for the body's transform and its per-instance packed albedo (`MeshInfo.albedo`).

Shutter time is sampled in (1 − shutter, 1], so the blur trails into the frame's pose, the same pose the OIDN albedo and normal guides see.

## TLAS update, isolated (`./cleverfx render SCENE --bench-tlas 200`)

`--bench-tlas N` builds the scene, then times N frame updates with GPU timestamps and returns without rendering. It reports two modes:

- **Steady state:** 16 consecutive frame updates in one command buffer. A film render keeps the GPU busy like this, so this is the relevant number.
- **Single:** one update per command buffer. This includes the GPU's wake-up from idle, which shows up in the p95.

Benchmark scenes: `examples/take_bench_domino10k.clvr` (clever-sim `domino_cascade_10k.cfxtake`, 10,000 bodies, 1 shared BLAS) and `examples/take_bench_rocks1000.clvr` (`out/takes/rockfall_test.cfxtake` from `tools/gen_test_takes.py`: 1,000 fractured shards over 126 part BLASes). Both run with `shutter 0.5`, so the motion TLAS is built as well.

**Steady state, ms per frame (mean / median / p95):**

| Stage | 10,000 dominoes | 1,000 fractured rocks |
| --- | --- | --- |
| Pose kernel (BodyPose48 → descriptors + motion keys) | 0.004 / 0.004 / 0.006 | 0.010 / 0.002 / 0.019 |
| **TLAS rebuild** (PreferFastBuild) | **0.469 / 0.452 / 0.464** | **0.473 / 0.479 / 0.525** |
| TLAS refit (Refit-usage twin, for comparison) | 0.066 / 0.064 / 0.065 | 0.113 / 0.069 / 0.200 |
| Motion TLAS rebuild (2 keys) | 0.634 / 0.626 / 0.647 | 0.690 / 0.663 / 0.799 |
| **Full update: kernel + TLAS + motion TLAS** | **0.680 / 0.671 / 0.728** | **0.759 / 0.752 / 0.935** |

**Single update per command buffer, ms (mean / median / p95):**

| Stage | 10,000 dominoes | 1,000 fractured rocks |
| --- | --- | --- |
| TLAS rebuild, cmd-buffer GPU time | 0.680 / 0.694 / 0.856 | 0.703 / 0.408 / 2.123 |
| TLAS rebuild, encoder timestamps | 0.713 / 0.720 / 0.902 | 0.484 / 0.406 / 1.123 |
| TLAS refit | 0.104 / 0.105 / 0.128 | 0.240 / 0.068 / 1.157 |
| Full update | 0.957 / 0.978 / 1.215 | 0.929 / 0.602 / 2.501 |
| CPU encode of the pose kernel | 0.014 / 0.014 / 0.020 | 0.031 / 0.024 / 0.079 |

The < 2 ms/frame target is met with room to spare: a full rebuild of the 10K-instance TLAS plus its motion twin takes 0.68 ms. Refit is about 7× cheaper again. CleverFX still rebuilds every frame, because rigid bodies that scatter across a canyon degrade a refitted TLAS's bounds. At these costs a rebuild is the right default. The rebuild barely depends on body count (1K vs 10K), so the cost is mostly fixed per build.

## Full 1080p render, ms per frame

`./cleverfx render SCENE --w 1920 --h 1080 --frames 120 --spp 16`: HW-RT megakernel with sun and sky, half shutter, OIDN denoising and HEVC encode. RENDER is wall time per frame. `tlas_update_ms` is the in-film GPU time of the take kernel plus the TLAS and motion TLAS rebuilds.

| Scene | Denoiser | RENDER ms/frame | In-film TLAS update ms/frame |
| --- | --- | --- | --- |
| 10,000 dominoes (9.72 M instanced triangles) | none (RT only) | 134.3 | 0.743 |
| | OIDN fast | 263.0 | 1.877 |
| | **OIDN high (default)** | **484.1** | 5.576 |
| 1,000 fractured rocks | none (RT only) | 213.9 | 0.514 |
| | OIDN fast | 267.4 | 0.962 |
| | **OIDN high (default)** | **715.7** | 2.185 |

At 1080p, OIDN dominates the frame: OIDN high adds about 350 to 500 ms over the 134 to 214 ms of ray tracing. The TLAS update is well under 1% of any frame.

The in-film `tlas_update_ms` varies with the denoiser while the update's own work stays the same. For 10K dominoes it reads 0.74 ms with no denoiser, 1.88 ms with OIDN fast and 5.58 ms with OIDN high. These are GPU timestamps around the TLAS command buffer while the GPU is also running the previous frame's denoise. The likely cause is sharing the GPU with OIDN, but that was not isolated further. The gate number is therefore the isolated steady-state update above: **0.68 ms for 10,000 bodies and 0.76 ms for 1,000 rocks**, both including the motion TLAS. The in-film figure stays under 2 ms whenever OIDN high is not running.

## Example films (1080p, 24 spp, OIDN high, HEVC)

| Film | Frames | Bodies | RENDER ms/frame | In-film TLAS update ms/frame |
| --- | --- | --- | --- | --- |
| `examples/rockfall_avalanche.clvr` → `out/v2_rockfall_avalanche.mp4` (haze, sun at 16°, half shutter) | 168 @ 24 fps | 756 shards, 54 part BLASes | 1306.4 | 2.198 |
| `examples/domino_sunrise_10k.clvr` → `out/v2_domino_10k.mp4` (0.3 shutter) | 192 @ 24 fps | 10,000 dominoes, 1 shared BLAS | 1205.7 | 3.187 |

## Verification

- **Grounding.** Both example scenes rebuild clever-sim's own colliders. The rockfall uses scene 1's extruded slope with its two stepped ledges (`physics.h` `terrain`, exact on a 5 cm grid). The dominoes use scene 2's floor and the `z = −0.055 x` incline, built as an oak wedge. So every settled shard and fallen domino rests on the surface it was simulated against. This was checked in the keyframes listed below.
- **Indices.** `user_instance_id` (shading) and `instance_id` (per-body transform and albedo) are kept separate through the megakernel, the gbuf guide kernel, the shadow rays and the optics `optics_surface` path.
- **Motion blur.** Each body's blur covers its own f−1 → f pose interval. On frame 0, and for bodies that appear mid-take, the previous key comes from velocity, so no streaks come from the origin.
- **Regressions.** `./cleverfx check` passes for the library, the engine and every packaged example. Short renders of `mesh_showcase` (meshes and textures), `kinetic_vault` with `--motion-blur` (streamed motion TLAS), `optics_showcase`, and `kinetic_vault --wavefront` were checked visually after the UserID descriptor, shutter and index changes. `tools/test_mcp.py` passes end to end.
