# DONE: CleverFX v2.0 release integration (`feat/cfx-v2-release`)

`feat/cfx-v2-release` starts at `v1.1.0` (`73dfdc6`) and has four `--no-ff` merges, each built and tested before the next, plus two integration commits. The final head is `bc3d3e7` plus this report's commit. Nothing was pushed.

| Merge | Branch tip | What it brings | Report |
| --- | --- | --- | --- |
| `d4aef85` | `feat/cfx-session-final` `ee9d1c9` | Pillar A: warm session daemon, `--profile fast\|final\|path`, `cleverfx ask`, `fastpng.h`, MCP v2 | [Pillar A](docs/v2/DONE_PILLAR_A_SESSION.md) |
| `39e7abc` | `feat/cfx-optics-2d` `ba6a5a5` | Pillar B: hero-wavelength dispersion, Belcour-Barla Airy films, XYZ OIDN, CoreText + Metal `overlay { }` | [Pillar B](docs/v2/DONE_PILLAR_B_OPTICS_2D.md) |
| `7f7d8a1` | `feat/cfx-take-rockfall` `86d2e88` | Pillar C: clever-world CGEO / CFXT take playback on a dynamic HW-RT TLAS | [Pillar C](docs/v2/DONE_PILLAR_C_TAKE_ROCKFALL.md) |
| `b339c5f` | `feat/cfx-foliage-optics` `b21e26b` | Wave 3C: thin-sheet foliage BSDF (`M_LEAF`) and `Mesh(part = …)` | [Foliage](docs/v2/DONE_WAVE3C_FOLIAGE_OPTICS.md) |

Each branch's own report is kept verbatim under `docs/v2/`, including its caveats. foliage-optics was still uncommitted when this integration started. It committed `b21e26b` with a clean worktree partway through, so it was merged last.

## Fixes made during integration

Every text conflict resolved as a union: help text, option state, link frameworks, `fx_bridge.metal` kernels, the IR skip list and lint keys. In `tools/scene_input.py`, Pillars B and C fixed the same standalone-`.clvr` bug, and I kept Pillar C's broader rule.

Six problems merged cleanly as text but were wrong in behaviour:

1. **The session daemon's TLAS used the wrong descriptor layout after Pillar C.**
   - Pillar C switched `hwrt_set_instance` to the 68-byte `MTLAccelerationStructureUserIDInstanceDescriptor`, and shading to `user_instance_id`.
   - Pillar A's daemon still allocated 64-byte default descriptors, so writes overran the buffer and misplaced instances.
   - The daemon now uses the UserID type and stride, and sets `primInstances`.
2. **The session daemon skipped Pillar B.** It had its own render path, which used no XYZ OIDN, no overlay, and set no dispersive shadow mask. It now:
   - runs `parse_optics` before building acceleration structures, so dispersive glass gets `PEN_DISPERSIVE` in the instance masks;
   - denoises in XYZ for spectral scenes (`oidn_space` key; replies report it);
   - composites the scene overlay after tonemapping (`overlay`, `t`, `duration` keys), with the layer rebuilt on scene or size change;
   - leaves no overlay text behind on the next scene (verified below).
3. **The session daemon refuses `take(...)` scenes** with a clear error. Take playback is a film-renderer feature, and the daemon would otherwise trace only the hidden template.
4. **Foliage `file.glb#part` meshes killed the session daemon process** with "mesh file is missing": its BLAS cache stat'ed the path with the fragment attached. It now stats the file and keeps the fragment in the cache key, so each part still gets its own BLAS. On the daemon, the two-part foliage GLB renders at 71.4 dB against the cold path, and `botanical_hero` at 67.4 dB.
5. **`cleverfx ask` failed on Pillar C and foliage geometry.**
   - It opened `twig.glb#*-leaf` as a file. It now loads only the matching triangles, using the renderer's `mesh_select_part` rule.
   - It parsed a take template's `.cgeo` bytes as OBJ text. Take templates are now reported with their take path, skipped by `all` and ray queries, and return a clear error for direct geometry queries.
6. **`tools/lint.py` could not parse Pillar C's take scenes**, either on its own branch or after the merge (`unknown statement 'take'`). It now validates `take` keys and the take file (or its fallback), and accepts the procedural `domino_box` / `box` geometry.

## Verification (Apple M5 Max)

- **Build and tests.** Run after every merge, and all pass on the final tree:
  - `./cleverfx build` and `./cleverfx check` (10 packages);
  - `tools/test_mcp.py`, `tools/test_session.py` (ALL PASS) and `tools/test_foliage.py` (ALL PASS);
  - the geometry suites from `BENCH_P1_MODELING.md` (`geo-unit` passed; `geo-selftest` plus `verify.py` accepted all 6 meshes);
  - lint on the hero, prism, reel, both take scenes and `botanical_hero` (exit 0).
- **Session daemon across pillars:**
  - Take scene: refused with `ok:false` and the message, and the daemon keeps serving.
  - Foliage and `#part` meshes: render, matching the cold path (see fix 4).
  - Spectral scene: reports `oidn_space: xyz`.
- **Pixel parity.** On the final tree, raw 640 × 360 frames at 16–32 spp with no denoiser are byte-identical to each scene's source branch:

  | Source branch | Byte-identical scenes |
  | --- | --- |
  | optics-2d | `cleverfx_studio`, `optics_showcase`, `kinetic_vault`, `spectral_prism_studio` |
  | take-rockfall | `rockfall_avalanche`, `domino_sunrise_10k`, `kinetic_vault --motion-blur`, `mesh_showcase` |
  | foliage-optics | `botanical_hero` (megakernel and `--wavefront`), `cleverfx_studio`, `kinetic_vault` |

- **Multi-frame parity.** Frame 64 of 70, so the per-frame overlay stream and take interpolation are exercised. Byte-identical to the source branch: `motion_graphics_showcase` (optics-2d), `rockfall_avalanche` and `domino_sunrise_10k` (take-rockfall). Also `spectral_prism_studio --wavefront` (optics-2d), checked after the foliage merge touched `wavefront.metal`.
- **Take TLAS bench** on the merged binary, 10K dominoes: rebuild 0.475 ms median, full update 0.686 ms median. Pillar C reported 0.469 and 0.680 ms (means).

## Unified v2.0 hero: `examples/v2_release_hero.clvr`

The hero frame shows Pillars A and B only. It combines Pillar B (dispersive flint prism, Airy-film bubbles and dichroic spheres, XYZ OIDN, and the native 2D overlay) with Pillar A: the warm session daemon renders it with profile `final` and progressive `continue_from` samples. Pillar C cannot appear in the same frame, because the daemon refuses take scenes. Pillar C and foliage are verified by the parity, bench and test results above. Everything below was measured on the final code tree (`bc3d3e7`), with the GPU at 97% utilization from other jobs.

- **Geometry oracle** (`./cleverfx ask`):
  - The prism, card and dichroic sphere touch the floor, each with a 0.0 mm gap.
  - The prism and card are fully in frame (`inside_fraction` 1.0, not cropped), covering 3.45% and 5.63% of the image.
- **Session render, 1080p:**
  - First request (scene compile, export, BLAS build, OIDN filter): 1.1–1.2 s client-side.
  - Warm `reused` 8-spp renders: median **157.6 ms** over 7 requests, minimum 135.1 (trace 116.8, XYZ OIDN 31.5, overlay raster ≤ 0.15 ms because it is reused).
  - Warm camera tweaks: median **192.7 ms** over 7, minimum 183.6.
  - An earlier run on `7f7d8a1` measured 152.6 and 150.4 ms medians.
  - Progressive refinement 8 → 1,032 → 3,072 spp gives `out/hero/v2_release_hero.png` (39.3 s of progressive requests). The request log is `out/hero/session_log_final.json`.
- **Strict oracle:** `tools/oracle.py --strict` passes on the session PNG, with no issues.
- **Cold cross-check:** `./cleverfx render examples/v2_release_hero.clvr --profile final --spp 3072 --strict` renders the same frame through the film path in 41.1 s and passes `--strict`. The warm and cold images agree at **56.2 dB PSNR, SSIM 0.9995**.
- **Controls:**
  - `"overlay": false` renders the same frame with no layer.
  - `cleverfx_studio`, rendered on the same daemon right after the hero, shows no leftover overlay text and reports `oidn_space: rgb`.
- **Inspected visually:** a white beam crosses the slate into the prism, with a dispersed spectrum inside it, a saturated violet-to-red band on the card and a rainbow streak on the floor. Swirled iridescent bubbles and crisp overlay text complete the frame.

Renders are under `out/hero/`, which is gitignored like every render in this repo. To reproduce:

```sh
./cleverfx build
./cleverfx ask examples/v2_release_hero.clvr "contact mesh#3 box#0" "screen mesh#3" "screen mesh#4"
./cleverfx render examples/v2_release_hero.clvr --profile final --spp 3072 --adaptive 0 --frames 1 \
  --out out/hero/v2_release_hero_cold.mp4 --dump-frame 0 out/hero/v2_release_hero_cold.png --strict
# warm: start `./cleverfx session` and send
# {"id":1,"op":"render","scene":"<abs>/examples/v2_release_hero.clvr","profile":"final","spp":8,"out":"<abs>/a.png"}
# then {"id":2,...,"spp":3064,"continue_from":1,...}
```

## Open items and caveats

- **Timing targets.** The warm 8-spp hero takes 135–193 ms. That misses Pillar A's < 120 ms camera-tweak target on this scene, measured on a GPU shared with other agents' jobs. Pillar A's `fast < 50 ms` and `final < 180 ms` misses also still stand.
- **Pillar B caveats carry over.**
  - The < 2% timing bound is supported by byte-identical libraries and frames, not by stopwatch.
  - Remotion was not benchmarked.
  - Caustics need high spp; the hero uses 3,072.
  - The v1.1.0 `softbox` faces away from its `aim` point (pre-existing, not fixed).
  - The overlay's CPU raster is 1.3–4.7 ms per frame in films. Only the GPU composite is sub-millisecond.
- **Lint overlaps.** `domino_sunrise_10k.clvr` (Pillar C) reports 140 lint overlap warnings, which became visible once lint could parse take scenes. They are warnings (exit 0). I left that pillar's scene unchanged; its authors should check whether the overlaps are intentional.
- **`--atrous` on spectral scenes is untested in the daemon.** It now runs on the XYZ-space colour, and it is opt-in and off by default.
- **Lint overlaps in `botanical_hero`.** Foliage's scene also reports 37 lint overlap warnings, which are warnings only.
- **Generated assets.** `examples/mesh_showcase/assets/` is gitignored. Generate it with `python3 examples/mesh_showcase/make_assets.py` before rendering that scene in a fresh worktree.
- Nothing was pushed.

## clever-world Metal 4 host benchmarks (Part 1)

See `/Users/betterclever/projects/clever/clever-world/METAL4_HOST_BENCH.md`. In short:

- **clever-gpu:** passes its hardware gate. The 1080p frame renders in 1.01 ms.
- **clever-sim-fluid:** matches its CPU reference to under 1 µm RMS. It is 3.8–4.4× faster for MPM and 11.3× for 128³ smoke.
- **clever-sim:** its GPU solver is 4.2× slower than the CPU on the rockfall take, with 11–35× the CPU's body-pair penetration. It is 5–7.5× faster on domino grids from 10K bodies. Another agent rebuilt clever-sim after these runs, so its numbers describe the earlier binary.

## Status after Wave 7B

- **`feat/cfx-skinning` was not merged.** It has one commit, `90b7c05` (runtime loader, `skin_deform` kernel and BLAS refit), but no DONE.md. Its DSL, lint, `scene_input.py` and CLI changes are still uncommitted, and `tools/lipsync.py` is untracked. A dry run (`git merge-tree`) conflicts in `runtime/cleverfx_rt.m`, `runtime/hwrt_accel.h`, `runtime/hwrt_mesh.h` and `tools/build.sh`. `hwrt_accel.h` is the file where Pillar C's UserID descriptors and the session daemon already interact. Merge it when the branch is finished, then re-run the session tests and the take parity.
- **The release tree is unchanged since `a411021`.** The Wave 7B Metal results (three-backend parity, clever-splat, clever-foliage, clever-sim Wave 6A) are in `/Users/betterclever/projects/clever/clever-world/METAL4_HOST_BENCH.md` §4–§7.
