# cfx-nedo — NeDO cloth and soft bodies for CleverFX

A CleverFX v3 simulation plugin (`kind = "sim"`) that runs NeDO, the Neural Deformable
Optimizer (Zhou, Zhou, Cao, Macklin, Chen, 2026; https://github.com/zhojyu/nedo, Apache-2.0),
on Apple Silicon. The learned optimizer, the energies and the Divide-and-Truncate collision
step are CleverLang GPU kernels compiled to Metal; a small Objective-C host drives them. No
PyTorch, CUDA or Warp runs at simulation time. See `NOTICE` for attribution and `DONE.md` for
parity checks, timings and known gaps.

## Use it from a scene

```kotlin
import cfx_nedo.*

var sim = nedoSim("drape", frames = 180u32, fps = 30u32, substeps = 10u32)
nedoCollider(sim, NedoCollider(name = "floor", kind = "floor"))
nedoCollider(sim, NedoCollider(name = "orb", kind = "sphere", radius = 0.2f32, pos = v3(0f32, 0f32, 0.2f32),
                               spin = 360f32, moveStart = 2f32, moveEnd = 4f32), mat = glassMat)
nedoCloth(sim, NedoCloth(name = "silk"))                       // opens a cloth group (material, solver)
nedoSheet(sim, NedoSheet(name = "sheet", size = 1.0f32, res = 56u32, center = v3(0f32, 0f32, 0.6f32)), mat = silkMat)
nedoSoftBody(sim, NedoSoftBody(name = "jelly", radius = 0.12f32, center = v3(0.8f32, 0f32, 0.4f32)), mat = jellyMat)
nedoBake(sim)
```

The scene's package depends on `cfx_nedo = { path = "../../plugins/cfx-nedo" }`. Each body
becomes a mesh `@cleverfx-sim/<sim>/<body>.cfxdeform?deform=1`. Colliders are kinds
`floor`, `sphere`, `box` (rounded), `torus` and `capsule`, posed with `pos`/`rot` and
optionally moved to `posEnd`/`rotEnd` and spun `spin` degrees about +Z between `moveStart`
and `moveEnd` (quintic ease, as upstream's sphere scene). Non-floor colliders are also
emitted as rigid meshes (pass `mat`).

`./cleverfx render <scene>` bakes before it renders: `tools/scene_input.py` (`prepare_sims`)
reads `cleverfx-plugin.toml`, checks the weights against their pinned SHA-256, builds the
baker if it is missing or older than its sources, and runs `out/nedo_sim sim spec.json dir`
into `out/sim-cache/nedo/<sim>-<key>/` (key: spec, baker, metallib and weights hashes, so an
unchanged simulation is baked once). The renderer plays the caches back through the character
path: per frame the CPU interpolates positions and recomputes normals and tangents, the
skinning kernel writes them, and the BLAS is rebuilt (`?rebuild=0` refits instead).

## Files

| Path | What |
|---|---|
| `src/plugin.clvr` | the scene DSL (`nedoSim`, `nedoCollider`, `nedoCloth`, `nedoSheet`, `nedoSoftBody`, `nedoBake`) |
| `src/gpu/network.clvr` | NeDO network: per-vertex features, encoder, MeanGraphBlock, decoder, scale head |
| `src/gpu/energy.clvr` | inertia, membrane stretching (tri_ke, tri_ka) and dihedral bending, Stable Neo-Hookean tets, pins, gravity, body/cloth contact and friction, energy reductions |
| `src/gpu/collision.clvr` | proposal update, DAT separating planes and truncation, history |
| `host/nedo_model.h` | sheets and tet balls, rest shapes, CSR adjacency |
| `host/nedo_detect.h` | CPU contact detection (hashed grid, vertex-triangle and edge-edge) |
| `host/nedo_solver.h` | the time step (prepare, iterations, finish), colliders and their margin |
| `host/nedo_check.h` | penetration audit (colliders; self-intersections, split into DAT-tested pairs and 1-ring local folds) |
| `host/nedo_scene.h`, `host/nedo_sim.m` | the baker: spec JSON in, CFXD0001 caches + `stats.json` out |
| `tools/convert_weights.py` | `checkpoints/*.pt` → `weights/nedo_weights_v1.f16bin` (64-byte header, layer table, SHA-256) |
| `tools/bench.py` | ms per step and per frame for growing scenes |
| `tests/test_network_parity.py` | Metal network vs PyTorch `MeanGraphBlock` forward |
| `tests/test_solver_parity.py` | Metal time step vs upstream `Solver`, positions and energy per iteration |

Build: `./build.sh` (needs the CleverLang stages compiler; `CLEVER_STAGES_BIN` overrides its path).
