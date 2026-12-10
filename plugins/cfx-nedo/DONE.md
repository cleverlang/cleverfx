# cfx-nedo — lane 9 report

NeDO (Neural Deformable Optimizer, Zhou, Zhou, Cao, Macklin, Chen 2026; github.com/zhojyu/nedo
commit 50b39c7, Apache-2.0) ported to CleverFX as a `kind = "sim"` plugin. The network, the
energies and the DAT collision step run as CleverLang kernels compiled to Metal on Apple M5 Max.
No PyTorch, CUDA or Warp runs at simulation time; PyTorch and Warp (CPU) run only inside the
parity tests, from a separate upstream checkout.

All numbers below were measured on Apple M5 Max on 2026-12-10.

## Gates

| Gate | Result |
|---|---|
| f16 weights match the PyTorch `MeanGraphBlock` forward < 1e-3 | **met relative to peak**: 5.9e-4 of the block's peak; the absolute error, 5.0e-3 on a peak of 8.5, is above 1e-3. f16 file on Metal vs f32 checkpoint in PyTorch: this is the f16 quantization itself. Implementation error with the same f16 weights is 4.8e-6 |
| f32 weights match < 1e-5 | **met**: block max abs 4.5e-6, all stages max abs ≤ 5.2e-6 (f32 file on Metal vs f32 PyTorch); the f16 file vs PyTorch with the same dequantized weights: 4.8e-6 |
| zero penetrations, cloth over colliders (showcase) | **met for colliders**: 0 of 180 frames have any vertex, edge midpoint or triangle centroid inside the exact analytic pedestal, orb or floor (min clearance 1.4 mm). **Cloth vs jelly** (separate groups, not coupled by the solver): 0 edge-triangle crossings in all 180 frames. **Self-contact**: 0 intersections among the pairs DAT tests; 172 of 180 frames have 1-ring "local folds" (max 43 edge-triangle crossings in one frame) between primitives that share a vertex ring, which upstream's DAT filters out the same way (see below) |
| energy decreases monotonically per NeDO iteration | **not met as written, and upstream does not meet it either.** NeDO is a learned optimizer with no line search or reject step (upstream `Solver.accept` takes every proposal). In the showcase, 662 of 26,850 cloth iterations (2.5%, worst +10.8%) and 105 of 26,850 jelly iterations (0.4%, worst +1.7%) raise the energy; in the parity scenes Metal and upstream raise it about equally often (table below). **What does hold: in every time step the accepted iterate has lower energy than the initial candidate**: 0 of 1,790 cloth steps, 0 of 1,790 jelly steps and 0 of 950 benchmark steps end above their start. All 15 iterations of a step run in one command buffer against one contact set, so these increases are real ascents of a fixed energy, not artefacts of contact refreshes |
| render with AgX + film grade | **AgX not available**: the renderer tonemaps with ACES (Narkowicz) plus the film grade (`--grade film`). AgX would be a renderer change |
| solver matches upstream | **met**: `tests/test_solver_parity.py` PASS (below) |

## Architecture parity

Network (`src/gpu/network.clvr`, `tests/test_network_parity.py`, 483-vertex grid with pins and
gradients spanning six decades so the last tile is partial):

- width 96, depth 1 (one `MeanGraphBlock`), 113,574 parameters, read from
  `weights/nedo_weights_v1.f16bin`. Format NEDOW001: a 64-byte header, a per-layer offset table
  and data SHA-256 380ad8be…. File SHA-256 45f924a2… is pinned in `cleverfx-plugin.toml` and
  checked before every bake. Converted from `checkpoints/2026-12-05.pt` (SHA-256 2be06733…) by
  `tools/convert_weights.py`. Upstream has since published `2026-12-08.pt`; it is not used here.
- Every stage is compared: input encoder h0, norm1, block, normalized hidden state, direction
  head, controller, per-axis log scale, history log scale and the final update. Max abs error
  vs PyTorch: f16 file ≤ 4.8e-6, f32 file ≤ 5.2e-6, f16 file vs f32 checkpoint 5.3e-3 (the f16
  quantization itself).

Solver (`tests/test_solver_parity.py`, Metal vs upstream `Solver` on CPU, 20 steps of 15
iterations, same start state; DAT and cloth self-contact are off because upstream's detector
needs Triton):

| scene | dtype | max \|dx\| vs upstream | step-1 energy rel err (it. 0–3) | iterations raising energy, Metal / upstream | mean energy descent per step, Metal / upstream |
|---|---|---|---|---|---|
| pinned sheet (stretch, bend, gravity, pins) | f32 | 2.98e-5 m | 1.5e-7 | 3 / 2 of 300 | 0.0005% / 0.0005% |
| | f16 | 1.97e-5 m | 5.8e-7 | 2 / 2 | 0.0005% / 0.0005% |
| sheet thrown on the floor (+ contact, friction) | f32 | 8.46e-5 m | 4.8e-6 | 93 / 97 | 8.42% / 8.54% |
| | f16 | 1.99e-4 m | 5.8e-4 | 95 / 97 | 8.73% / 8.54% |
| tet ball on the floor (Stable Neo-Hookean) | f32 | 8.30e-5 m | 5.6e-7 | 11 / 22 | 0.471% / 0.472% |
| | f16 | 9.62e-5 m | 5.4e-6 | 18 / 22 | 0.471% / 0.472% |

The gate is max |dx| ≤ 1e-4 m and step-1 energy ≤ 1e-4 relative (f32). In the floor scene,
later iterations amplify rounding through stiff contact (max energy rel err 0.68). Upstream
shows the same jumps, so this is reported and not gated. The kernels follow upstream
term by term:
- prepare: body planes at t+dt, adaptive initialization, up to 8 DAT projection rounds with
  re-detection;
- iterate: gradient, network, proposal, pins, DAT truncation, history, log scale clamped to
  log(0.5·γ·qr);
- finish: v = (x − x₀)/dt.

Contact detection (vertex-triangle and edge-edge, 1-ring filter, rest exclusions for tets) runs
on the CPU with a hashed grid.

## Timings (M5 Max)

`tools/bench.py --frames 20` runs 30 fps, 10 substeps, 15 iterations per step, DAT on, with
nothing else running on the GPU. It writes `out/bench.json`.

| scene | ms/step (wall) | of which GPU | of which CPU detection | ms/frame |
|---|---|---|---|---|
| sheet 32×32 (1.0k verts) over a sphere | 12.7 | 4.1 | 1.6 | 128 |
| sheet 56×56 (3.1k verts) | 20.4 | 6.7 | 6.8 | 207 |
| 3 sheets 56×56 (9.4k verts, up to ~730k contact pairs) | 135.6 | 26.0 | 83.7 | 1,367 |
| sheet 100×100 (10k verts) | 103.2 | 39.4 | 42.1 | 1,042 |
| soft ball (1.3k verts, 6k tets) | 17.0 | 6.9 | 2.3 | 171 |

Showcase bake (7,250 cloth vertices in three layers + a 1,331-vertex / 6,000-tet jelly ball, 180
frames): the final bake took 110 s = **617 ms/frame**. Per step: cloth 52.8 ms (GPU 26.8, CPU
detection 20.0, pair upload 3.5), jelly 8.2 ms.

Run-to-run wall time varies by about 1.5×: the same cloth simulation took 167 s (935 ms/frame,
cloth 79.3 ms/step) in an earlier run. Most of the spread is in the CPU detection and its
allocations. The results themselves are deterministic: repeated bakes give byte-identical
caches.

GPU time per step (15 iterations) is 4–40 ms. Above ~3k vertices with layered contact, CPU
detection and pair upload dominate, which makes GPU detection the next speed-up.

Rendering the showcase at 1920×1080, 64 spp (adaptive, 57.2 average), HW-RT + OIDN + film grade:
2.45 s/frame, 441 s for 180 frames (an earlier framing rendered at 1.57 s/frame). Deform
playback costs 1.4 ms CPU per frame (interpolation and normals for 36.7k vertices), 0.16 ms GPU
skinning and a 3.3 ms median BLAS rebuild.

## Integration

- **Scene DSL** (`src/plugin.clvr`): `nedoSim`, `nedoCollider`, `nedoCloth`, `nedoSheet`,
  `nedoSoftBody`, `nedoBake`. The scene emits `#@cleverfx-sim nedo <id> {spec}` plus a mesh
  `@cleverfx-sim/<id>/<body>.cfxdeform?deform=1` per body and per non-floor collider.
- **Bake hook** (`tools/scene_input.py` `prepare_sims`):
  - finds the plugin by its `[cleverfx.plugin]` table and verifies the weights' SHA-256;
  - rebuilds the baker when it is missing or older than its sources;
  - bakes into `out/sim-cache/nedo/<id>-<key>` and rewrites the mesh paths. The key hashes
    spec, baker, metallib and weights, so unchanged simulations bake once.

  `tools/lint.py` accepts these meshes before they are baked.
- **Playback** (`runtime/deform_cache.h`, `runtime/skinning.h`, `runtime/hwrt_mesh.h`): a
  CFXD0001 cache becomes a skinning rig with one identity palette entry. Each frame the CPU
  interpolates positions at film time and recomputes area-weighted normals and UV tangents into
  a per-slot input buffer; the existing skin kernel and BLAS rebuild (or refit with `?rebuild=0`)
  follow. Path tracing, shadows, reflections and OIDN therefore see the simulated surface. The
  skinning oracle (`tools/test_skinning.py`, against Blender) still passes after the change
  (worst 1.39e-5 m).
- **Collider margin**: contact acts on vertices only, as upstream, so a flat triangle draped over
  a curved collider sags L²/(8R)–L²/(6R) below its corners. Without a fix, the first showcase
  bake had centroids up to 3.7 mm inside a 3 cm pedestal rounding. The baker now inflates each
  curved collider by (1.1·L_max)²/(6R) per group (pedestal 2.3 mm, orb 1.0 mm); floors get
  none. The audit still measures against the exact, uninflated shape, and the rendered
  collider mesh is 1 mm inside it.

## Visual QA (1080p keyframes 0, 8, 15, 30, 45, 75, 100, 130, 160, 179)

- Three distinct layers (crimson 1.1 m, gold 0.86 m, ivory 0.62 m) fall, settle over the glass
  orb and brass pedestal, and fold on the floor. When the pedestal turns 270° (2.3–4.8 s),
  friction winds the crimson layer into folds that stay through the end. No cloth shows through
  the orb, pedestal or floor in any keyframe, and no layer shows through another; the local
  folds are not visible at this scale.
- The jelly ball (SSS clay) drops 23 cm beside the drape, squashes about 16% at impact (frame 8)
  and wobbles in place. Cloth and jelly are separate groups that the solver does not couple, so
  the ball starts 1.1 m from the centre with no sideways velocity. An earlier take launched it
  sideways: it rolled into the drape and cloth passed through it in frames 104–140, which the
  cross-group audit (`crossGroupIntersections` in `stats.json`) now catches.
- Consecutive frames during the fall (6, 8, 10, 12) and the twist (60, 61, 62) were checked
  as well as the keyframes, and show no popping. The cache is sampled at the render's own
  30 fps, so no interpolation happens between cache frames.

## Deviations and known gaps

1. **Sheen**: CleverFX has no sheen lobe. The silks are coated plastic, which is not sheen. Real
   fabric sheen needs a renderer material (another lane), not a plugin change.
2. **Motion blur on deforming meshes**: CleverFX's motion blur covers instance (TLAS) motion
   only. Deform caches, and the colliders replayed as caches, render without blur. A fix needs
   per-vertex previous positions in the BLAS (Metal motion keyframes).
3. **Manifest location**: the CleverLang compiler rejects unknown tables in `clever.toml`, so
   the `[cleverfx.plugin]` table lives in the sidecar `cleverfx-plugin.toml`; `clever.toml`
   stays a plain package manifest. `prepare_sims` also accepts the table in `clever.toml` for a
   compiler that allows it. The v3 contract does not specify plugin manifests.
4. **Monotone energy**: see Gates. A safeguard such as rejecting ascents or adding a line search
   would break solver parity, so it is not on by default and has not been implemented.
5. **Local folds**: crossings between 1-ring-adjacent primitives are not tested by DAT
   (upstream's filter rings), so they are reported separately and not as "zero
   self-intersections".
6. **Command-buffer batching**: all 15 iterations of a step go in one command buffer. A DAT
   refresh requested mid-step is served at the next step (about 2% of steps), plus a proactive
   re-detection when any vertex has used half its DAT ball. Upstream re-detects after the
   iteration. Positions stay inside the DAT ball in between, so this is conservative.
7. **Cloth vs soft body**: groups do not interact. Upstream's sphere and squishy-ball scenes are
   separate solvers too. The baker audits every pair of groups for edge-triangle crossings, so
   a scene that lets them meet fails visibly.
8. **Contact tuning in the showcase**: the jelly drops at about 2.2 m/s, faster than upstream's
   squishy-ball scene. With upstream's default contact band (2 mm, k 1000) it sinks up to
   1.5 cm into the floor, so the showcase uses an 8 mm band and k 2e4 (`contactRadius` and
   `contactStiffness` in the DSL); the cloth uses 3 mm.
9. **Shared preset bug, found but not fixed**: `Scene.softbox` builds v = u × n, so u × v faces
   *away* from `aim`. That is the emitting side of a `oneside` rect: the engine stores the
   light normal as u × v and culls points behind it.
   - A/B test: a sphere lit only by one default (`oneside = true`) `Softbox` in a black sky
     renders black (mean pixel 0.0); with `oneside = false` its lit centre reaches 210/255.
   - So every one-sided `Softbox`, including the three in `threePointRig`, sends no light
     towards its target. Scenes using them are lit only by their other emitters.

   The showcase uses its own `aimedLight`. Fixing the preset would relight every existing
   example, so it is left for the lane that owns the presets.

## Reproduce

```sh
export OIDN_LIB=/Applications/Blender.app/Contents/Resources/lib/libOpenImageDenoise.dylib
plugins/cfx-nedo/build.sh
./cleverfx render examples/nedo_cloth_showcase --w 1920 --h 1080 --spp 64 --grade film --out out/nedo_cloth_showcase.mp4
python3 plugins/cfx-nedo/tools/bench.py --json plugins/cfx-nedo/out/bench.json
python -I plugins/cfx-nedo/tests/test_network_parity.py --upstream <nedo> --checkpoint <nedo>/checkpoints/2026-12-05.pt
python -I plugins/cfx-nedo/tests/test_solver_parity.py  --upstream <nedo> --checkpoint <nedo>/checkpoints/2026-12-05.pt --json plugins/cfx-nedo/out/solver_parity.json
```

The parity tests need a venv with torch, warp-lang, numpy, trimesh and scipy. Renders, caches
and benchmark output live under the gitignored `out/` directories.
