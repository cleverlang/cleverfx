# GPU skeletal skinning, facial blendshapes and BLAS refit

Apple-silicon GPU (shared machine; other sessions were running). The GPU times come from counter sample
buffers placed at encoder boundaries. Each figure is the median / min / p90 over every frame of a run.

## Per-frame cost: the confession-room character

The character is 166,904 vertices and 331,738 triangles in 24 primitives. It has:
- 22 joints, which make a 23-matrix palette (1,472 B, under the 8 KB budget);
- 10 morph targets, stored as 56,122 sparse morph deltas;
- 13 lipsync curves.

The runs were 640×360 at 4 spp, 200 frames each, three rounds per mode, with the order interleaved.

| Mode | GPU `skin_deform` (morph + 4-bone LBS + cofactor normals) | GPU acceleration structure | CPU pose |
| --- | --- | --- | --- |
| **Refit** (default) | 0.053 / 0.046 / 0.055 ms | **0.427–0.445 / 0.408 / 0.46–0.48 ms** | 0.004 ms |
| Full rebuild (`CLEVERFX_SKIN_REBUILD=1`) | 0.052 / 0.046 / 0.055 ms | 2.585–2.608 / 2.340 / 2.70–2.74 ms | 0.004 ms |

On whole-frame throughput, refit runs at 150.4–151.3 FPS against 114.4–116.3 FPS for rebuild.

- **Refit is about 6× cheaper than rebuilding the BLAS.**
- **The brief's under-0.3 ms refit target is missed for this 332k-triangle character: the median is 0.43 ms.** The 400-vertex test rig refits in about 0.27 ms, so a large part of the cost is fixed per-encoder overhead. Skinning itself is about 0.05 ms.
- **In the 1080p, 48-spp production render**, with the GPU saturated by path tracing, the same work measured as follows over 408 frames:
  - skin: median 0.188 ms, p90 0.242 ms;
  - refit: median 1.41 ms, p90 2.32 ms.

  The difference is queueing behind the trace work, not more work.
- **TLAS update:** 0.34–0.40 ms per frame, as before.

## How it works

1. **Load.** The GLB is loaded once. The loader hook in `runtime/mesh_loader.h` builds a 96-byte `SkinVertexIn` per vertex. That struct holds:
   - the bind position, normal and tangent;
   - the JOINTS_0 indices (u8 or u16), offset into a palette shared across skins;
   - normalized WEIGHTS_0;
   - a range of sparse `(slot, dp, dn)` morph deltas.

   Vertices with no weights fall back to their node's rigid slot.
2. **Pose on the CPU.** `skin_pose` samples the clip:
   - binary search over the keys;
   - slerp for rotations, plus STEP and CUBICSPLINE interpolation;
   - translation, rotation, scale and weights channels.

   It adds the lipsync curves: morph weights, plus head pitch, yaw and roll applied about the joint. It then writes the palette, `axes · G(joint) · IBM`, and the morph weights into a per-slot buffer. Two slots give double buffering.
3. **GPU (`runtime/skinning.metal`).** The kernel applies the morph deltas, blends four palette matrices, and transforms:
   - positions by the blend;
   - normals by its cofactor;
   - tangents by the blend, re-orthogonalized.

   It writes into the shared `MeshVert` buffer, which shading reads.
4. **BLAS.** The BLAS geometry points at that same buffer (stride 48), so one GPU write feeds both shading and the BLAS update. The update uses the classic Metal `refitAccelerationStructure` in place on the same command buffer, not the Metal 4 command objects. The BLAS is first built from the frame-0 pose, with `MTLAccelerationStructureUsageRefit`. The TLAS is updated afterwards as before.

## Correctness

- **Against an independent oracle.** `tools/test_skinning.py` imports the same .glb with Blender 5.3's glTF importer, plays the same clip to the same time, and matches vertices by bind position.

  | Asset | Times (s) | Vertices matched | Worst error | p99 |
  | --- | --- | --- | --- | --- |
  | Two-bone test rig (with a weights channel animating a morph) | 0 / 0.37 / 0.8 | 400 of 400 | 1.4e-5 m | — |
  | Confession-room character | 3.0 / 7.1 / 12.9 | 166,903 of 166,904 | 7.5e-6 m | ≤ 5e-7 m |

  On the character, one vertex falls between the 10 µm matching bins.
- **Bind pose.** At the test rig's frame 0 (identity pose, zero morph weight), the error against Blender is 3e-23 m.
- **glTF structure.** `tools/check_gltf.py` checks the spec rules this pipeline depends on:
  - the GLB container;
  - buffer and accessor bounds and alignment;
  - sparse accessors;
  - JOINTS_0 / WEIGHTS_0 types and sums;
  - inverse-bind matrices;
  - the node forest;
  - morph-target consistency;
  - animation inputs and outputs, including unit quaternions.

  It reports 0 errors and 0 warnings on both assets. **The official Khronos glTF-Validator was not run**: installing it from npm was not permitted in this session. Running it is the remaining step before calling the asset "validator-clean".
- **Non-character parity with v1.1.0.** A pristine v1.1.0 was built with `git archive` and both builds rendered 3 frames (320×180, 8 spp, no denoiser or grade). Frame 2 is **byte-identical** for:
  - `cleverfx_studio`;
  - `kinetic_vault`;
  - `mesh_showcase` (OBJ plus a textured GLB);
  - `optics_showcase`;
  - `waterpark_pov_v2`.

  `geo_selftest` is not a renderable scene and fails the same way in both builds.

## Lipsync and A/V

- **`tools/lipsync.py`** is pure Python, with no dependencies.
  - **Analysis.** It uses 32 ms windows with RMS in dB normalized to the clip's speech level, and Goertzel band energies for F1, rounded F2, spread F2 and sibilance.
  - **Mouth curves.** It drives `jawOpen`, `mouthFunnel`, `mouthPucker`, `mouthStretchL/R` and `mouthSmileL/R`, smoothed with separate attack and release.
  - **Brows and head.** Onset-driven nods with `browInnerUp`, and a slow yaw and roll.
  - **Blinks.** Every 2.6–4.4 s with jitter, plus a blink after long pauses.
- **The speech track** (16.54 s) has a 0.6 s silent lead-in, during which `jawOpen` is exactly 0. It gave 80% voiced frames, 5 blinks and 12 nods.
- **The final mp4** has 17.000 s of HEVC and 16.981 s of AAC (padded, not truncated). That is within one 24 fps frame.

## Files

- **Runtime:** `runtime/skinning.h`, `runtime/skinning.metal`, and the hooks in `mesh_loader.h`, `hwrt_mesh.h`, `hwrt_accel.h` and `cleverfx_rt.m`.
- **Authoring:** the `character()` DSL in `src/scene/scene.clvr`; `tools/scene_input.py` resolves the audio and runs the lipsync; the CLI's `mux_audio`; `tools/lint.py`.
- **Tools:**
  - `tools/gltf_writer.py`;
  - `tools/gen_test_rig.py`;
  - `tools/gen_rigged_character.py`;
  - `tools/lipsync.py`;
  - `tools/check_gltf.py`;
  - `tools/blender_oracle.py`;
  - `tools/test_skinning.py`.
