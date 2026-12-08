# DONE: CleverFX v2.0 release integration (`feat/cfx-v2-release`)

`feat/cfx-v2-release` starts at `v1.1.0` (`73dfdc6`) and has four `--no-ff` merges, each built and tested before the next.

| Merge | Branch tip | What it brings | Report |
| --- | --- | --- | --- |
| `d4aef85` | `feat/cfx-session-final` `ee9d1c9` | Pillar A: warm session daemon, `--profile fast\|final\|path`, `cleverfx ask`, `fastpng.h`, MCP v2 | [Pillar A](docs/v2/DONE_PILLAR_A_SESSION.md) |
| `39e7abc` | `feat/cfx-optics-2d` `ba6a5a5` | Pillar B: hero-wavelength dispersion, Belcour-Barla Airy films, XYZ OIDN, CoreText + Metal `overlay { }` | [Pillar B](docs/v2/DONE_PILLAR_B_OPTICS_2D.md) |
| `7f7d8a1` | `feat/cfx-take-rockfall` `86d2e88` | Pillar C: clever-world CGEO / CFXT take playback on a dynamic HW-RT TLAS | [Pillar C](docs/v2/DONE_PILLAR_C_TAKE_ROCKFALL.md) |
| `b339c5f` | `feat/cfx-foliage-optics` `b21e26b` | Wave 3C: thin-sheet foliage BSDF (`M_LEAF`) and `Mesh(part = …)` | [Foliage](docs/v2/DONE_WAVE3C_FOLIAGE_OPTICS.md) |

Each branch's own report is kept verbatim under `docs/v2/`, including its caveats. foliage-optics was still uncommitted when this integration started. It committed `b21e26b` with a clean worktree partway through, so it was merged last.

## Fixes made during integration

Every text conflict resolved as a union: help text, option state, link frameworks, `fx_bridge.metal` kernels, the IR skip list and lint keys. In `tools/scene_input.py`, Pillars B and C fixed the same standalone-`.clvr` bug, and I kept Pillar C's broader rule.

Four problems merged cleanly as text but were wrong in behaviour:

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
4. **`tools/lint.py` could not parse Pillar C's take scenes**, either on its own branch or after the merge (`unknown statement 'take'`). It now validates `take` keys and the take file (or its fallback), and accepts the procedural `domino_box` / `box` geometry.

## Verification (Apple M5 Max)

- **Build and tests.** Run after every merge, and all pass on the final tree: `./cleverfx build`, `./cleverfx check` (9 packages), `tools/test_mcp.py`, `tools/test_session.py` (ALL PASS), `tools/test_foliage.py` (ALL PASS), and the strict lint of the new scenes.
- **Pixel parity.** On the final tree, raw 640 × 360 frames at 16–32 spp with no denoiser are byte-identical to each scene's source branch:

  | Source branch | Byte-identical scenes |
  | --- | --- |
  | optics-2d | `cleverfx_studio`, `optics_showcase`, `kinetic_vault`, `spectral_prism_studio` |
  | take-rockfall | `rockfall_avalanche`, `domino_sunrise_10k`, `kinetic_vault --motion-blur`, `mesh_showcase` |
  | foliage-optics | `botanical_hero` (megakernel and `--wavefront`), `cleverfx_studio`, `kinetic_vault` |

- **Take TLAS bench** on the merged binary, 10K dominoes: rebuild 0.475 ms median, full update 0.686 ms median. Pillar C reported 0.469 and 0.680 ms (means).

## Unified v2.0 hero: `examples/v2_release_hero.clvr`

The hero combines Pillar B (dispersive flint prism, Airy-film bubbles and dichroic spheres, XYZ OIDN, and the native 2D overlay) with Pillar A: the warm session daemon renders it with profile `final` and progressive `continue_from` samples. Pillar C cannot appear in the same frame, because the daemon refuses take scenes. Its features are verified by the parity and bench results above.

- **Geometry oracle** (`./cleverfx ask`):
  - The prism, card and dichroic sphere touch the floor, each with a 0.0 mm gap.
  - The prism and card are fully in frame (`inside_fraction` 1.0, not cropped), covering 3.45% and 5.63% of the image.
- **Session render, 1080p:**
  - First request (export, BLAS build, OIDN filter): 1.27–2.05 s client-side.
  - Warm `reused` 8-spp renders: median **152.6 ms** over 5 requests (trace ≈ 110 ms, XYZ OIDN ≈ 30 ms, overlay ≤ 0.15 ms with its raster reused).
  - Warm camera tweaks: median **150.4 ms** over 5.
  - Progressive refinement 8 → 1,032 → 3,072 spp gives `out/hero/v2_release_hero.png`. Request logs are in `out/hero/session_log*.json`.
- **Strict oracle:** `tools/oracle.py --strict` passes on the session PNG, with no issues.
- **Cold cross-check:** `./cleverfx render examples/v2_release_hero.clvr --profile final --spp 3072 --strict` renders the same frame through the film path in 51.8 s and passes `--strict`. The warm and cold images agree at **56.3 dB PSNR, SSIM 0.9995**.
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

- **Timing targets.** The warm 8-spp hero takes about 150 ms. That misses Pillar A's < 120 ms camera-tweak target on this scene, measured on a GPU shared with other agents' jobs. Pillar A's `fast < 50 ms` and `final < 180 ms` misses also still stand.
- **Pillar B caveats carry over.**
  - The < 2% timing bound is supported by byte-identical libraries and frames, not by stopwatch.
  - Remotion was not benchmarked.
  - Caustics need high spp; the hero uses 3,072.
  - The v1.1.0 `softbox` faces away from its `aim` point (pre-existing, not fixed).
  - The overlay's CPU raster is 1.3–4.7 ms per frame in films. Only the GPU composite is sub-millisecond.
- **Lint overlaps.** `domino_sunrise_10k.clvr` (Pillar C) reports 140 lint overlap warnings, which became visible once lint could parse take scenes. They are warnings (exit 0). I left that pillar's scene unchanged; its authors should check whether the overlaps are intentional.
- **Generated assets.** `examples/mesh_showcase/assets/` is gitignored. Generate it with `python3 examples/mesh_showcase/make_assets.py` before rendering that scene in a fresh worktree.
- Nothing was pushed.

## clever-world Metal 4 host benchmarks (Part 1)

See `/Users/betterclever/projects/clever/clever-world/METAL4_HOST_BENCH.md`. In short:

- **clever-gpu:** passes its hardware gate. The 1080p frame renders in 1.01 ms.
- **clever-sim-fluid:** matches its CPU reference to under 1 µm RMS. It is 3.8–4.4× faster for MPM and 11.3× for 128³ smoke.
- **clever-sim:** its GPU solver is 5–7.5× faster from 10K bodies. It shows 11–35× the CPU's body-pair penetration, and it is 4.2× slower on the rockfall take. Both are logged for that package's owners.
